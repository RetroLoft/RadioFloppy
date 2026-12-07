/*
 * Writing to the emulated floppy (Atari, .ST images).
 *
 * Receive: WDATA is sampled by an RMT RX channel with DMA (0.1 us); one
 * WGATE period (a sector) ends when WDATA stays quiet for 16 us. No GPIO
 * interrupt per pulse.
 * Decode: MFM (sync, data mark, 512 bytes, CRC-16); only a complete,
 * correct data field is used. Which sector: from the rotation position
 * when WGATE was asserted (time since the INDEX pulse), i.e. the ID field
 * that has just passed, on the cylinder and side of that moment.
 * Apply: the sector goes into the kept image in PSRAM, its track is
 * encoded again (reads return the new data at once), its 64 KiB region is
 * marked changed.
 * Save: when the MOTOR line has been off for SAVE_DELAY_MS (one save per
 * disk operation) or the drive has not been selected for SAVE_IDLE_MS;
 * at the latest a minute after the last write.
 *
 * Save: into the copy of the disk in the flash (journal), then into the
 * file on the SD card (see disk_write.c). Writable: an .ST file on the
 * card without the FAT read-only attribute (machine ATARI, receiver
 * running).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define WRITE_NOTE_MAX     240
#define SAVE_DELAY_MS   2000    /* motor off this long: written sectors are saved */

typedef enum {
    WRITE_READ_ONLY,            /* write-protected (see reason) */
    WRITE_WRITABLE,             /* writes accepted, all saved */
    WRITE_PENDING,              /* written sectors not saved yet */
    WRITE_SAVING,
    WRITE_ERROR,                /* saving failed: protected, changes kept in PSRAM */
} write_state_t;

typedef struct {
    write_state_t state;
    bool writable;              /* WPROT released now */
    const char *reason;         /* why protected ("" when writable) */
    char error[96];             /* last save error */
    char note[WRITE_NOTE_MAX];     /* e.g. where changes went whose file was replaced */
    char last_reject[160];      /* why the last write was rejected */
    uint32_t rx_arm_max_us;     /* longest end of a write -> receiver ready again */
    uint32_t sectors_written;   /* since start-up */
    uint32_t writes_rejected;   /* CRC / sync / position errors */
    uint32_t saves;
    int64_t last_save_us;       /* esp_timer time of the last save, 0 = none */
} write_status_t;

/* Early in the start, before WiFi: take the receiver's DMA buffer (32 KiB
 * of internal RAM in one piece) while it is still available. */
void disk_write_reserve(void);

/* Start the receiver and the save task (after flux_stream_init). */
esp_err_t disk_write_init(void);

/* Re-evaluate write protection now (disk changed, setting changed). */
void disk_write_refresh(void);

/* Before the disk may change: protect, then save everything (blocking).
 * ESP_OK: nothing unsaved remains. */
esp_err_t disk_write_flush(void);

/* Unsaved or failed changes? */
bool disk_write_unsaved(void);

void disk_write_status(write_status_t *st);

const char *disk_write_state_name(write_state_t s);
