/*
 * The active floppy. See disk_image.h.
 *
 * Images are raw .ST sector dumps (79-84 cylinders, 9-11 x 512 bytes, 1 or
 * 2 sides) or HFE files, from the SD card (or the copy of the last one in
 * the flash, disk_copy.h) or a temporary upload. Every
 * track is encoded once into a PSRAM track buffer (84 x 2 x 13000 bytes,
 * HD 84 x 2 x 25000), so a STEP or SIDE change never waits for encoding;
 * side 1 of a single-sided image is an unformatted track. New images go
 * into the inactive buffer and are verified before the buffers are
 * swapped; HD uses both buffers (see disk_image.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "disk_image.h"
#include "drive_emu.h"
#include "flux_stream.h"
#include "hfe.h"
#include "st_image.h"
#include "ext_flash.h"
#include "disk_title.h"
#include "disk_copy.h"
#include "esp_rom_crc.h"
#include "flash_layout.h"
#include "sd_card.h"
#include "settings.h"

uint8_t *volatile disk_tracks;
volatile uint32_t disk_track_stride = MFM_DD_BYTES;
volatile uint32_t disk_track_cells = MFM_TRACK_CELLS;
volatile uint8_t disk_tracks_kind = DISK_TRACKS_MFM;

/*
 * The track region: two DD buffers (dd_buf[0], dd_buf[1]) or one HD disk
 * from its start. While it is rebuilt for HD the drive plays blank_track
 * (stride 0: every track the same, MFM_MAX_BYTES long, no disk). The flux
 * ISR reads disk_tracks and disk_track_stride separately, so a change of
 * stride always goes through the blank track: stride 0 is set before the
 * pointer to the blank track, and a new pointer before its stride.
 */
static uint8_t *region;
static uint8_t *dd_buf[2];
static uint8_t *blank_track;
static uint8_t *active_ptr;         /* the tracks in use */
static bool active_hd;              /* they fill the region */
static disk_info_t current = { .source = DISK_SRC_NONE };
static portMUX_TYPE info_lock = portMUX_INITIALIZER_UNLOCKED;

/* .ST order: cylinder, then head, then sectors 1..9. */
static const uint8_t *sector_data(const uint8_t *raw, const disk_info_t *g, int cyl, int head)
{
    return raw + (size_t)(cyl * g->heads + head) * g->sectors * MFM_SECTOR_SIZE;
}

static uint8_t *track_ptr(uint8_t *buf, uint32_t stride, int cyl, int head)
{
    return buf + (size_t)(cyl * DISK_MAX_HEADS + head) * stride;
}

static uint8_t *prepared_ptr;       /* where the next disk is built */
static uint32_t prepared_stride;
static bool prepared_hd;
static uint32_t prepared_cells;     /* track length in the inactive buffer */
static uint8_t prepared_kind;       /* DISK_TRACKS_* in the inactive buffer */

/* The DD buffer not in use (only while no HD disk is active). */
static uint8_t *inactive_dd(void)
{
    return active_ptr == dd_buf[1] ? dd_buf[0] : dd_buf[1];
}

/* A work buffer for one track: internal RAM if there is room. */
static uint8_t *track_work_alloc(void)
{
    return heap_caps_malloc_prefer(MFM_MAX_BYTES, 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

/*
 * Sector data of the active disk, kept for writing (.ST from the SD
 * card): written sectors are patched here, their track is encoded
 * again, and the changed 64 KiB regions are marked in dirty_mask until
 * they are saved.
 */
static SemaphoreHandle_t raw_lock;
static uint8_t *active_raw;         /* NULL: disk not writable */
static uint8_t *prepared_raw;       /* copy taken by disk_prepare() */
static disk_info_t active_geo;      /* geometry and id belonging to active_raw */
static uint32_t dirty_mask;         /* bit i: 64 KiB region i changed */
/* The snapshot being saved (copy on write, under raw_lock): its blocks
 * point into raw_of_snap where they were not copied. A disk change while
 * it lives hands the old sectors over (freed at the release). */
static disk_snapshot_t *live_snap;
static uint8_t *raw_of_snap;
static bool snap_owns_raw;
static uint32_t snap_copied;        /* bit i: blk[i] is a copy (heap) */
#define DIRTY_REGION    (64u * 1024u)
_Static_assert(DIRTY_REGION == RF_COPY_BLOCK, "a changed region is one block of the flash copy");
_Static_assert(DIRTY_REGION == DISK_SNAP_BLOCK, "snapshot blocks are the changed regions");
_Static_assert((uint64_t)DISK_SNAP_BLOCK * DISK_SNAP_BLOCKS >= ST_MAX_SIZE, "an image fits a snapshot");

/* The old sectors are going: a live snapshot keeps them (raw_lock held).
 * true: the caller must not free them. */
static bool snap_keeps(uint8_t *old)
{
    if (old && live_snap && old == raw_of_snap) {
        snap_owns_raw = true;
        return true;
    }
    return false;
}
volatile uint32_t disk_media_gen;   /* +1 per disk change */

/*
 * Encode all tracks of raw into buf. Side 1 of a single-sided image and the
 * cylinders beyond the image up to DISK_MAX_CYLS are unformatted tracks
 * of the same length. raw NULL: no disk, all tracks unformatted.
 */
static esp_err_t build_tracks(uint8_t *buf, uint32_t stride, const uint8_t *raw,
                              const disk_info_t *g, uint32_t *cells_out)
{
    static uint8_t *blank;          /* unformatted track, rebuilt per length */
    static uint32_t blank_cells;
    mfm_layout_t layout = mfm_layout(raw ? g->sectors : MFM_MIN_SECTORS);
    uint8_t *work = track_work_alloc();

    if (layout.cells / 8 > stride) {
        free(work);
        return ESP_ERR_INVALID_SIZE;
    }
    if (!blank) {
        blank = track_work_alloc();
    }
    if (!work || !blank) {
        free(work);
        return ESP_ERR_NO_MEM;
    }
    if (blank_cells != layout.cells) {
        mfm_build_blank_track(blank, layout.cells);
        blank_cells = layout.cells;
    }
    for (int cyl = 0; cyl < DISK_MAX_CYLS; cyl++) {
        for (int head = 0; head < DISK_MAX_HEADS; head++) {
            const uint8_t *src = blank;
            if (raw && cyl < g->cylinders && head < g->heads) {
                mfm_build_track(work, &layout, sector_data(raw, g, cyl, head), cyl, head);
                src = work;
            }
            memcpy(track_ptr(buf, stride, cyl, head), src, layout.cells / 8);
        }
    }
    free(work);
    *cells_out = layout.cells;
    return ESP_OK;
}

/*
 * Background check of the active disk: decode every track again and
 * compare with the image. Runs after a switch on its own copy of the
 * image; a new switch aborts it instead of waiting for it.
 */
static struct {
    uint8_t *raw;               /* own copy, freed by the task */
    disk_info_t geo;
    const uint8_t *tracks;
    uint32_t stride;
} verify_job;
static volatile bool verify_running;
static volatile bool verify_abort;

static void verify_task(void *arg)
{
    int64_t t0 = esp_timer_get_time();
    int bad = 0, done = 0;

    const disk_info_t *g = &verify_job.geo;
    mfm_layout_t layout = mfm_layout(g->sectors);

    for (int cyl = 0; cyl < g->cylinders && !verify_abort; cyl++) {
        for (int head = 0; head < g->heads; head++) {
            const uint8_t *t = track_ptr((uint8_t *)verify_job.tracks, verify_job.stride,
                                         cyl, head);
            if (mfm_verify_track(t, &layout, sector_data(verify_job.raw, g, cyl, head),
                                 cyl, head) != g->sectors) {
                bad++;
            }
            done++;
        }
        vTaskDelay(1);
    }
    if (verify_abort) {
        printf("MFM verify: aborted (disk change or store)\n");
    } else {
        printf("MFM verify: %d/%d tracks OK (%lld ms, background)%s\n", done - bad, done,
               (esp_timer_get_time() - t0) / 1000, bad ? " - ERRORS" : "");
    }
    free(verify_job.raw);
    verify_running = false;
    vTaskDelete(NULL);
}

static void verify_stop(void)
{
    if (verify_running) {
        verify_abort = true;
        while (verify_running) {
            vTaskDelay(1);      /* at most one track (~12 ms) */
        }
        verify_abort = false;
    }
}

void disk_verify_cancel(void)
{
    verify_stop();
}

/* Check the active tracks against raw in the background (raw is copied). */
static void verify_start(const uint8_t *raw, const disk_info_t *g)
{
    uint32_t size = g->size;
    verify_stop();
    if (!DISK_BACKGROUND_VERIFY) {
        return;
    }
    uint8_t *copy = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!copy) {
        printf("MFM verify: skipped (no memory)\n");
        return;
    }
    memcpy(copy, raw, size);
    verify_job.raw = copy;
    verify_job.geo = *g;
    verify_job.tracks = active_ptr;
    verify_job.stride = disk_track_stride;
    verify_running = true;
    /* Lowest priority, on the core that does not run the GPIO/RMT ISRs. */
    xTaskCreatePinnedToCore(verify_task, "mfm_verify", 4096, NULL, 1, NULL, 1);
}

static void (*change_cb)(void);

void disk_set_change_callback(void (*cb)(void))
{
    change_cb = cb;
}

static void set_current(const disk_info_t *info)
{
    portENTER_CRITICAL(&info_lock);
    current = *info;
    portEXIT_CRITICAL(&info_lock);
    if (change_cb) {
        change_cb();
    }
}

void disk_get_current(disk_info_t *info)
{
    portENTER_CRITICAL(&info_lock);
    *info = current;
    portEXIT_CRITICAL(&info_lock);
}

void disk_note_root_changed(void)
{
    portENTER_CRITICAL(&info_lock);
    if (current.source == DISK_SRC_SD) {
        current.image_changed = true;
    }
    portEXIT_CRITICAL(&info_lock);
}

void disk_note_sd_read_only(const char *path, bool ro)
{
    portENTER_CRITICAL(&info_lock);
    if (current.source == DISK_SRC_SD && strcmp(current.sd_path, path) == 0) {
        current.read_only = ro;
    }
    portEXIT_CRITICAL(&info_lock);
}

void disk_note_saved(uint32_t gen, uint32_t crc, uint32_t file_crc)
{
    xSemaphoreTake(raw_lock, portMAX_DELAY);
    if (gen == disk_media_gen) {
        active_geo.crc32 = crc;
        active_geo.file_crc = file_crc;
        portENTER_CRITICAL(&info_lock);
        current.crc32 = crc;
        current.file_crc = file_crc;
        portEXIT_CRITICAL(&info_lock);
    }
    xSemaphoreGive(raw_lock);
}

void disk_note_sd_changed(const char *path, bool folder)
{
    size_t n = strlen(path);

    portENTER_CRITICAL(&info_lock);
    if (current.source == DISK_SRC_SD &&
        (folder ? strncmp(current.sd_path, path, n) == 0 && current.sd_path[n] == '/'
                : strcmp(current.sd_path, path) == 0)) {
        current.image_changed = true;
    }
    portEXIT_CRITICAL(&info_lock);
}

/* The old image library's catalogs (before the SD card): erased once. */
static void erase_old_library(void)
{
    static const uint32_t magics[] = { 0x4c494652 /* "RFIL" */, 0x4c534652 /* "RFSL" */,
                                       0x54434652 /* "RFCT" */ };
    static const uint32_t addrs[] = { 0x000000, 0x006000, 0x001000, 0x002000, 0x003000 };
    bool found = false;

    for (size_t i = 0; i < sizeof(addrs) / sizeof(addrs[0]) && !found; i++) {
        uint32_t m = 0;
        ext_flash_read(addrs[i], &m, sizeof(m));
        for (size_t k = 0; k < sizeof(magics) / sizeof(magics[0]); k++) {
            found |= m == magics[k];
        }
    }
    if (found) {
        esp_err_t err = ext_flash_erase(RF_OLD_CATALOGS, RF_OLD_CATALOGS_SIZE);
        printf("Flash: old image library erased%s (images live on the SD card now)\n",
               err == ESP_OK ? "" : " - FAILED");
    }
}

static bool is_hfe_name(const char *path)
{
    size_t n = strlen(path);
    return n >= 4 && strcasecmp(path + n - 4, ".hfe") == 0;
}

/* ---- HFE: packed tracks, read as a stream (SD card or the flash copy) -------- */

typedef struct {
    hfe_stream_t stream;
    uint32_t crc;
} hfe_load_t;

static bool hfe_feed(void *ctx, const uint8_t *data, uint32_t len)
{
    hfe_load_t *l = ctx;
    l->crc = esp_rom_crc32_le(l->crc, data, len);
    return hfe_stream_feed(&l->stream, data, len) == HFE_OK;
}

/*
 * The HFE file info->sd_path (from the card, or from the flash copy when
 * from_copy) -> packed tracks in buf. Fills in size, CRC and geometry.
 * ESP_ERR_NOT_FOUND: no card or the card cannot be read (the copy may help).
 */
static esp_err_t build_hfe_from(uint8_t *buf, disk_info_t *info, bool from_copy)
{
    static uint8_t chunk[8192];
    disk_copy_info_t ci;
    uint32_t size = 0;
    bool dir = false;

    if (from_copy) {
        if (!disk_copy_get(&ci)) {
            return ESP_FAIL;
        }
        size = ci.size;
    } else {
        sd_result_t r = sd_card_stat(info->sd_path, &dir, &size);
        if (r != SD_OK || dir) {
            return r == SD_NO_CARD || r == SD_IO ? ESP_ERR_NOT_FOUND : ESP_FAIL;
        }
    }
    hfe_load_t *l = heap_caps_malloc(sizeof(*l), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *region = heap_caps_malloc(HFE_REGION_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!l || !region) {
        free(l);
        free(region);
        return ESP_ERR_NO_MEM;
    }
    int64_t t0 = esp_timer_get_time();
    hfe_pack_t pack;
    hfe_pack_init(&pack, buf, DISK_TRACKS_BYTES);
    hfe_stream_init(&l->stream, size, region, &pack);
    l->crc = 0;
    esp_err_t err = ESP_OK;
    if (from_copy) {
        for (uint32_t off = 0; off < size && err == ESP_OK; off += sizeof(chunk)) {
            uint32_t n = size - off < sizeof(chunk) ? size - off : sizeof(chunk);
            err = disk_copy_read(off, chunk, n);
            if (err == ESP_OK && !hfe_feed(l, chunk, n)) {
                err = ESP_FAIL;
            }
        }
        if (err == ESP_OK && l->crc != ci.crc) {
            err = ESP_ERR_INVALID_CRC;
        }
    } else {
        /* Piece by piece: the card is free for others in between. */
        sd_reader_t *rd = NULL;
        uint32_t got = 0, n = 0;
        sd_result_t r = sd_card_reader_open(info->sd_path, size, &rd, &n);
        if (r != SD_OK || n != size) {
            err = r == SD_NO_CARD || r == SD_IO ? ESP_ERR_NOT_FOUND : ESP_FAIL;
        }
        for (uint32_t off = 0; err == ESP_OK && off < size; off += got) {
            uint32_t want = size - off < sizeof(chunk) ? size - off : sizeof(chunk);
            if (sd_card_reader_read(rd, chunk, want, &got) != SD_OK) {
                err = ESP_ERR_NOT_FOUND;        /* card taken out */
            } else if (!hfe_feed(l, chunk, got)) {
                err = ESP_FAIL;
            }
        }
        sd_card_reader_close(rd);
    }
    hfe_result_t hr = hfe_stream_end(&l->stream);
    const hfe_info_t *hi = hfe_stream_info(&l->stream);
    if (err == ESP_OK && hr != HFE_OK) {
        err = ESP_FAIL;
    }
    if (err == ESP_OK) {
        info->size = size;
        info->crc32 = l->crc;
        info->cylinders = hi->cylinders;
        info->heads = hi->sides;
        info->sectors = 0;
        info->hfe = true;
        info->sd_copy = from_copy;
        prepared_kind = DISK_TRACKS_HFE;
        prepared_cells = MFM_TRACK_CELLS;   /* what the ST encoder would read: in bounds */
        printf("HFE tracks: %s, %lu KiB of track buffer, %lld ms%s\n", hi->detail,
               (unsigned long)(hi->bytes_needed / 1024), (esp_timer_get_time() - t0) / 1000,
               from_copy ? " (from the copy in the flash)" : "");
    } else {
        printf("ERROR: HFE %s: %s (%s)\n", info->sd_path, esp_err_to_name(err),
               hr != HFE_OK ? hi->detail : "data");
    }
    free(region);
    free(l);
    return err;
}

/* ---- Start-up disk -------------------------------------------------------------- */

/* The start-up .ST from the SD card. ESP_ERR_NOT_FOUND: no card or the
 * card cannot be read (the copy may help); ESP_FAIL: not usable. */
static esp_err_t load_boot_sd(const char *path, uint8_t **raw, disk_info_t *info)
{
    uint8_t *buf;
    uint32_t size;
    st_info_t st;
    int64_t t0 = esp_timer_get_time();

    sd_result_t r = sd_card_load(path, ST_MAX_SIZE, &buf, &size);
    if (r != SD_OK) {
        printf("Last disk: %s on the SD card: %s\n", path, sd_result_name(r));
        /* A card without the file means it was deleted: then no copy either. */
        return r == SD_NO_CARD || r == SD_IO ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    if (st_check_image(buf, size, &st) != ST_OK) {
        printf("Last disk: %s on the SD card: %s\n", path, st.detail);
        free(buf);
        return ESP_FAIL;
    }
    info->size = size;
    info->crc32 = info->file_crc = esp_rom_crc32_le(0, buf, size);
    info->keep_sectors = true;
    sd_card_get_read_only(path, &info->read_only);
    printf("Last disk: %s (SD card, %lu bytes, CRC32 %08lx, read in %lld ms)\n", path,
           (unsigned long)size, (unsigned long)info->crc32, (esp_timer_get_time() - t0) / 1000);
    *raw = buf;
    return ESP_OK;
}

/* The start-up .ST from its copy in the flash. */
static esp_err_t load_boot_copy(uint8_t **raw, disk_info_t *info)
{
    disk_copy_info_t ci;

    if (!disk_copy_get(&ci) || ci.hfe) {
        return ESP_FAIL;
    }
    uint8_t *buf = heap_caps_malloc(ci.size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        return ESP_ERR_NO_MEM;
    }
    if (disk_copy_read(0, buf, ci.size) != ESP_OK || esp_rom_crc32_le(0, buf, ci.size) != ci.crc) {
        printf("Last disk: its copy in the flash cannot be read\n");
        free(buf);
        return ESP_FAIL;
    }
    info->size = ci.size;
    info->crc32 = ci.crc;
    info->file_crc = ci.pending ? ci.base_crc : ci.crc;
    info->sd_copy = true;
    *raw = buf;
    return ESP_OK;
}

/* Does the flash copy belong to the remembered disk? (A pending copy is
 * that disk with sectors written to it.) */
static bool copy_matches(const settings_t *cfg)
{
    disk_copy_info_t ci;
    return disk_copy_get(&ci) && strcmp(ci.path, cfg->last_sd) == 0 &&
           (ci.crc == cfg->last_sd_crc || (ci.pending && ci.base_crc == cfg->last_sd_crc));
}

/*
 * A pending copy (written sectors saved in the flash, but the power went
 * before they were all on the card): write it to the card now. Only onto
 * the file it was made from (CRC base_crc, or already the new one).
 */
static void sync_pending_copy(void)
{
    disk_copy_info_t ci;
    uint32_t crc, size;

    disk_copy_lock();
    if (!disk_copy_get(&ci) || !ci.pending) {
        disk_copy_unlock();
        return;
    }
    sd_result_t r = sd_card_file_crc(ci.path, &crc, &size);
    if (r == SD_NO_CARD || r == SD_IO) {
        printf("Write: %s has saved changes in the flash; the SD card is not available\n", ci.path);
        disk_copy_unlock();
        return;                         /* played from the copy; synced at a later start */
    }
    uint8_t *buf = heap_caps_malloc(ci.size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf || disk_copy_read(0, buf, ci.size) != ESP_OK ||
        esp_rom_crc32_le(0, buf, ci.size) != ci.crc) {
        printf("Write: saved changes of %s cannot be read from the flash\n", ci.path);
        free(buf);
        disk_copy_unlock();
        return;
    }
    bool wrote = false;
    if (r == SD_OK && size == ci.size && crc == ci.base_crc) {
        wrote = true;
        const uint8_t *blocks[SD_MAX_REGIONS];
        sd_card_regions(buf, ci.size, DIRTY_REGION, blocks);
        r = sd_card_update(ci.path, blocks, ci.size, UINT32_MAX, DIRTY_REGION);
        if (r == SD_OK) {
            r = sd_card_file_crc(ci.path, &crc, &size);
        }
    }
    if (r == SD_OK && size == ci.size && crc == ci.crc) {
        disk_copy_mark_synced();
        settings_set_last_sd(ci.path, ci.crc);
        printf("Write: saved changes of %s written from the flash to the SD card\n", ci.path);
    } else if (!wrote && (r == SD_NOT_FOUND || r == SD_OK)) {
        /* The file was replaced or deleted (on a PC): keep both. */
        char saved[SD_REL_MAX + 1];
        const uint8_t *blocks[SD_MAX_REGIONS];
        sd_card_regions(buf, ci.size, DIRTY_REGION, blocks);
        r = sd_card_save_changes(ci.path, blocks, ci.size, DIRTY_REGION, ci.crc, saved, sizeof(saved));
        if (r == SD_OK) {
            disk_copy_mark_synced();
        }
        printf("Write: %s was replaced or deleted - its saved changes %s%s\n", ci.path,
               r == SD_OK ? "are in " : "could NOT be stored: ", r == SD_OK ? saved
               : sd_result_name(r));
    } else {
        printf("Write: saved changes of %s NOT written to the SD card (%s)\n", ci.path,
               sd_result_name(r));
    }
    free(buf);
    disk_copy_unlock();
}

/*
 * Start-up disk: the one active at power-off (settings last_sd), from the
 * SD card; without the card (or when it cannot be read) from its copy in
 * the flash. An HFE disk is built into buf at once (*hfe true); an .ST
 * comes back as *raw. Nothing remembered: no disk.
 */
static esp_err_t load_boot(uint8_t *buf, uint8_t **raw, disk_info_t *info, bool *hfe)
{
    settings_t cfg;

    *raw = NULL;
    *hfe = false;
    if (ext_flash_init() != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    erase_old_library();
    sync_pending_copy();
    settings_get(&cfg);
    if (!cfg.last_sd[0]) {
        printf("No disk remembered - insert one from the SD card through the web page.\n");
        return ESP_ERR_NOT_FOUND;
    }
    *info = (disk_info_t) { .source = DISK_SRC_SD };
    const char *name = strrchr(cfg.last_sd, '/');
    disk_title_from_filename(name ? name + 1 : cfg.last_sd, info->name);
    snprintf(info->sd_path, sizeof(info->sd_path), "%s", cfg.last_sd);

    esp_err_t err;
    if (is_hfe_name(cfg.last_sd)) {
        err = build_hfe_from(buf, info, false);
        if (err == ESP_ERR_NOT_FOUND && copy_matches(&cfg)) {
            printf("Last disk: %s from its copy in the flash (SD card not available)\n", cfg.last_sd);
            err = build_hfe_from(buf, info, true);
        }
        *hfe = err == ESP_OK;
        return err;
    }
    err = load_boot_sd(cfg.last_sd, raw, info);
    if (err == ESP_ERR_NOT_FOUND && copy_matches(&cfg)) {
        err = load_boot_copy(raw, info);
        if (err == ESP_OK) {
            printf("Last disk: %s from its copy in the flash (SD card not available)\n", cfg.last_sd);
        }
    }
    return err;
}

/* Runs under the drive lock: buffer and track length change together. The
 * new pointer before its stride (the old stride is 0 or the same). */
static void set_active_buffer(void *arg)
{
    disk_tracks = prepared_ptr;
    disk_track_stride = prepared_stride;
    disk_track_cells = prepared_cells;
    disk_tracks_kind = prepared_kind;
    active_ptr = prepared_ptr;
    active_hd = prepared_hd;
}

/* Runs under the drive lock: no disk, the blank track (stride 0 first). */
static void set_blank_buffer(void *arg)
{
    disk_track_stride = 0;
    disk_tracks = blank_track;
    disk_track_cells = MFM_TRACK_CELLS;
    disk_tracks_kind = DISK_TRACKS_MFM;
    active_ptr = blank_track;
    active_hd = false;
}

#define TAKE_OUT_TIMEOUT_MS 3000

/*
 * Take the current disk out (the drive has no disk) so the whole region is
 * free: before an HD disk is built, or another disk after an HD one. Waits
 * for a moment it may swap, as disk_activate_prepared. Written sectors are
 * saved before (disk_switch: disk_write_flush).
 */
static esp_err_t take_out_current(void)
{
    int64_t now = esp_timer_get_time();
    int64_t selected_from = now + DISK_SWAP_SELECTED_AFTER_MS * 1000LL;
    int64_t deadline = now + TAKE_OUT_TIMEOUT_MS * 1000LL;

    verify_stop();                      /* it reads the tracks */
    while (drive_swap_media(set_blank_buffer, NULL, false,
                            esp_timer_get_time() >= selected_from) == DRIVE_SWAP_REFUSED) {
        if (esp_timer_get_time() > deadline) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    xSemaphoreTake(raw_lock, portMAX_DELAY);
    uint8_t *old = active_raw;
    active_raw = NULL;
    active_geo = (disk_info_t) { .source = DISK_SRC_NONE };
    dirty_mask = 0;
    disk_media_gen++;
    if (snap_keeps(old)) {
        old = NULL;
    }
    xSemaphoreGive(raw_lock);
    free(old);
    disk_info_t none = { .source = DISK_SRC_NONE };
    strcpy(none.name, "(no disk)");
    set_current(&none);
    drive_set_hd(false);
    /* Let a flux-encoder refill that started on the old tracks finish. */
    vTaskDelay(pdMS_TO_TICKS(20));
    printf("Disk: current disk taken out\n");
    return ESP_OK;
}

esp_err_t disk_take_out(void)
{
    verify_stop();
    xSemaphoreTake(raw_lock, portMAX_DELAY);
    free(prepared_raw);
    prepared_raw = NULL;
    xSemaphoreGive(raw_lock);
    return take_out_current();
}

/* Where the next disk goes; takes the current one out when HD is involved. */
static esp_err_t make_room(bool hd)
{
    if (hd || active_hd) {
        esp_err_t err = take_out_current();
        if (err != ESP_OK) {
            return err;
        }
    }
    prepared_hd = hd;
    prepared_ptr = hd ? region : inactive_dd();
    prepared_stride = hd ? MFM_HD_BYTES : MFM_DD_BYTES;
    return ESP_OK;
}

esp_err_t disk_image_init(void)
{
    raw_lock = xSemaphoreCreateMutex();
    disk_copy_init();
    printf("PSRAM free: %u KiB before the track buffers\n",
           (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    region = heap_caps_malloc(DISK_REGION_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    blank_track = heap_caps_malloc(MFM_MAX_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!region || !blank_track) {
        printf("ERROR: no PSRAM for the track buffers\n");
        return ESP_ERR_NO_MEM;
    }
    mfm_build_blank_track(blank_track, MFM_HD_TRACK_CELLS);
    dd_buf[0] = region;
    dd_buf[1] = region + DISK_TRACKS_BYTES;
    active_ptr = blank_track;
    printf("PSRAM: track buffers %u KiB (2 DD or 1 HD), %u KiB free\n",
           (unsigned)(DISK_REGION_BYTES / 1024),
           (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    uint8_t *raw = NULL;
    disk_info_t info = { .source = DISK_SRC_NONE };
    st_info_t st = { 0 };
    bool hfe = false;
    prepared_ptr = dd_buf[0];
    prepared_stride = MFM_DD_BYTES;
    prepared_hd = false;
    if (load_boot(dd_buf[0], &raw, &info, &hfe) == ESP_OK && raw &&
        st_check_image(raw, info.size, &st) != ST_OK) {
        printf("ERROR: start-up image not supported: %s\n", st.detail);
        free(raw);
        raw = NULL;
    }
    if (hfe) {
        set_active_buffer(NULL);
        drive_swap_media(set_active_buffer, NULL, true, false);    /* not armed yet: always done */
        active_geo = info;
        disk_media_gen++;
        set_current(&info);
        return ESP_OK;                  /* flux mode: see floppy_app (after flux_stream_init) */
    }
    if (!raw) {
        info = (disk_info_t) { .source = DISK_SRC_NONE };
        strcpy(info.name, "(no disk)");
        printf("No disk inserted - insert one through the web page or the API.\n");
    }
    info.cylinders = raw ? st.cylinders : 0;
    info.heads = raw ? st.heads : 0;
    info.sectors = raw ? st.sectors : 0;
    bool hd = raw && MFM_IS_HD(info.sectors);
    if (hd) {
        prepared_ptr = region;
        prepared_stride = MFM_HD_BYTES;
        prepared_hd = true;
    }

    prepared_kind = DISK_TRACKS_MFM;
    printf("Generating MFM tracks...\n");
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = build_tracks(prepared_ptr, prepared_stride, raw, &info, &prepared_cells);
    if (err != ESP_OK) {
        free(raw);
        return err;
    }
    printf("MFM tracks: %d generated in %lld ms\n", DISK_MAX_CYLS * DISK_MAX_HEADS,
           (esp_timer_get_time() - t0) / 1000);

    set_active_buffer(NULL);
    drive_swap_media(set_active_buffer, NULL, raw != NULL, false);    /* not armed yet: always done */
    drive_set_hd(hd);
    active_geo = info;
    disk_media_gen++;
    set_current(&info);

    if (raw) {
        verify_start(raw, &info);
        if (info.keep_sectors) {
            active_raw = raw;           /* kept: the start-up disk may be written */
        } else {
            free(raw);                  /* read-only: the tracks are enough */
        }
    }
    return ESP_OK;
}

esp_err_t disk_prepare(const uint8_t *raw, const disk_info_t *info)
{
    /* Writable disks: keep a copy of the sectors, so the disk can be
     * written. */
    bool hd = raw && MFM_IS_HD(info->sectors);
    xSemaphoreTake(raw_lock, portMAX_DELAY);
    free(prepared_raw);
    prepared_raw = NULL;
    xSemaphoreGive(raw_lock);
    /* The verifier may be reading the buffer that is about to be reused. */
    verify_stop();
    /* After an HD disk this takes it out: its 1.44 MB of kept sectors are
     * freed before the copy below needs memory. */
    esp_err_t err = make_room(hd);
    if (err != ESP_OK) {
        return err;
    }
    if (raw && info->keep_sectors && !hd) {         /* HD here: a temporary (PSRAM) disk, never written */
        uint8_t *copy = heap_caps_malloc(info->size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (copy) {
            memcpy(copy, raw, info->size);
        } else {
            printf("Disk: no PSRAM to keep the sectors (largest block %u KiB) - this disk cannot "
                   "be written\n", (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
        }
        xSemaphoreTake(raw_lock, portMAX_DELAY);
        prepared_raw = copy;
        xSemaphoreGive(raw_lock);
    }
    prepared_kind = DISK_TRACKS_MFM;
    return build_tracks(prepared_ptr, prepared_stride, raw, info, &prepared_cells);
}

esp_err_t disk_prepare_hfe(disk_info_t *info)
{
    xSemaphoreTake(raw_lock, portMAX_DELAY);
    free(prepared_raw);                 /* HFE is never written: no sectors kept */
    prepared_raw = NULL;
    xSemaphoreGive(raw_lock);
    verify_stop();
    esp_err_t err = make_room(false);
    if (err != ESP_OK) {
        return err;
    }
    return build_hfe_from(prepared_ptr, info, false);
}

esp_err_t disk_prepare_hd_sd(disk_info_t *info)
{
    uint32_t track_bytes = (uint32_t)info->sectors * MFM_SECTOR_SIZE;
    mfm_layout_t layout = mfm_layout(info->sectors);

    if (!MFM_IS_HD(info->sectors) || info->heads != 2 || info->cylinders > DISK_MAX_CYLS ||
        (uint32_t)info->cylinders * info->heads * track_bytes != info->size) {
        return ESP_FAIL;
    }
    xSemaphoreTake(raw_lock, portMAX_DELAY);
    free(prepared_raw);
    prepared_raw = NULL;
    xSemaphoreGive(raw_lock);
    verify_stop();
    /* The current disk out first: its kept sectors are freed, which gives
     * the 1.44 MB below a better chance. */
    esp_err_t err = make_room(true);
    if (err != ESP_OK) {
        return err;
    }
    /* A writable disk keeps all its sectors (1.44 MB): read into that
     * buffer track by track. Without the memory: one track at a time, and
     * the disk is read-only. */
    uint8_t *all = info->keep_sectors ?
                   heap_caps_malloc(info->size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
    uint8_t *sec = all ? NULL : heap_caps_malloc(track_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!all && !sec) {
        return ESP_ERR_NO_MEM;
    }
    if (info->keep_sectors && !all) {
        printf("Disk: no PSRAM to keep the sectors (largest block %u KiB) - this disk cannot "
               "be written\n", (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
        info->keep_sectors = false;
    }
    int64_t t0 = esp_timer_get_time();
    sd_reader_t *rd = NULL;
    uint32_t n = 0, crc = 0;
    sd_result_t r = sd_card_reader_open(info->sd_path, ST_MAX_SIZE, &rd, &n);
    if (r != SD_OK || n != info->size) {
        err = r == SD_NO_CARD || r == SD_IO ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    for (int cyl = 0; cyl < DISK_MAX_CYLS && err == ESP_OK; cyl++) {
        for (int head = 0; head < DISK_MAX_HEADS && err == ESP_OK; head++) {
            uint8_t *dst = track_ptr(prepared_ptr, prepared_stride, cyl, head);
            if (cyl >= info->cylinders) {
                mfm_build_blank_track(dst, layout.cells);
                continue;
            }
            if (all) {
                sec = all + ((uint32_t)cyl * info->heads + head) * track_bytes;
            }
            for (uint32_t have = 0, got = 0; have < track_bytes && err == ESP_OK; have += got) {
                if (sd_card_reader_read(rd, sec + have, track_bytes - have, &got) != SD_OK ||
                    got == 0) {
                    err = ESP_ERR_NOT_FOUND;        /* card taken out */
                }
            }
            if (err == ESP_OK) {
                crc = esp_rom_crc32_le(crc, sec, track_bytes);
                mfm_build_track(dst, &layout, sec, cyl, head);
            }
        }
    }
    sd_card_reader_close(rd);
    if (!all) {
        free(sec);
    }
    if (err != ESP_OK) {
        free(all);
        printf("ERROR: HD %s: %s - the drive has no disk now\n", info->sd_path, esp_err_to_name(err));
        return err;
    }
    info->crc32 = info->file_crc = crc;
    xSemaphoreTake(raw_lock, portMAX_DELAY);
    prepared_raw = all;                 /* NULL: read-only */
    xSemaphoreGive(raw_lock);
    prepared_kind = DISK_TRACKS_MFM;
    prepared_cells = layout.cells;
    printf("HD tracks: %d/%d/%d read from the SD card and encoded in %lld ms%s\n", info->cylinders,
           info->heads, info->sectors, (esp_timer_get_time() - t0) / 1000,
           all ? "" : " (sectors not kept: read-only)");
    return ESP_OK;
}

void disk_verify_active(const uint8_t *raw, const disk_info_t *info)
{
    if (info->hfe) {
        return;                         /* MFM tracks only */
    }
    /* Not for HD from the card (raw NULL): a copy of 1.44 MB for the
     * check would leave too little PSRAM for the next disk change. */
    if (raw) {
        verify_start(raw, info);
    }
}

esp_err_t disk_activate_prepared(const disk_info_t *info, uint32_t timeout_ms)
{
    bool hd = prepared_hd;
    int64_t now = esp_timer_get_time();
    int64_t selected_from = now + DISK_SWAP_SELECTED_AFTER_MS * 1000LL;
    int64_t deadline = now + timeout_ms * 1000LL;
    drive_swap_t how;

    while ((how = drive_swap_media(set_active_buffer, NULL, true,
                                   esp_timer_get_time() >= selected_from)) == DRIVE_SWAP_REFUSED) {
        if (esp_timer_get_time() > deadline) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    /* The kept sectors follow the tracks (the caller saved any changes). */
    xSemaphoreTake(raw_lock, portMAX_DELAY);
    uint8_t *old = active_raw;
    active_raw = prepared_raw;
    prepared_raw = NULL;
    active_geo = *info;
    dirty_mask = 0;
    disk_media_gen++;
    if (snap_keeps(old)) {
        old = NULL;
    }
    xSemaphoreGive(raw_lock);
    free(old);
    drive_set_hd(hd);
    set_current(info);
    /* ST <-> HFE: the flux stream follows (restarts in the other mode).
     * Same mode: restarted as well, so the new track starts on INDEX. */
    flux_mode_t fm = info->hfe ? FLUX_MODE_HFE : FLUX_MODE_ST;
    if (fm != flux_stream_mode()) {
        flux_stream_set_mode(fm);
    } else {
        flux_stream_resync();
    }
    /* Let a flux-encoder refill that started on the old buffer finish
     * before anybody may overwrite that buffer. */
    vTaskDelay(pdMS_TO_TICKS(20));
    printf("Active disk: %s (%s%s)%s\n", info->name,
           info->source == DISK_SRC_PSRAM ? "PSRAM" : info->sd_copy ? "flash copy" : "SD card",
           info->hfe ? ", HFE" : hd ? ", HD" : "",
           how == DRIVE_SWAP_SELECTED ? " - changed while the drive was selected" : "");
    return ESP_OK;
}

/* ---- Writing ---------------------------------------------------------------- */

bool disk_writable_data(void)
{
    return active_raw != NULL && active_geo.keep_sectors;
}

esp_err_t disk_write_sector(uint32_t gen, int cyl, int head, int sector, const uint8_t *data)
{
    static uint8_t *work;               /* PSRAM: the internal RAM is needed for DMA */
    esp_err_t err = ESP_OK;

    if (!work) {
        work = heap_caps_malloc(MFM_MAX_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!work) {
            return ESP_ERR_NO_MEM;
        }
    }
    verify_stop();                      /* it compares against the old sectors */
    xSemaphoreTake(raw_lock, portMAX_DELAY);
    const disk_info_t *g = &active_geo;
    if (gen != disk_media_gen || !active_raw) {
        err = ESP_ERR_INVALID_STATE;    /* the disk changed meanwhile */
    } else if (cyl < 0 || cyl >= g->cylinders || head < 0 || head >= g->heads ||
               sector < 1 || sector > g->sectors) {
        err = ESP_ERR_INVALID_ARG;
    } else {
        size_t off = ((size_t)(cyl * g->heads + head) * g->sectors + (sector - 1)) * MFM_SECTOR_SIZE;
        /* A save in progress still needs these blocks as they were. */
        for (uint32_t b = off / DIRTY_REGION; b <= (off + MFM_SECTOR_SIZE - 1) / DIRTY_REGION &&
             err == ESP_OK; b++) {
            if (live_snap && raw_of_snap == active_raw && !(snap_copied & (1u << b))) {
                uint32_t len = g->size - b * DIRTY_REGION < DIRTY_REGION ? g->size - b * DIRTY_REGION
                                                                         : DIRTY_REGION;
                uint8_t *copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (copy) {
                    memcpy(copy, active_raw + b * DIRTY_REGION, len);
                    live_snap->blk[b] = copy;
                    snap_copied |= 1u << b;
                } else {
                    err = ESP_ERR_NO_MEM;
                }
            }
        }
    }
    if (err == ESP_OK && active_raw && gen == disk_media_gen) {
        size_t off = ((size_t)(cyl * g->heads + head) * g->sectors + (sector - 1)) * MFM_SECTOR_SIZE;
        memcpy(active_raw + off, data, MFM_SECTOR_SIZE);
        dirty_mask |= 1u << (off / DIRTY_REGION);
        if ((off + MFM_SECTOR_SIZE - 1) / DIRTY_REGION != off / DIRTY_REGION) {
            dirty_mask |= 1u << ((off + MFM_SECTOR_SIZE - 1) / DIRTY_REGION);
        }
        /* The same encoder as for reading: the track now carries the new
         * sector. Only that sector's bytes differ from what is playing. */
        mfm_layout_t layout = mfm_layout(g->sectors);
        if (layout.cells / 8 > (uint32_t)disk_track_stride) {
            err = ESP_ERR_INVALID_STATE;    /* the playing buffer does not fit this layout */
        } else {
            mfm_build_track(work, &layout, sector_data(active_raw, g, cyl, head), cyl, head);
            memcpy(track_ptr(active_ptr, disk_track_stride, cyl, head), work, layout.cells / 8);
        }
    }
    xSemaphoreGive(raw_lock);
    return err;
}

bool disk_dirty(void)
{
    return dirty_mask != 0;
}

esp_err_t disk_snapshot(disk_snapshot_t *snap)
{
    memset(snap, 0, sizeof(*snap));
    xSemaphoreTake(raw_lock, portMAX_DELAY);
    if (!dirty_mask || !active_raw || live_snap) {
        xSemaphoreGive(raw_lock);
        return live_snap ? ESP_ERR_INVALID_STATE : ESP_ERR_NOT_FOUND;
    }
    /* The snapshot starts as a view of the kept sectors; from here on a
     * written sector copies its block first (copy on write), so the view
     * stays as it is now. */
    uint32_t size = active_geo.size;
    for (uint32_t b = 0; b < DISK_SNAP_BLOCKS && b * DIRTY_REGION < size; b++) {
        snap->blk[b] = active_raw + b * DIRTY_REGION;
    }
    snap->size = size;
    snap->mask = dirty_mask;
    snap->gen = disk_media_gen;
    dirty_mask = 0;
    live_snap = snap;
    raw_of_snap = active_raw;
    snap_owns_raw = false;
    snap_copied = 0;
    xSemaphoreGive(raw_lock);

    /* Copies of the changed blocks and the CRC, one block per lock hold
     * (about 0.5 ms): writing never waits long (a write is received while
     * the next one may follow 1.6 ms later). */
    uint32_t crc = 0;
    esp_err_t err = ESP_OK;
    for (uint32_t b = 0; b < DISK_SNAP_BLOCKS && b * DIRTY_REGION < size; b++) {
        uint32_t len = size - b * DIRTY_REGION < DIRTY_REGION ? size - b * DIRTY_REGION : DIRTY_REGION;
        uint8_t *copy = NULL;
        if ((snap->mask & (1u << b)) && !(snap_copied & (1u << b))) {
            copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!copy) {
                err = ESP_ERR_NO_MEM;
                break;
            }
        }
        xSemaphoreTake(raw_lock, portMAX_DELAY);
        if (copy && !(snap_copied & (1u << b))) {
            memcpy(copy, snap->blk[b], len);
            snap->blk[b] = copy;
            snap_copied |= 1u << b;
            copy = NULL;
        }
        crc = esp_rom_crc32_le(crc, snap->blk[b], len);
        xSemaphoreGive(raw_lock);
        free(copy);                     /* a write copied it meanwhile */
    }
    if (err != ESP_OK) {
        disk_snapshot_failed(snap);
        disk_snapshot_release(snap);
        return err;
    }
    snap->crc = crc;
    return ESP_OK;
}

void disk_snapshot_release(disk_snapshot_t *snap)
{
    uint8_t *raw = NULL;

    xSemaphoreTake(raw_lock, portMAX_DELAY);
    if (snap != live_snap) {
        xSemaphoreGive(raw_lock);
        return;
    }
    for (uint32_t b = 0; b < DISK_SNAP_BLOCKS; b++) {
        if (snap_copied & (1u << b)) {
            free((void *)snap->blk[b]);
        }
    }
    if (snap_owns_raw) {
        raw = raw_of_snap;              /* the disk changed during the save */
    }
    live_snap = NULL;
    raw_of_snap = NULL;
    snap_owns_raw = false;
    snap_copied = 0;
    memset(snap, 0, sizeof(*snap));
    xSemaphoreGive(raw_lock);
    free(raw);
}

void disk_snapshot_failed(const disk_snapshot_t *snap)
{
    xSemaphoreTake(raw_lock, portMAX_DELAY);
    if (snap->gen == disk_media_gen) {
        dirty_mask |= snap->mask;       /* still to be saved */
    }
    xSemaphoreGive(raw_lock);
}
