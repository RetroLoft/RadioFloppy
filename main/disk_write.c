/*
 * Writing to the emulated floppy. See disk_write.h.
 *
 * Two tasks on core 1 (away from the floppy ISRs and the flux stream on
 * core 0): the receive task (high priority) re-arms the RMT receiver,
 * decodes and applies sectors within a few milliseconds; the save task
 * (low priority) does the slow storage work and decides write protection.
 *
 * Saving goes through the copy of the disk in the flash as a journal
 * (disk_copy.h): first the changed blocks of the copy, committed as
 * pending, then the file on the SD card, then the copy is marked synced.
 * A power cut leaves the old or the new version of the file, never a mix:
 * a pending copy is written to the card at the next start-up.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "driver/rmt_rx.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"

#include "board_pins.h"
#include "disk_copy.h"
#include "disk_image.h"
#include "disk_write.h"
#include "drive_emu.h"
#include "flash_layout.h"
#include "flux_stream.h"
#include "machine.h"
#include "mfm_track.h"
#include "sd_card.h"
#include "settings.h"

#define RX_RESOLUTION_HZ    10000000    /* 0.1 us per tick */
#define RX_TICK_NS          100
#define RX_SYMBOLS          8192        /* one sector write is about 4500 transitions */
#define RX_MIN_NS           100         /* shorter pulses are glitches */
#define RX_IDLE_NS          16000       /* WDATA quiet this long: the write ended */
#define REV_US              (FLUX_REV_TICKS / (RX_RESOLUTION_HZ / 1000000))    /* 200000 */
/* WD1772 Write Sector: WGATE on 22 bytes (352 cells) after the ID field. */
#define WRITE_OFFSET_MIN    100
#define WRITE_OFFSET_MAX    1200
#define RETRY_MS            30000       /* retry a failed save */
#define SAVE_MAX_MS         60000       /* save even if the motor keeps running */
#define SAVE_IDLE_MS        3000        /* save when the drive was not selected this long */
#ifndef SAVE_TEST_PAUSE_MS
#define SAVE_TEST_PAUSE_MS  0           /* test builds: pause between journal and card */
#endif

static rmt_channel_handle_t rx_chan;
static rmt_symbol_word_t *rx_buf;       /* DMA target, internal RAM */
/* Copies of received writes (PSRAM), decoded by the decode task. The arm
 * task only copies and re-arms: at HD the next write can start about
 * 2 ms after the last one ended. RX_INFLIGHT: queued + being decoded. */
#define RX_SLOTS            4
#define SLOT_SYMBOLS        6144        /* a sector write is about 4500; longer: track_buf */
#define RX_INFLIGHT         (RX_SLOTS - 1)
static rmt_symbol_word_t *rx_slot[RX_SLOTS];
static QueueHandle_t decode_queue;
static volatile uint32_t rx_arm_max_us;  /* end of a write -> receiver ready again */
/* A whole track (formatting: Write Track from INDEX to INDEX): DD about
 * 45000, HD up to about 100000 transitions. Taken only while formatting. */
#define TRACK_SYMBOLS       104000
#define FMT_CELLS           220000
static rmt_symbol_word_t *track_buf;
static volatile bool track_busy;
static uint16_t *intervals;
static QueueHandle_t rx_queue;
static bool rx_ready;

static TaskHandle_t save_task;
static SemaphoreHandle_t save_lock;
static SemaphoreHandle_t prot_lock;     /* one update_protection at a time */
static portMUX_TYPE st_lock = portMUX_INITIALIZER_UNLOCKED;
static write_status_t status = { .state = WRITE_READ_ONLY, .reason = "starting" };
static volatile int64_t last_write_us;
static volatile bool save_error;
static bool save_hopeless;              /* the error cannot pass by itself: no retries */
static volatile bool saving;
static int64_t last_try_us;

static const rmt_receive_config_t rx_cfg = {
    .signal_range_min_ns = RX_MIN_NS,
    .signal_range_max_ns = RX_IDLE_NS,
    /* Piece by piece (one per DMA block): a whole track written when
     * formatting is far longer than the buffer. */
    .flags.en_partial_rx = 1,
};

const char *disk_write_state_name(write_state_t s)
{
    switch (s) {
    case WRITE_WRITABLE: return "writable";
    case WRITE_PENDING:  return "pending";
    case WRITE_SAVING:   return "saving";
    case WRITE_ERROR:    return "error";
    default:             return "read_only";
    }
}

/* ---- Write protection --------------------------------------------------------- */

/* NULL: the inserted disk may be written; else why not. */
static const char *protect_reason(void)
{
    disk_info_t d;

    if (!rx_ready) {
        return "write receiver not available";
    }
    if (machine_active() != MACHINE_ATARI) {
        return "computer not supported";
    }
    disk_get_current(&d);
    if (d.source == DISK_SRC_NONE) {
        return "no disk";
    }
    if (d.source == DISK_SRC_PSRAM) {
        return "temporary disk (PSRAM)";
    }
    if (d.hfe) {
        return "HFE image (always read-only)";
    }
    if (d.sd_copy) {
        return "played from its copy in the flash (no SD card at start-up)";
    }
    if (d.image_changed) {
        return "the file was replaced or deleted since it was inserted";
    }
    if (d.read_only) {
        return "the file is read-only";
    }
    if (!sd_card_present()) {
        return "no SD card";
    }
    if (!disk_writable_data()) {
        return "no memory to keep the sectors";
    }
    if (save_error) {
        return "saving failed";
    }
    return NULL;
}

static void update_protection(void)
{
    if (prot_lock) {
        xSemaphoreTake(prot_lock, portMAX_DELAY);
    }
    const char *why = protect_reason();
    bool on = why == NULL;

    if (on != drive_writable()) {
        drive_set_writable(on);
        printf("Write: disk %s%s%s\n", on ? "WRITABLE" : "write-protected",
               on ? "" : " - ", on ? "" : why);
    }
    portENTER_CRITICAL(&st_lock);
    status.writable = on;
    status.reason = on ? "" : why;
    portEXIT_CRITICAL(&st_lock);
    if (prot_lock) {
        xSemaphoreGive(prot_lock);
    }
}

void disk_write_refresh(void)
{
    update_protection();                /* at once: callers report the new state */
    if (save_task) {
        xTaskNotify(save_task, 1, eSetBits);
    }
}

/* ---- Receiving and decoding ----------------------------------------------------- */

typedef struct {
    const rmt_symbol_word_t *sym;       /* this piece, in the DMA buffer */
    size_t n;                           /* symbols */
    bool last;                          /* the capture ended (WDATA idle) */
    int64_t end_us;                     /* when this piece came */
} rx_item_t;

static bool IRAM_ATTR rx_done(rmt_channel_handle_t ch, const rmt_rx_done_event_data_t *ev,
                              void *arg)
{
    BaseType_t woken = pdFALSE;
    rx_item_t it = { .sym = ev->received_symbols, .n = ev->num_symbols,
                     .last = ev->flags.is_last, .end_us = esp_timer_get_time() };
    xQueueSendFromISR(rx_queue, &it, &woken);
    return woken == pdTRUE;
}

/* RMT symbols -> times between successive falling edges (write pulses).
 * *total: ticks of all symbols (the length of the capture). */
static int to_intervals(const rmt_symbol_word_t *sym, size_t n, uint16_t *out, size_t max,
                        uint32_t *total)
{
    uint32_t t = 0;
    int64_t last = -1;
    int prev = 1;                       /* WDATA idles HIGH */
    int ni = 0;

    for (size_t i = 0; i < n; i++) {
        unsigned level[2] = { sym[i].level0, sym[i].level1 };
        unsigned dur[2] = { sym[i].duration0, sym[i].duration1 };
        for (int k = 0; k < 2; k++) {
            if (level[k] == 0 && prev == 1) {
                if (last >= 0 && (size_t)ni < max) {
                    uint32_t d = t - (uint32_t)last;
                    out[ni++] = d > 0xffff ? 0xffff : d;
                }
                last = t;
            }
            prev = level[k];
            if (dur[k] == 0) {
                *total = t;
                return ni;              /* end marker */
            }
            t += dur[k];
        }
    }
    *total = t;
    return ni;
}

static void reject(const char *why, const drive_write_start_t *ws)
{
    char line[sizeof(status.last_reject)];
    snprintf(line, sizeof(line), "C%d H%d: %s", ws->cyl, ws->side, why);
    portENTER_CRITICAL(&st_lock);
    status.writes_rejected++;
    memcpy(status.last_reject, line, sizeof(line));
    portEXIT_CRITICAL(&st_lock);
    printf("Write: rejected on %s\n", line);
}

/*
 * Symbols -> intervals (into iv, which may be sym itself: in place), and
 * the capture's own WGATE: just before its first pulse. The next write
 * may have started already (HD: about 2 ms later); taking the newest WGATE
 * would put this sector's data into the next one. false: noise, or
 * rejected (counted).
 */
static bool match_write(const rmt_symbol_word_t *sym, size_t nsym, int64_t end_us,
                        uint16_t *iv, size_t iv_max, int *n_iv, drive_write_start_t *ws)
{
    static uint32_t last_seq;
    uint32_t total = 0;

    *n_iv = to_intervals(sym, nsym, iv, iv_max, &total);
    int64_t start_us = end_us - total / (RX_RESOLUTION_HZ / 1000000) - RX_IDLE_NS / 1000;
    if (!drive_find_write_start(start_us - 3000, start_us + 300, last_seq, ws)) {
        if (drive_find_write_start(start_us - 50000, start_us + 50000, last_seq, ws)) {
            last_seq = ws->seq;
            reject("its WGATE not found (decoded too late?)", ws);
        }
        return false;                   /* else: noise on WDATA, no WGATE */
    }
    last_seq = ws->seq;
    if (!ws->writable) {
        reject("disk was write-protected", ws);
        return false;
    }
    if (esp_timer_get_time() - ws->time_us > 500000) {
        reject("stale", ws);
        return false;
    }
    return true;
}

static void handle_write(const rmt_symbol_word_t *sym, size_t nsym, int64_t end_us)
{
    static uint8_t data[MFM_SECTOR_SIZE];
    drive_write_start_t ws;
    disk_info_t d;
    uint8_t mark;
    int n;

    if (!match_write(sym, nsym, end_us, intervals, RX_SYMBOLS, &n, &ws)) {
        return;
    }
    disk_get_current(&d);
    int cell_ns = MFM_IS_HD(d.sectors) ? 1000 : 2000;     /* 500 / 250 kbit/s */
    mfm_wr_result_t r = mfm_decode_write(intervals, n, RX_TICK_NS, cell_ns, &mark, data);
    if (r != MFM_WR_OK) {
        reject(r == MFM_WR_BAD_CRC ? "CRC error" : r == MFM_WR_SHORT ? "incomplete data"
               : r == MFM_WR_ID_FIELD ? "an ID field in a short write" : "no data mark", &ws);
        return;
    }

    /* Which sector: the ID field that passed just before WGATE. */
    int64_t phase = ws.time_us - ws.index_us;
    if (ws.index_us == 0 || phase < 0 || phase > REV_US + 5000) {
        /* INDEX not seen lately (pin only driven while selected with the
         * motor on, or the stream was realigned since): from the stream. */
        int64_t idx = flux_stream_index_before(ws.time_us);
        phase = ws.time_us - idx;
        if (idx == 0 || phase < 0 || phase > REV_US) {
            reject("no INDEX reference", &ws);
            return;
        }
    }
    /* The data plays this much later than INDEX (late refills). */
    int32_t lag = flux_stream_data_lag_us();
    phase = ((phase - lag) % REV_US + REV_US) % REV_US;
    disk_get_current(&d);
    if (!disk_writable_data() || !d.sectors) {
        reject("no writable disk", &ws);
        return;
    }
    mfm_layout_t layout = mfm_layout(d.sectors);
    uint32_t pos = (uint32_t)(phase * layout.cells / REV_US);
    int sector = 0;
    int off = mfm_sector_at(&layout, ws.cyl, ws.side, pos, &sector);
    if (off < WRITE_OFFSET_MIN || off > WRITE_OFFSET_MAX) {
        char why[112];
        snprintf(why, sizeof(why), "position (%d cells after an ID; cell %lu of %lu, data lag "
                 "%ld us, INDEX period %ld us)", off, (unsigned long)pos,
                 (unsigned long)layout.cells, (long)lag, (long)ws.index_period_us);
        reject(why, &ws);
        return;
    }
    esp_err_t err = disk_write_sector(ws.gen, ws.cyl, ws.side, sector, data);
    if (err != ESP_OK) {
        reject(err == ESP_ERR_INVALID_STATE ? "disk changed" : "outside the image", &ws);
        return;
    }
    last_write_us = esp_timer_get_time();
    portENTER_CRITICAL(&st_lock);
    status.sectors_written++;
    portEXIT_CRITICAL(&st_lock);
    printf("Write: C%d H%d S%d%s (offset %d, data lag %ld us)\n", ws.cyl, ws.side, sector,
           mark == 0xf8 ? " deleted-data mark" : "", off, (long)lag);
    xTaskNotify(save_task, 1, eSetBits);
}

static uint16_t *format_iv;             /* the track's intervals (in track_buf) */
static int format_n;
static void format_apply(const drive_write_start_t *wsp, const disk_info_t *dp, uint8_t *cells,
                         uint8_t *fdata);

/* A whole track (formatting): its sectors replace the track's sectors
 * when the layout fits the image (same number of 512-byte sectors). */
static void handle_format(rmt_symbol_word_t *sym, size_t nsym, int64_t end_us)
{
    uint8_t *cells = NULL, *fdata = NULL;
    drive_write_start_t ws;
    disk_info_t d;
    int n;

    if (!match_write(sym, nsym, end_us, (uint16_t *)sym, TRACK_SYMBOLS, &n, &ws)) {
        return;
    }
    format_iv = (uint16_t *)sym;
    format_n = n;
    disk_get_current(&d);
    if (!disk_writable_data() || !d.sectors) {
        reject("format: no writable disk", &ws);
        return;
    }
    cells = heap_caps_malloc(FMT_CELLS / 8, MALLOC_CAP_SPIRAM);
    fdata = heap_caps_malloc(32 * MFM_SECTOR_SIZE, MALLOC_CAP_SPIRAM);
    if (!cells || !fdata) {
        free(cells);
        free(fdata);
        reject("format: no memory", &ws);
        return;
    }
    format_apply(&ws, &d, cells, fdata);
    free(cells);
    free(fdata);
}

static void format_apply(const drive_write_start_t *wsp, const disk_info_t *dp, uint8_t *cells,
                         uint8_t *fdata)
{
    drive_write_start_t ws = *wsp;
    disk_info_t d = *dp;
    mfm_fmt_sector_t f[32];
    char why[112] = "";
    int n = format_n;
    int got = mfm_decode_track_write(format_iv, n, RX_TICK_NS,
                                     MFM_IS_HD(d.sectors) ? 1000 : 2000, cells, FMT_CELLS,
                                     f, fdata, 32);
    uint32_t seen = 0;
    if (got == 0) {
        snprintf(why, sizeof(why), "format: no ID fields found (other density than the disk?)");
    } else if (got != d.sectors) {
        snprintf(why, sizeof(why), "format: %d sectors per track, the disk has %d (its layout "
                 "cannot change)", got, d.sectors);
    }
    for (int k = 0; k < got && !why[0]; k++) {
        if (!f[k].id_ok) {
            snprintf(why, sizeof(why), "format: CRC error in ID field %d", k + 1);
        } else if (f[k].n != 2) {
            snprintf(why, sizeof(why), "format: sectors of %d bytes (only 512)", 128 << (f[k].n & 3));
        } else if (f[k].c != ws.cyl || f[k].h != ws.side) {
            snprintf(why, sizeof(why), "format: ID fields say C%d H%d", f[k].c, f[k].h);
        } else if (f[k].r < 1 || f[k].r > d.sectors || (seen & (1u << f[k].r))) {
            snprintf(why, sizeof(why), "format: sector numbers are not 1..%d", d.sectors);
        } else if (!f[k].data_ok) {
            snprintf(why, sizeof(why), "format: data field of sector %d missing or bad", f[k].r);
        }
        seen |= 1u << f[k].r;
    }
    if (why[0]) {
        reject(why, &ws);
        return;
    }
    for (int k = 0; k < got; k++) {
        esp_err_t err = disk_write_sector(ws.gen, ws.cyl, ws.side, f[k].r, fdata + k * MFM_SECTOR_SIZE);
        if (err != ESP_OK) {
            reject(err == ESP_ERR_INVALID_STATE ? "format: disk changed" : "format: outside the image",
                   &ws);
            return;
        }
    }
    last_write_us = esp_timer_get_time();
    portENTER_CRITICAL(&st_lock);
    status.sectors_written += got;
    portEXIT_CRITICAL(&st_lock);
    printf("Write: C%d H%d formatted (%d sectors)\n", ws.cyl, ws.side, got);
    xTaskNotify(save_task, 1, eSetBits);
}

static bool arm(void)
{
    if (rmt_receive(rx_chan, rx_buf, RX_SYMBOLS * sizeof(rmt_symbol_word_t), &rx_cfg) == ESP_OK) {
        return true;
    }
    printf("Write: receiver failed - disks stay write-protected\n");
    rx_ready = false;
    disk_write_refresh();
    return false;
}

typedef struct {
    uint8_t slot;
    bool track;                         /* in track_buf (formatting) */
    size_t n;
    int64_t end_us;
} decode_item_t;

static void drop(const char *why)
{
    portENTER_CRITICAL(&st_lock);
    status.writes_rejected++;
    snprintf(status.last_reject, sizeof(status.last_reject), "%s", why);
    portEXIT_CRITICAL(&st_lock);
}

/* High priority, core 0 (away from WiFi): collect the pieces of a capture,
 * re-arm at its end, hand it over. */
static void rx_task(void *arg)
{
    rx_item_t it;
    uint32_t next = 0;
    rmt_symbol_word_t *cur = NULL;      /* the capture being collected */
    size_t cur_n = 0, cap = 0;
    bool cur_track = false;
    const char *dropped = NULL;
    uint8_t slot = 0;

    if (!arm()) {
        vTaskDelete(NULL);
    }
    while (true) {
        xQueueReceive(rx_queue, &it, portMAX_DELAY);
        if (!cur && !dropped) {
            if (uxQueueSpacesAvailable(decode_queue) > 0) {
                slot = next % RX_SLOTS;
                cur = rx_slot[slot];
                cap = SLOT_SYMBOLS;
                cur_n = 0;
                cur_track = false;
            } else {
                dropped = "decoder behind: write dropped";
            }
        }
        if (cur && cur_n + it.n > cap && !cur_track) {
            /* Longer than a sector: a whole track (formatting). */
            if (track_busy) {
                dropped = "format: the previous track is still being decoded";
            } else {
                if (!track_buf) {
                    track_buf = heap_caps_malloc(TRACK_SYMBOLS * sizeof(rmt_symbol_word_t),
                                                 MALLOC_CAP_SPIRAM);
                }
                if (!track_buf) {
                    dropped = "format: no memory for the track";
                } else {
                    memcpy(track_buf, cur, cur_n * sizeof(rmt_symbol_word_t));
                    cur = track_buf;
                    cap = TRACK_SYMBOLS;
                    cur_track = true;
                    track_busy = true;
                }
            }
            if (dropped) {
                cur = NULL;
            }
        }
        if (cur) {
            size_t n = it.n <= cap - cur_n ? it.n : cap - cur_n;
            memcpy(cur + cur_n, it.sym, n * sizeof(rmt_symbol_word_t));
            cur_n += n;
        }
        if (!it.last) {
            continue;
        }
        if (!arm()) {
            vTaskDelete(NULL);
        }
        uint32_t us = (uint32_t)(esp_timer_get_time() - it.end_us);
        if (us > rx_arm_max_us) {
            rx_arm_max_us = us;
        }
        if (cur && cur_n >= 64) {       /* a sector write has thousands of pulses */
            decode_item_t d = { .slot = slot, .track = cur_track, .n = cur_n, .end_us = it.end_us };
            xQueueSend(decode_queue, &d, 0);
            if (!cur_track) {
                next++;
            }
        } else if (cur_track) {
            track_busy = false;
        } else if (dropped) {
            drop(dropped);
        }
        cur = NULL;
        dropped = NULL;
    }
}

/* Decoding, applying, and the track rebuild: lower priority. */
static void decode_task(void *arg)
{
    decode_item_t d;

    while (true) {
        xQueueReceive(decode_queue, &d, portMAX_DELAY);
        if (d.track) {
            handle_format(track_buf, d.n, d.end_us);
            free(track_buf);            /* about 400 KiB: only while formatting */
            track_buf = NULL;
            track_busy = false;
        } else {
            handle_write(rx_slot[d.slot], d.n, d.end_us);
        }
    }
}

/* ---- Saving ------------------------------------------------------------------------ */

static int bits(uint32_t m)
{
    int n = 0;
    for (; m; m &= m - 1) {
        n++;
    }
    return n;
}

/*
 * The snapshot into the flash copy (journal), then into the file on the
 * card. ESP_ERR_INVALID_STATE: the file is not the inserted disk any more
 * (a retry does not help); other errors may pass (card back, ...).
 */
static esp_err_t save_journal(const disk_snapshot_t *snap, char *msg, size_t msz)
{
    disk_info_t d;
    disk_copy_info_t ci;
    esp_err_t err;

    disk_get_current(&d);
    if (d.source != DISK_SRC_SD || d.sd_copy || d.size != snap->size) {
        snprintf(msg, msz, "not a disk from the SD card");
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t crc = snap->crc;
    int64_t t0 = esp_timer_get_time();

    disk_copy_lock();
    /* 1. The flash copy: only the changed blocks when it is this disk as
     * it was before these changes, else the whole image; nothing when it
     * holds these changes already (a retry). */
    bool have = disk_copy_get(&ci) && strcmp(ci.path, d.sd_path) == 0 && ci.size == snap->size;
    bool journaled = have && ci.crc == crc && ci.pending;
    if (journaled) {
        err = ESP_OK;
    } else if (have && ci.crc == d.crc32) {
        err = disk_copy_patch_begin(snap->size);
        for (uint32_t i = 0; i < 32 && err == ESP_OK; i++) {
            if ((snap->mask & (1u << i)) && i * RF_COPY_BLOCK < snap->size) {
                err = disk_copy_patch(i * RF_COPY_BLOCK, snap->blk[i]);
            }
        }
    } else {
        err = disk_copy_begin(snap->size);
        for (uint32_t i = 0, off = 0; off < snap->size && err == ESP_OK; i++, off += RF_COPY_BLOCK) {
            err = disk_copy_write(snap->blk[i], snap->size - off < RF_COPY_BLOCK ? snap->size - off
                                                                               : RF_COPY_BLOCK);
        }
    }
    if (err == ESP_OK && !journaled) {
        ci = (disk_copy_info_t) { .size = snap->size, .crc = crc, .pending = true,
                                  .base_crc = d.file_crc };
        snprintf(ci.path, sizeof(ci.path), "%s", d.sd_path);
        err = disk_copy_commit(&ci);
    }
    if (err != ESP_OK) {
        disk_copy_unlock();
        snprintf(msg, msz, "flash: %s", esp_err_to_name(err));
        return err;
    }
    disk_note_saved(snap->gen, crc, d.file_crc);    /* safe in the journal */
#if SAVE_TEST_PAUSE_MS
    /* Test build only: time to cut the power between journal and card. */
    printf("Write: TEST - changes are in the flash journal; pausing %d s before the SD card\n",
           SAVE_TEST_PAUSE_MS / 1000);
    vTaskDelay(pdMS_TO_TICKS(SAVE_TEST_PAUSE_MS));
#endif
    int64_t t1 = esp_timer_get_time();

    /* 2. The file on the card: only when it still is the file the changes
     * belong to (or already the new version: a retry). When it was
     * replaced or deleted meanwhile, the changes go into a new file. */
    uint32_t fcrc = 0, fsize = 0;
    sd_result_t r = d.image_changed ? SD_NOT_FOUND : sd_card_file_crc(d.sd_path, &fcrc, &fsize);
    if (r == SD_NOT_FOUND || (r == SD_OK && (fsize != snap->size ||
                                             (fcrc != d.file_crc && fcrc != crc)))) {
        char saved[SD_REL_MAX + 1];
        r = sd_card_save_changes(d.sd_path, snap->blk, snap->size, RF_COPY_BLOCK, crc, saved,
                                 sizeof(saved));
        if (r == SD_OK) {
            disk_copy_mark_synced();
            disk_note_sd_changed(d.sd_path, false);     /* this disk is not that file */
            portENTER_CRITICAL(&st_lock);
            snprintf(status.note, sizeof(status.note), "changes saved as %s", saved);
            portEXIT_CRITICAL(&st_lock);
            printf("Write: %s was replaced or deleted meanwhile - changes saved as %s\n",
                   d.sd_path, saved);
            disk_copy_unlock();
            return ESP_OK;
        }
    } else if (r == SD_OK && fcrc != crc) {
        /* Earlier changes not on the card yet: everything. */
        uint32_t mask = d.file_crc == d.crc32 ? snap->mask : UINT32_MAX;
        r = sd_card_update(d.sd_path, snap->blk, snap->size, mask, RF_COPY_BLOCK);
        if (r == SD_OK) {
            r = sd_card_file_crc(d.sd_path, &fcrc, &fsize);
        }
        if (r == SD_OK && fcrc != crc) {
            snprintf(msg, msz, "the file on the SD card reads back wrong");
            err = ESP_FAIL;
        }
    }
    if (r != SD_OK && err == ESP_OK) {
        snprintf(msg, msz, "SD card: %s", sd_result_name(r));
        err = ESP_FAIL;
    }
    if (err == ESP_OK) {
        disk_note_saved(snap->gen, crc, crc);
        settings_set_last_sd(d.sd_path, crc);
        disk_copy_mark_synced();
    }
    disk_copy_unlock();
    printf("Write: %s %d block(s) of %s (CRC32 %08lx): flash %lld ms, SD card %lld ms\n",
           err == ESP_OK ? "saved" : "saved in the flash only:", bits(snap->mask), d.sd_path,
           (unsigned long)crc, (t1 - t0) / 1000, (esp_timer_get_time() - t1) / 1000);
    return err;
}

static esp_err_t save_now(void)
{
    disk_snapshot_t snap;
    esp_err_t err;

    xSemaphoreTake(save_lock, portMAX_DELAY);
    err = disk_snapshot(&snap);
    if (err == ESP_ERR_NOT_FOUND) {
        xSemaphoreGive(save_lock);
        return ESP_OK;                  /* nothing to save */
    }
    saving = true;
    last_try_us = esp_timer_get_time();
    char msg[96] = "";
    if (err == ESP_OK) {
        err = save_journal(&snap, msg, sizeof(msg));
        if (err != ESP_OK) {
            disk_snapshot_failed(&snap);    /* still to be saved */
        }
        disk_snapshot_release(&snap);
    } else {
        snprintf(msg, sizeof(msg), "no memory for a copy of the changed blocks");
    }
    saving = false;
    portENTER_CRITICAL(&st_lock);
    if (err == ESP_OK) {
        status.saves++;
        status.last_save_us = esp_timer_get_time();
        status.error[0] = 0;
    }
    portEXIT_CRITICAL(&st_lock);
    if (err != ESP_OK) {
        portENTER_CRITICAL(&st_lock);
        memcpy(status.error, msg, sizeof(status.error));
        portEXIT_CRITICAL(&st_lock);
        printf("Write: SAVING FAILED (%s) - disk write-protected, changes kept in memory\n", msg);
    }
    save_error = err != ESP_OK;
    save_hopeless = err == ESP_ERR_INVALID_STATE;
    xSemaphoreGive(save_lock);
    update_protection();
    return err;
}

static void save_task_fn(void *arg)
{
    int64_t motor_off_since = 0;        /* 0: motor on */
    int64_t idle_since = 0;             /* 0: drive selected (or WGATE) */

    while (true) {
        xTaskNotifyWait(0, UINT32_MAX, NULL, pdMS_TO_TICKS(100));
        int64_t now = esp_timer_get_time();
        drive_status_t ds;
        drive_peek(&ds);
        if (!ds.armed) {
            /* Not armed (computer off: its lines read active): idle. */
            ds.selected = ds.motor = ds.wgate = false;
        }
        if (ds.motor || ds.wgate) {
            motor_off_since = 0;
        } else if (!motor_off_since) {
            motor_off_since = now;
        }
        if (ds.selected || ds.wgate) {
            idle_since = 0;
        } else if (!idle_since) {
            idle_since = now;
        }
        /* One save per disk operation: when the motor has been off for
         * SAVE_DELAY_MS (TOS switches it off about 2 s after the last
         * access). The MOTOR line can read as on all the time (seen on the
         * rev 2 board with the ST idle; the input has no pull-up), so also
         * when the drive has not been selected for SAVE_IDLE_MS.
         * Last resort: SAVE_MAX_MS after the last write. */
        bool quiet = (motor_off_since && now - motor_off_since >= SAVE_DELAY_MS * 1000LL) ||
                     (idle_since && now - idle_since >= SAVE_IDLE_MS * 1000LL);
        bool overdue = now - last_write_us >= SAVE_MAX_MS * 1000LL;
        if (disk_dirty() && !save_error && !ds.wgate && (quiet || overdue)) {
            save_now();
        } else if (disk_dirty() && save_error && !save_hopeless &&
                   now - last_try_us >= RETRY_MS * 1000LL) {
            save_now();                 /* e.g. storage was freed meanwhile */
        }
        if (!disk_dirty() && save_error) {
            save_error = false;         /* nothing left to save */
        }
        /* The data lags INDEX (late refills): realign while nobody reads.
         * Writing corrects for the lag until then. */
        int32_t lag = flux_stream_data_lag_us();
        if ((lag > 100 || lag < -100) && !ds.selected && !ds.wgate) {
            printf("Write: data lagged INDEX by %ld us - flux stream realigned\n", (long)lag);
            flux_stream_resync();
        }
        update_protection();
    }
}

esp_err_t disk_write_flush(void)
{
    if (!save_lock) {
        return ESP_OK;                  /* writing not initialised: never dirty */
    }
    /* Protect first, then let a write that is being received finish. */
    drive_set_writable(false);
    vTaskDelay(pdMS_TO_TICKS(60));
    esp_err_t err = disk_dirty() ? save_now() : ESP_OK;
    if (err == ESP_OK && disk_dirty()) {
        err = save_now();
    }
    update_protection();
    return err;
}

bool disk_write_unsaved(void)
{
    return disk_dirty();
}

void disk_write_status(write_status_t *st)
{
    portENTER_CRITICAL(&st_lock);
    *st = status;
    portEXIT_CRITICAL(&st_lock);
    st->rx_arm_max_us = rx_arm_max_us;
    bool dirty = disk_dirty();
    st->state = saving ? WRITE_SAVING
                : save_error && dirty ? WRITE_ERROR
                : dirty ? WRITE_PENDING
                : st->writable ? WRITE_WRITABLE : WRITE_READ_ONLY;
}

/* ---- Start-up ------------------------------------------------------------------------ */

void disk_write_reserve(void)
{
    if (!rx_buf) {
        rx_buf = heap_caps_aligned_alloc(64, RX_SYMBOLS * sizeof(rmt_symbol_word_t),
                                         MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    }
}

esp_err_t disk_write_init(void)
{
    save_lock = xSemaphoreCreateMutex();
    prot_lock = xSemaphoreCreateMutex();
    rx_queue = xQueueCreate(16, sizeof(rx_item_t));
    disk_write_reserve();           /* normally done early in the start */
    decode_queue = xQueueCreate(RX_INFLIGHT - 1, sizeof(decode_item_t));
    bool slots = true;
    for (int i = 0; i < RX_SLOTS; i++) {
        rx_slot[i] = heap_caps_malloc(SLOT_SYMBOLS * sizeof(rmt_symbol_word_t), MALLOC_CAP_SPIRAM);
        slots = slots && rx_slot[i];
    }
    intervals = heap_caps_malloc(RX_SYMBOLS * sizeof(uint16_t), MALLOC_CAP_SPIRAM);

    esp_err_t err = ESP_ERR_NO_MEM;
    if (save_lock && rx_queue && decode_queue && rx_buf && slots && intervals) {
        const rmt_rx_channel_config_t cfg = {
            .gpio_num = PIN_FDD_WDATA,
            .clk_src = RMT_CLK_SRC_DEFAULT,
            .resolution_hz = RX_RESOLUTION_HZ,
            .mem_block_symbols = RX_SYMBOLS,   /* with DMA: sets the descriptor count */
            .flags.with_dma = 1,
        };
        err = rmt_new_rx_channel(&cfg, &rx_chan);
        if (err == ESP_OK) {
            const rmt_rx_event_callbacks_t cbs = { .on_recv_done = rx_done };
            err = rmt_rx_register_event_callbacks(rx_chan, &cbs, NULL);
        }
        if (err == ESP_OK) {
            err = rmt_enable(rx_chan);
        }
    }
    rx_ready = err == ESP_OK;
    printf("Write: receiver %s (WDATA GPIO%d, RMT RX + DMA, %u symbols; internal DMA RAM "
           "left %u, largest block %u)\n",
           rx_ready ? "ready" : esp_err_to_name(err), PIN_FDD_WDATA, RX_SYMBOLS,
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (rx_ready) {
        xTaskCreatePinnedToCore(rx_task, "fdd_rx", 3072, NULL, 23, NULL, 0);
        /* Stacks in PSRAM (internal RAM is short): no internal flash use. */
        xTaskCreatePinnedToCoreWithCaps(decode_task, "fdd_write", 4096, NULL, 12, NULL, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    xTaskCreatePinnedToCoreWithCaps(save_task_fn, "fdd_save", 4096, NULL, 3, &save_task, 1,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return err;
}
