/*
 * Online firmware updates from GitHub Releases.
 *
 * RadioFloppy reads the latest release of FW_ONLINE_REPO
 * (api.github.com/repos/<repo>/releases/latest) over HTTPS: its tag
 * (v1.2.3) is compared with the running version, and the release asset
 * named FW_ONLINE_ASSET is the firmware image. Checked automatically at
 * most once a day (time from SNTP, the last check is kept in NVS), and
 * when asked for (fw_online_check_now). Installing only happens when asked
 * (fw_online_install): the image is downloaded straight into the other app
 * partition through fw_update.c (same checks, same rollback) and the
 * device restarts.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define FW_ONLINE_REPO      "RetroLoft/RadioFloppy"
#define FW_ONLINE_ASSET     "RadioFloppy.bin"
#define FW_ONLINE_EVERY_S   (24 * 3600)     /* automatic check at most this often */
#define FW_ONLINE_FIRST_S   60              /* after WiFi is up: let the start settle */

typedef enum {
    FWO_NOT_CHECKED,        /* no check yet since the start */
    FWO_CHECKING,
    FWO_UP_TO_DATE,
    FWO_UPDATE_AVAILABLE,
    FWO_NO_RELEASE,         /* the repository has no (usable) release */
    FWO_CHECK_FAILED,
} fwo_status_t;

typedef enum {
    FWO_INSTALL_IDLE,
    FWO_INSTALL_DOWNLOADING,
    FWO_INSTALL_RESTARTING, /* installed; restart follows */
    FWO_INSTALL_FAILED,
} fwo_install_t;

typedef struct {
    fwo_status_t status;
    char message[96];       /* why a check failed / why no release is usable */
    int64_t last_check;     /* Unix time of the last finished check; 0: unknown */
    bool have_release;      /* the fields below are valid */
    char version[32];       /* tag without the leading v */
    char name[64];
    char notes[1024];       /* release notes (Markdown), cut off */
    char page_url[160];     /* the release page on GitHub */
    char published[24];     /* ISO 8601 */
    uint32_t size;          /* of the asset */
    fwo_install_t install;
    uint32_t received, total;
    char install_error[96];
} fw_online_info_t;

/* Start the background task (normal mode with WiFi, not in setup mode). */
void fw_online_start(void);

/* Check now, whatever the daily limit says. ESP_ERR_INVALID_STATE: the task
 * does not run, or an install is running. */
esp_err_t fw_online_check_now(void);

/* Download and install the release with this version (must be the newer
 * one that was found). ESP_ERR_NOT_FOUND: no such update known;
 * ESP_ERR_INVALID_STATE: busy (check, install or another update). */
esp_err_t fw_online_install(const char *version);

void fw_online_get_info(fw_online_info_t *info);
