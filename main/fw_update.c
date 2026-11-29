/*
 * Firmware update (OTA). See fw_update.h.
 */
#include <stdio.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_timer.h"

#include "fw_update.h"

static esp_ota_handle_t handle;
static const esp_partition_t *target;
static volatile bool busy;
static uint32_t want, got;

static bool pending_verify(void)
{
    esp_ota_img_states_t state;
    const esp_partition_t *run = esp_ota_get_running_partition();
    return run && esp_ota_get_state_partition(run, &state) == ESP_OK &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}

static void valid_timer_cb(void *arg)
{
    fw_update_mark_valid();
}

void fw_update_init(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    bool pending = pending_verify();

    printf("Firmware: %s %s from %s%s\n", esp_app_get_description()->project_name,
           esp_app_get_description()->version, run ? run->label : "?",
           pending ? " - NEW, confirmed once WiFi works (else the previous one returns "
                     "at the next reset)" : "");
    if (!esp_ota_get_next_update_partition(NULL)) {
        printf("Firmware: no second app partition - updates need one USB flash "
               "with the current partition table\n");
    }
    if (pending) {
        static esp_timer_handle_t timer;
        const esp_timer_create_args_t t = { .callback = valid_timer_cb, .name = "fw_valid" };
        if (esp_timer_create(&t, &timer) == ESP_OK) {
            esp_timer_start_once(timer, FW_VALID_AFTER_MIN * 60ULL * 1000000ULL);
        }
    }
}

void fw_update_mark_valid(void)
{
    if (pending_verify() && esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        printf("Firmware: %s confirmed (no rollback)\n", esp_app_get_description()->version);
    }
}

esp_err_t fw_update_begin(uint32_t size)
{
    if (busy) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_partition_t *p = esp_ota_get_next_update_partition(NULL);
    if (!p) {
        return ESP_ERR_NOT_FOUND;
    }
    if (size == 0 || size > p->size) {
        return ESP_ERR_INVALID_SIZE;
    }
    /* Erased while it is written: no long stop of the flash cache at once. */
    esp_err_t err = esp_ota_begin(p, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) {
        return err;
    }
    target = p;
    want = size;
    got = 0;
    busy = true;
    printf("Firmware: receiving %lu bytes into %s\n", (unsigned long)size, p->label);
    return ESP_OK;
}

esp_err_t fw_update_write(const void *data, size_t len)
{
    if (!busy || len > want - got) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = esp_ota_write(handle, data, len);
    if (err == ESP_OK) {
        got += len;
    }
    return err;
}

void fw_update_abort(void)
{
    if (busy) {
        esp_ota_abort(handle);
        busy = false;
        printf("Firmware: update aborted\n");
    }
}

esp_err_t fw_update_end(char *version, char *reason)
{
    esp_app_desc_t desc;
    esp_err_t err;

    version[0] = reason[0] = 0;
    if (!busy) {
        snprintf(reason, 96, "no update running");
        return ESP_ERR_INVALID_STATE;
    }
    if (got != want) {
        fw_update_abort();
        snprintf(reason, 96, "received %lu of %lu bytes", (unsigned long)got, (unsigned long)want);
        return ESP_ERR_INVALID_SIZE;
    }
    busy = false;
    err = esp_ota_end(handle);          /* checks the whole image */
    if (err != ESP_OK) {
        snprintf(reason, 96, "not a valid ESP32-S3 app image (%s)", esp_err_to_name(err));
    } else if ((err = esp_ota_get_partition_description(target, &desc)) != ESP_OK) {
        snprintf(reason, 96, "image without app description (%s)", esp_err_to_name(err));
    } else if (strncmp(desc.project_name, esp_app_get_description()->project_name,
                       sizeof(desc.project_name)) != 0) {
        err = ESP_ERR_INVALID_VERSION;
        snprintf(reason, 96, "this is not RadioFloppy firmware (project \"%.32s\")",
                 desc.project_name);
    } else if ((err = esp_ota_set_boot_partition(target)) != ESP_OK) {
        snprintf(reason, 96, "boot partition not set (%s)", esp_err_to_name(err));
    }
    if (err != ESP_OK) {
        printf("Firmware: update refused: %s\n", reason);
        return err;
    }
    snprintf(version, 32, "%s", desc.version);
    printf("Firmware: %s installed in %s, starts at the next restart\n", desc.version,
           target->label);
    return ESP_OK;
}

void fw_update_get_info(fw_update_info_t *info)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);

    info->running = run ? run->label : "?";
    info->next = next ? next->label : NULL;
    info->pending = pending_verify();
    info->busy = busy;
}
