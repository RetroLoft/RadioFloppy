/*
 * IBM/ISO MFM track generation for Atari disks (512-byte sectors, 300 rpm):
 * DD with 9, 10 or 11 per track at 250 kbit/s, HD with 18 at 500 kbit/s.
 * Layout follows FlashFloppy
 * src/image/img.c for .ST images: no IAM, GAP4a 80, GAP2 22, GAP3 per
 * sector count (9: 84, 10: 30, 11: 3 with interleave 2), pre-index gap up
 * to the track length.
 *
 * A DD track normally has 100000 bitcells (200 ms at 2 us). 11 sectors do
 * not fit: that track is longer and is played with slightly shorter
 * bitcells so one revolution still takes 200 ms (as FlashFloppy does). An
 * HD track has 200000 bitcells (1 us), GAP3 84 as a PC 1.44 MB disk.
 *
 * Plain C, no ESP-IDF dependencies (also built in the host tests).
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>

#define MFM_SECTOR_SIZE     512
#define MFM_MIN_SECTORS     9
#define MFM_DD_MAX_SECTORS  11
#define MFM_HD_SECTORS      18
#define MFM_MAX_SECTORS     MFM_HD_SECTORS
#define MFM_TRACK_CELLS     100000      /* standard DD track: 200 ms / 2 us */
#define MFM_HD_TRACK_CELLS  200000      /* HD track: 200 ms / 1 us */
#define MFM_DD_MAX_CELLS    104000      /* room for the longest DD layout */
#define MFM_DD_BYTES        (MFM_DD_MAX_CELLS / 8)      /* DD track buffer stride */
#define MFM_HD_BYTES        (MFM_HD_TRACK_CELLS / 8)    /* HD track buffer stride */
#define MFM_MAX_BYTES       MFM_HD_BYTES                /* the longest track */

/* An HD layout (500 kbit/s): more sectors than a DD track can hold. */
#define MFM_IS_HD(sectors)  ((sectors) > MFM_DD_MAX_SECTORS)

/*
 * TOS formats 720 kB disks with a sector skew (FlashFloppy: cskew 4,
 * hskew 2). Off by default: with skew, side 0 and side 1 have different
 * sector orders at the same rotational position, and the short delay of a
 * side change in our stream could then pair an ID of one side with the
 * data of the other. Without skew both sides line up, which is safe.
 */
#ifndef MFM_USE_TOS_SKEW
#define MFM_USE_TOS_SKEW    0
#endif

typedef struct {
    int sectors;            /* per track, 9..11 or 18 */
    int gap3;
    int interleave;
    uint32_t cells;         /* bitcells per track (multiple of 32) */
} mfm_layout_t;

/* Track layout for a number of 512-byte sectors (9..11, or 18 for HD). */
mfm_layout_t mfm_layout(int sectors);

/*
 * Build one track as raw MFM bitcells (MSB first, 1 = flux transition),
 * layout->cells / 8 bytes. sectors: layout->sectors * 512 bytes, sector 1
 * first.
 */
void mfm_build_track(uint8_t *raw, const mfm_layout_t *layout, const uint8_t *sectors,
                     uint8_t cyl, uint8_t head);

/*
 * Unformatted track of the given length (only 0x4E gap bytes, no sectors):
 * side 1 of a single-sided image, cylinders beyond the image.
 */
void mfm_build_blank_track(uint8_t *raw, uint32_t cells);

/*
 * Decode a raw track and check it: every sector must be found once with a
 * valid ID (cyl/head/R/N) and data CRC, and its data must equal sectors.
 * Returns the number of good sectors (layout->sectors when the track is
 * OK), or a negative value on a structural error.
 */
int mfm_verify_track(const uint8_t *raw, const mfm_layout_t *layout, const uint8_t *sectors,
                     uint8_t cyl, uint8_t head);

uint16_t mfm_crc16(const uint8_t *buf, int len, uint16_t crc);

/*
 * Rotational position -> sector. For cell position pos on a track built by
 * mfm_build_track, the sector whose ID field ended last before pos: its
 * number in *sector (1-based), the return value the cells since the end of
 * that ID field; -1 before the first ID field.
 */
int mfm_sector_at(const mfm_layout_t *layout, uint8_t cyl, uint8_t head, uint32_t pos,
                  int *sector);

/* Cells from the start of the track to the end of the ID field of slot i. */
uint32_t mfm_id_end_cell(const mfm_layout_t *layout, int slot);

/* ---- Write decoder -------------------------------------------------------- */

typedef enum {
    MFM_WR_OK,              /* one data field, CRC correct */
    MFM_WR_NO_SYNC,         /* no A1 A1 A1 + mark found */
    MFM_WR_ID_FIELD,        /* an ID field was written: track format, not supported */
    MFM_WR_SHORT,           /* data field incomplete */
    MFM_WR_BAD_CRC,
} mfm_wr_result_t;

/*
 * Decode what the computer wrote during one WGATE period. intervals: the
 * times between successive flux transitions (write pulses) in ticks of
 * tick_ns; cell_ns the nominal bitcell (2000 DD, 1000 HD). On MFM_WR_OK
 * *mark is 0xFB (data) or 0xF8 (deleted data) and data[512] holds the
 * sector.
 */
mfm_wr_result_t mfm_decode_write(const uint16_t *intervals, int n, int tick_ns, int cell_ns,
                                 uint8_t *mark, uint8_t data[MFM_SECTOR_SIZE]);

/* ---- Track write decoder (formatting) ------------------------------------ */

typedef struct {
    uint8_t c, h, r, n;     /* the ID field */
    bool id_ok;             /* ID CRC correct */
    bool data_ok;           /* a data field followed, CRC correct, 512 bytes (N = 2) */
} mfm_fmt_sector_t;

/*
 * Decode a whole track the computer wrote (WD1772 Write Track: one WGATE
 * period from INDEX to INDEX with gaps, ID fields and data fields).
 * cells: work buffer of cells_max bits (cells_max / 8 bytes), at least
 * the track length plus some slack. For each ID field found (at most
 * max_secs) one entry in secs; the data of a data_ok sector is at
 * data + index * 512. Returns the number of ID fields found.
 */
int mfm_decode_track_write(const uint16_t *intervals, int n, int tick_ns, int cell_ns,
                           uint8_t *cells, uint32_t cells_max,
                           mfm_fmt_sector_t *secs, uint8_t *data, int max_secs);
