/*
 * Online firmware updates from GitHub Releases. See fw_online.h.
 */
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_netif_sntp.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include "disk_write.h"
#include "fw_online.h"
#include "fw_update.h"
#include "fw_version.h"
#include "wifi_net.h"

#define RELEASE_URL     "https://api.github.com/repos/" FW_ONLINE_REPO "/releases/latest"
#define JSON_MAX        (192 * 1024)    /* the release JSON (assets, notes) */
#define BIT_CHECK       1
#define BIT_INSTALL     2
#define NVS_NS          "fw_online"
#define CACHE_VERSION   1
#define CHUNK           4096

/* What the last check found; kept in NVS so a restart neither forgets the
 * notification nor checks again within the day. */
typedef struct {
    uint32_t version;           /* CACHE_VERSION */
    int64_t last_check;         /* Unix time; 0: unknown */
    uint8_t have_release;
    uint8_t no_release;         /* the last check found no usable release */
    char tag[32], name[64], notes[1024], page_url[160], published[24];
    char asset_url[320];
    uint32_t size;
} cache_t;

static SemaphoreHandle_t lock;
static TaskHandle_t task;
/* In PSRAM: the internal RAM is needed for DMA (the WDATA receiver). */
static cache_t *cachep;         /* under lock */
static fw_online_info_t *infop; /* under lock; release fields mirror the cache */
#define cache (*cachep)
#define info  (*infop)
static char user_agent[48];

/* ---- State ---------------------------------------------------------------- */

static void set_status(fwo_status_t st, const char *msg)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    info.status = st;
    snprintf(info.message, sizeof(info.message), "%s", msg ? msg : "");
    xSemaphoreGive(lock);
}

/* info's release fields and status from the cache (lock held). */
static void apply_cache(void)
{
    info.last_check = cache.last_check;
    info.have_release = cache.have_release;
    if (cache.have_release) {
        fw_copy_utf8(info.version, sizeof(info.version),
                     cache.tag[0] == 'v' || cache.tag[0] == 'V' ? cache.tag + 1 : cache.tag);
        snprintf(info.name, sizeof(info.name), "%s", cache.name);
        snprintf(info.notes, sizeof(info.notes), "%s", cache.notes);
        snprintf(info.page_url, sizeof(info.page_url), "%s", cache.page_url);
        snprintf(info.published, sizeof(info.published), "%s", cache.published);
        info.size = cache.size;
        bool newer = fw_version_cmp(cache.tag, esp_app_get_description()->version) > 0;
        info.status = newer ? FWO_UPDATE_AVAILABLE : FWO_UP_TO_DATE;
        info.message[0] = 0;
    } else if (cache.no_release) {
        info.status = FWO_NO_RELEASE;
    }
}

static void load_cache(void)
{
    nvs_handle_t h;
    size_t len = sizeof(cache);

    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "cache", &cache, &len) != ESP_OK || len != sizeof(cache) ||
            cache.version != CACHE_VERSION) {
            memset(&cache, 0, sizeof(cache));
        }
        nvs_close(h);
    }
    if (cache.no_release) {
        snprintf(info.message, sizeof(info.message), "no firmware release published yet");
    }
    apply_cache();
}

static void save_cache(void)
{
    nvs_handle_t h;
    cache.version = CACHE_VERSION;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_blob(h, "cache", &cache, sizeof(cache)) == ESP_OK) {
            nvs_commit(h);
        }
        nvs_close(h);
    }
}

static bool time_known(void)
{
    return time(NULL) > 1700000000;     /* SNTP synchronised (after 2023) */
}

/* ---- HTTPS ------------------------------------------------------------------- */

/* GET url, following redirects (GitHub sends assets to another host).
 * On success the headers are read: *len is the Content-Length (0: none,
 * e.g. chunked). */
static esp_err_t http_get(const char *url, const char *accept, esp_http_client_handle_t *out,
                          int64_t *len, char *why, size_t why_size)
{
    const esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = user_agent,
        .timeout_ms = 20000,
        .buffer_size = 4096,
        .buffer_size_tx = 4096,     /* the redirect URL of an asset is long (signed) */
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        snprintf(why, why_size, "no memory for the HTTPS client");
        return ESP_ERR_NO_MEM;
    }
    esp_http_client_set_header(c, "Accept", accept);
    for (int hop = 0; hop < 5; hop++) {
        esp_err_t err = esp_http_client_open(c, 0);
        if (err != ESP_OK) {
            snprintf(why, why_size, "cannot connect to GitHub (%s)", esp_err_to_name(err));
            esp_http_client_cleanup(c);
            return err;
        }
        *len = esp_http_client_fetch_headers(c);
        int code = esp_http_client_get_status_code(c);
        if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
            err = esp_http_client_set_redirection(c);
            esp_http_client_close(c);
            if (err != ESP_OK) {
                break;
            }
            esp_http_client_delete_header(c, "Accept");     /* the asset host wants none */
            continue;
        }
        if (*len < 0 || code <= 0) {
            snprintf(why, why_size, "no answer from GitHub (%s)",
                     *len == -1 ? "ESP_FAIL" : *len < 0 ? esp_err_to_name((esp_err_t)-*len)
                                                         : "no status");
            esp_http_client_close(c);
            esp_http_client_cleanup(c);
            return ESP_FAIL;
        }
        if (code != 200) {
            snprintf(why, why_size, code == 404 ? "not found (HTTP 404)" :
                     code == 403 ? "GitHub refused (HTTP 403, rate limit?)" : "HTTP %d", code);
            esp_http_client_close(c);
            esp_http_client_cleanup(c);
            return code == 404 ? ESP_ERR_NOT_FOUND : ESP_FAIL;
        }
        *out = c;
        return ESP_OK;
    }
    snprintf(why, why_size, "too many redirects");
    esp_http_client_cleanup(c);
    return ESP_FAIL;
}

static void http_done(esp_http_client_handle_t c)
{
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
}

/* ---- Check ------------------------------------------------------------------- */

static const char *json_str(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) && v->valuestring ? v->valuestring : "";
}

/* Read the latest release into *out. ESP_ERR_NOT_FOUND: no usable release
 * (why says what is missing). */
static esp_err_t fetch_release(cache_t *out, char *why, size_t why_size)
{
    esp_http_client_handle_t c;
    int64_t len;
    esp_err_t err = http_get(RELEASE_URL, "application/vnd.github+json", &c, &len, why, why_size);
    if (err == ESP_ERR_NOT_FOUND) {
        snprintf(why, why_size, "no firmware release published yet");
    }
    if (err != ESP_OK) {
        return err;
    }
    char *buf = heap_caps_malloc(JSON_MAX + 1, MALLOC_CAP_SPIRAM);
    if (!buf) {
        http_done(c);
        snprintf(why, why_size, "no memory for the release data");
        return ESP_ERR_NO_MEM;
    }
    size_t got = 0;
    for (;;) {
        int n = esp_http_client_read(c, buf + got, JSON_MAX - got);
        if (n < 0) {
            err = ESP_FAIL;
            break;
        }
        if (n == 0) {
            break;
        }
        got += n;
        if (got == JSON_MAX) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
    }
    http_done(c);
    buf[got] = 0;
    if (err != ESP_OK) {
        free(buf);
        snprintf(why, why_size, err == ESP_ERR_INVALID_SIZE ? "release data too large"
                                                            : "release data not received");
        return err;
    }

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        snprintf(why, why_size, "release data is not valid JSON");
        return ESP_FAIL;
    }
    memset(out, 0, sizeof(*out));
    err = ESP_OK;
    const char *tag = json_str(root, "tag_name");
    unsigned v[3];
    if (!fw_version_parse(tag, v)) {
        snprintf(why, why_size, "latest release \"%.32s\" has no version number", tag);
        err = ESP_ERR_NOT_FOUND;
    }
    const cJSON *a, *assets = cJSON_GetObjectItemCaseSensitive(root, "assets");
    cJSON_ArrayForEach(a, assets) {
        const char *url = json_str(a, "browser_download_url");
        if (strcmp(json_str(a, "name"), FW_ONLINE_ASSET) == 0 && strlen(url) < sizeof(out->asset_url)) {
            snprintf(out->asset_url, sizeof(out->asset_url), "%s", url);
            const cJSON *sz = cJSON_GetObjectItemCaseSensitive(a, "size");
            out->size = cJSON_IsNumber(sz) && sz->valuedouble > 0 ? (uint32_t)sz->valuedouble : 0;
        }
    }
    if (err == ESP_OK && (!out->asset_url[0] || !out->size)) {
        snprintf(why, why_size, "release %.32s has no %s", tag, FW_ONLINE_ASSET);
        err = ESP_ERR_NOT_FOUND;
    }
    if (err == ESP_OK) {
        fw_copy_utf8(out->tag, sizeof(out->tag), tag);
        fw_copy_utf8(out->name, sizeof(out->name), json_str(root, "name"));
        fw_copy_utf8(out->notes, sizeof(out->notes), json_str(root, "body"));
        fw_copy_utf8(out->page_url, sizeof(out->page_url), json_str(root, "html_url"));
        fw_copy_utf8(out->published, sizeof(out->published), json_str(root, "published_at"));
        out->have_release = 1;
    }
    cJSON_Delete(root);
    return err;
}

static void do_check(void)
{
    cache_t found;
    char why[96] = "";

    set_status(FWO_CHECKING, NULL);
    printf("Firmware: checking %s for a newer release\n", FW_ONLINE_REPO);
    esp_err_t err = fetch_release(&found, why, sizeof(why));

    xSemaphoreTake(lock, portMAX_DELAY);
    if (err == ESP_OK || err == ESP_ERR_NOT_FOUND) {     /* GitHub answered */
        int64_t now = time_known() ? (int64_t)time(NULL) : 0;
        if (err == ESP_OK) {
            found.last_check = now;
            cache = found;
        } else {
            memset(&cache, 0, sizeof(cache));
            cache.no_release = 1;
            cache.last_check = now;
        }
        info.message[0] = 0;
        apply_cache();
        if (err != ESP_OK) {
            snprintf(info.message, sizeof(info.message), "%s", why);
        }
        save_cache();
    } else {
        apply_cache();                  /* keep what an earlier check found */
        info.status = FWO_CHECK_FAILED;
        snprintf(info.message, sizeof(info.message), "%s", why);
    }
    fwo_status_t st = info.status;
    xSemaphoreGive(lock);

    if (st == FWO_UPDATE_AVAILABLE) {
        printf("Firmware: %s is available (running %s)\n", found.tag, esp_app_get_description()->version);
    } else if (st == FWO_UP_TO_DATE) {
        printf("Firmware: up to date (latest release %s)\n", found.tag);
    } else {
        printf("Firmware: update check: %s\n", why);
    }
}

/* ---- Install ------------------------------------------------------------------- */

static void do_download(const char *url, uint32_t size, uint8_t *chunk);

static void install_failed(const char *fmt, const char *arg)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    info.install = FWO_INSTALL_FAILED;
    snprintf(info.install_error, sizeof(info.install_error), fmt, arg);
    printf("Firmware: online update failed: %s\n", info.install_error);
    xSemaphoreGive(lock);
}

static void do_install(void)
{
    char url[sizeof(((cache_t *)0)->asset_url)];
    uint8_t *chunk = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
    uint32_t size;

    xSemaphoreTake(lock, portMAX_DELAY);
    snprintf(url, sizeof(url), "%s", cache.asset_url);
    size = cache.size;
    xSemaphoreGive(lock);

    if (!chunk) {
        install_failed("%s", "no memory for the download");
        return;
    }
    printf("Firmware: downloading %s\n", url);
    do_download(url, size, chunk);
    free(chunk);
}

static void do_download(const char *url, uint32_t size, uint8_t *chunk)
{
    char why[96] = "", version[32], reason[96];
    esp_http_client_handle_t c;
    int64_t len;

    if (disk_write_flush() != ESP_OK) {
        install_failed("%s", "written sectors could not be saved; no update");
        return;
    }
    if (http_get(url, "application/octet-stream", &c, &len, why, sizeof(why)) != ESP_OK) {
        install_failed("download: %s", why);
        return;
    }
    if (len > 0 && (uint64_t)len != size) {
        size = (uint32_t)len;           /* trust the server; the image check decides */
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    info.total = size;
    xSemaphoreGive(lock);
    esp_err_t err = fw_update_begin(size);
    if (err != ESP_OK) {
        http_done(c);
        install_failed("cannot start the update (%s)", esp_err_to_name(err));
        return;
    }
    uint32_t got = 0;
    while (got < size) {
        int n = esp_http_client_read(c, (char *)chunk, size - got < CHUNK ? size - got : CHUNK);
        if (n <= 0) {
            break;
        }
        if ((err = fw_update_write(chunk, n)) != ESP_OK) {
            break;
        }
        got += n;
        xSemaphoreTake(lock, portMAX_DELAY);
        info.received = got;
        xSemaphoreGive(lock);
    }
    http_done(c);
    if (err != ESP_OK) {
        fw_update_abort();
        install_failed("not an ESP32-S3 app image (%s)", esp_err_to_name(err));
        return;
    }
    if (got < size) {
        fw_update_abort();
        install_failed("%s", "the download broke off");
        return;
    }
    if (fw_update_end(version, reason) != ESP_OK) {
        install_failed("%s", reason);
        return;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    info.install = FWO_INSTALL_RESTARTING;
    xSemaphoreGive(lock);
    printf("Firmware: %s installed from GitHub, restarting\n", version);
    vTaskDelay(pdMS_TO_TICKS(1500));    /* the web page sees "restarting" first */
    esp_restart();
}

/* ---- Task ---------------------------------------------------------------------- */

static bool wifi_up(void)
{
    wifi_net_status_t st;
    wifi_net_get_status(&st);
    return st.connected;
}

static void online_task(void *arg)
{
    int64_t last_try_us = 0;            /* uptime of the last check attempt (0: none) */
    bool sntp = false;
    uint32_t bits = 0;

    while (!wifi_up()) {
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    /* Let the start settle (the user may be busy with a disk); an explicit
     * request ends the wait. */
    xTaskNotifyWait(0, UINT32_MAX, &bits, pdMS_TO_TICKS(FW_ONLINE_FIRST_S * 1000));

    for (;;) {
        if (!sntp && wifi_up()) {
            esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
            sntp = esp_netif_sntp_init(&cfg) == ESP_OK;
            if (sntp) {
                esp_netif_sntp_sync_wait(pdMS_TO_TICKS(15000));
            }
        }
        if (bits & BIT_INSTALL) {
            do_install();               /* restarts on success */
        } else if (wifi_up()) {
            int64_t last;
            xSemaphoreTake(lock, portMAX_DELAY);
            last = cache.last_check;
            xSemaphoreGive(lock);
            bool due;
            if (bits & BIT_CHECK) {
                due = true;
            } else if (time_known() && last > 0 && last <= (int64_t)time(NULL)) {
                due = (int64_t)time(NULL) - last >= FW_ONLINE_EVERY_S;
            } else {                    /* no clock: once a day of uptime */
                due = !last_try_us ||
                      esp_timer_get_time() - last_try_us >= FW_ONLINE_EVERY_S * 1000000LL;
            }
            if (due) {
                last_try_us = esp_timer_get_time();
                do_check();
                xSemaphoreTake(lock, portMAX_DELAY);
                bool failed = info.status == FWO_CHECK_FAILED;
                xSemaphoreGive(lock);
                if (failed && !(bits & BIT_CHECK)) {
                    /* no answer from GitHub: try again in an hour */
                    last_try_us -= (FW_ONLINE_EVERY_S - 3600) * 1000000LL;
                }
            }
        }
        bits = 0;
        xTaskNotifyWait(0, UINT32_MAX, &bits, pdMS_TO_TICKS(3600 * 1000));
    }
}

/* ---- Public ---------------------------------------------------------------------- */

void fw_online_start(void)
{
    if (task) {
        return;
    }
    cachep = heap_caps_calloc(1, sizeof(cache_t), MALLOC_CAP_SPIRAM);
    infop = heap_caps_calloc(1, sizeof(fw_online_info_t), MALLOC_CAP_SPIRAM);
    lock = cachep && infop ? xSemaphoreCreateMutex() : NULL;
    if (!lock) {
        free(cachep);
        free(infop);
        cachep = NULL;
        infop = NULL;
        return;
    }
    snprintf(user_agent, sizeof(user_agent), "RadioFloppy/%.24s", esp_app_get_description()->version);
    load_cache();
    /* TLS needs a deep stack; core 1 with the network, away from the flux. */
    if (xTaskCreatePinnedToCore(online_task, "fw_online", 8192, NULL, 2, &task, 1) != pdPASS) {
        task = NULL;
    }
}

esp_err_t fw_online_check_now(void)
{
    if (!task) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    bool busy = info.install == FWO_INSTALL_DOWNLOADING || info.install == FWO_INSTALL_RESTARTING;
    if (!busy) {
        info.status = FWO_CHECKING;     /* shown at once; the task confirms */
    }
    xSemaphoreGive(lock);
    if (busy) {
        return ESP_ERR_INVALID_STATE;
    }
    xTaskNotify(task, BIT_CHECK, eSetBits);
    return ESP_OK;
}

esp_err_t fw_online_install(const char *version)
{
    fw_update_info_t fu;
    if (!task) {
        return ESP_ERR_INVALID_STATE;
    }
    fw_update_get_info(&fu);
    xSemaphoreTake(lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (info.status != FWO_UPDATE_AVAILABLE || !version ||
        fw_version_cmp(version, info.version) != 0) {
        err = ESP_ERR_NOT_FOUND;
    } else if (fu.busy || info.install == FWO_INSTALL_DOWNLOADING ||
               info.install == FWO_INSTALL_RESTARTING) {
        err = ESP_ERR_INVALID_STATE;
    } else {
        info.install = FWO_INSTALL_DOWNLOADING;
        info.received = 0;
        info.total = cache.size;
        info.install_error[0] = 0;
    }
    xSemaphoreGive(lock);
    if (err == ESP_OK) {
        xTaskNotify(task, BIT_INSTALL, eSetBits);
    }
    return err;
}

void fw_online_get_info(fw_online_info_t *out)
{
    if (!lock) {
        memset(out, 0, sizeof(*out));
        out->status = FWO_NOT_CHECKED;
        snprintf(out->message, sizeof(out->message), "online checks are off (no WiFi)");
        return;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    *out = info;
    xSemaphoreGive(lock);
}
