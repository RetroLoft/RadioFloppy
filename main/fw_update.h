/*
 * Firmware update (OTA): a new RadioFloppy app image is written into the
 * other app partition (ota_0 / ota_1, partitions.csv), checked (image
 * checksum and SHA-256 by esp_ota_end, and the project name must be ours)
 * and only then made the boot partition. The restart is up to the caller.
 *
 * Rollback (CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE): the bootloader starts a
 * new image once as "pending verify". It becomes the valid firmware with
 * fw_update_mark_valid(): when WiFi is connected, when setup mode is up, or
 * after FW_VALID_AFTER_MIN minutes of running. A reset before that (a crash,
 * a hang the user resets) starts the previous firmware again.
 *
 * One update at a time. The floppy emulation keeps running, but writing
 * the internal flash briefly stops the flux interrupt: the computer should
 * not use the drive during an update.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define FW_VALID_AFTER_MIN  10

/* At start-up: log which partition runs; a pending new image gets the
 * FW_VALID_AFTER_MIN timer. */
void fw_update_init(void);

/* The running firmware is fine: cancel the rollback (no-op if it is
 * already valid). */
void fw_update_mark_valid(void);

/*
 * Start an update of size bytes. ESP_ERR_INVALID_STATE: one is running;
 * ESP_ERR_NOT_FOUND: no second app partition (old partition table: flash
 * once over USB); ESP_ERR_INVALID_SIZE: larger than the partition.
 */
esp_err_t fw_update_begin(uint32_t size);

/* The next piece of the image (in order). */
esp_err_t fw_update_write(const void *data, size_t len);

/*
 * All data received: check the image and make it the boot partition. On
 * success version (at least 32 bytes) is the new firmware's version. On an
 * error reason says why (at least 96 bytes); the running firmware stays.
 */
esp_err_t fw_update_end(char *version, char *reason);

/* Give up an update that was begun (connection lost). */
void fw_update_abort(void);

typedef struct {
    const char *running;        /* partition label, e.g. "ota_0" */
    const char *next;           /* where an update goes; NULL: no OTA partitions */
    bool pending;               /* the running firmware is new and not confirmed yet */
    bool busy;                  /* an update is being received */
} fw_update_info_t;

void fw_update_get_info(fw_update_info_t *info);
