/*
 * IBM/ISO MFM track generation for Atari ST disks (DD and HD).
 * See mfm_track.h. Reference: FlashFloppy src/image/img.c (mfm_prep_track,
 * mfm_read_track) and src/image/mfm.c.
 */
#include <stdbool.h>
#include <string.h>

#include "mfm_track.h"

#define GAP_4A      80      /* post-index */
#define GAP_SYNC    12      /* 0x00 bytes before each sync */
#define GAP_2       22      /* post-IDAM */
/* Bytes per sector without GAP3: ID field + GAP2 + data field + CRC. */
#define SECTOR_OVERHEAD (GAP_SYNC + 8 + 2 + GAP_2 + GAP_SYNC + 4 + MFM_SECTOR_SIZE + 2)
#define SYNC_A1     0x4489  /* 0xA1 with missing clock bit */
#define MFM_DAM_CRC 0xe295  /* CRC of A1 A1 A1 FB */

uint16_t mfm_crc16(const uint8_t *buf, int len, uint16_t crc)
{
    /* CRC-16-CCITT, polynomial 0x1021, MSB first. */
    while (len--) {
        crc ^= (uint16_t)*buf++ << 8;
        for (int i = 0; i < 8; i++) {
            crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
        }
    }
    return crc;
}

/* ---- Encoder ------------------------------------------------------------ */

mfm_layout_t mfm_layout(int sectors)
{
    /* FlashFloppy img_type[]: GAP3 and interleave per sector count. HD:
     * 18 sectors with GAP3 84, as a PC 1.44 MB disk. */
    bool hd = MFM_IS_HD(sectors);
    mfm_layout_t l = {
        .sectors = sectors,
        .gap3 = sectors <= 9 || hd ? 84 : sectors == 10 ? 30 : 3,
        .interleave = sectors == 11 ? 2 : 1,
    };
    uint32_t bytes = GAP_4A + sectors * (SECTOR_OVERHEAD + l.gap3);
    uint32_t cells = bytes * 16;
    uint32_t standard = hd ? MFM_HD_TRACK_CELLS : MFM_TRACK_CELLS;
    if (cells < standard) {
        cells = standard;               /* pre-index gap fills the rest */
    }
    l.cells = (cells + 31) & ~31u;      /* as FlashFloppy: multiple of 32 */
    return l;
}

typedef struct {
    uint8_t *raw;
    int pos;            /* raw bytes written (2 per data byte) */
    unsigned prev;      /* last data bit written */
} writer_t;

static void emit_raw(writer_t *w, uint16_t word)
{
    /* The first cell is a clock cell: no transition after a data 1. */
    if (w->prev) {
        word &= 0x7fff;
    }
    w->raw[w->pos++] = word >> 8;
    w->raw[w->pos++] = word & 0xff;
    w->prev = word & 1;
}

/*
 * MFM word of each byte value, with the first clock bit computed as if the
 * previous data bit were 0; emit_raw() clears it after a data 1. Same
 * approach as FlashFloppy's mfmtab[].
 */
static uint16_t mfm_table[256];

static void init_table(void)
{
    for (int b = 0; b < 256; b++) {
        uint16_t word = 0;
        unsigned prev = 0;
        for (int i = 7; i >= 0; i--) {
            unsigned bit = (b >> i) & 1;
            unsigned clk = !prev && !bit;       /* clock only between two 0 bits */
            word = (word << 2) | (clk << 1) | bit;
            prev = bit;
        }
        mfm_table[b] = word;
    }
}

static void emit_byte(writer_t *w, uint8_t b)
{
    emit_raw(w, mfm_table[b]);
}

static void emit_repeat(writer_t *w, uint8_t b, int n)
{
    while (n--) {
        emit_byte(w, b);
    }
}

/* Physical order of the sector numbers on a track (FlashFloppy
 * raw_seek_track: interleave, optional skew). */
static void sector_order(uint8_t *order, const mfm_layout_t *l, uint8_t cyl, uint8_t head)
{
    int n = l->sectors;
    unsigned pos = 0;

#if MFM_USE_TOS_SKEW
    pos = (cyl * 4 + head * 2) % n;
#else
    (void)cyl;
    (void)head;
#endif
    for (int i = 0; i < n; i++) {
        order[i] = 0;
    }
    for (int i = 0; i < n; i++) {
        while (order[pos]) {
            pos = (pos + 1) % n;
        }
        order[pos] = i + 1;
        pos = (pos + l->interleave) % n;
    }
}

void mfm_build_track(uint8_t *raw, const mfm_layout_t *l, const uint8_t *sectors,
                     uint8_t cyl, uint8_t head)
{
    if (mfm_table[0] == 0) {
        init_table();       /* 0x00 encodes to 0xAAAA, never 0 once built */
    }
    /* The track is a ring: it ends with 0x4E (last data bit 0). */
    writer_t w = { .raw = raw, .pos = 0, .prev = 0 };
    uint8_t order[MFM_MAX_SECTORS];

    sector_order(order, l, cyl, head);

    emit_repeat(&w, 0x4e, GAP_4A);      /* no IAM on ST disks (FlashFloppy) */

    for (int s = 0; s < l->sectors; s++) {
        uint8_t r = order[s];
        const uint8_t *data = sectors + (r - 1) * MFM_SECTOR_SIZE;

        /* ID field */
        uint8_t idam[8] = { 0xa1, 0xa1, 0xa1, 0xfe, cyl, head, r, 2 };
        uint16_t crc = mfm_crc16(idam, sizeof(idam), 0xffff);
        emit_repeat(&w, 0x00, GAP_SYNC);
        for (int i = 0; i < 3; i++) {
            emit_raw(&w, SYNC_A1);
        }
        for (int i = 3; i < 8; i++) {
            emit_byte(&w, idam[i]);
        }
        emit_byte(&w, crc >> 8);
        emit_byte(&w, crc & 0xff);
        emit_repeat(&w, 0x4e, GAP_2);

        /* Data field */
        emit_repeat(&w, 0x00, GAP_SYNC);
        for (int i = 0; i < 3; i++) {
            emit_raw(&w, SYNC_A1);
        }
        emit_byte(&w, 0xfb);
        for (int i = 0; i < MFM_SECTOR_SIZE; i++) {
            emit_byte(&w, data[i]);
        }
        crc = mfm_crc16(data, MFM_SECTOR_SIZE, MFM_DAM_CRC);
        emit_byte(&w, crc >> 8);
        emit_byte(&w, crc & 0xff);
        emit_repeat(&w, 0x4e, l->gap3);
    }

    /* Pre-index gap up to the track length (FlashFloppy: gap_4). */
    while (w.pos < (int)(l->cells / 8)) {
        emit_byte(&w, 0x4e);
    }
}

void mfm_build_blank_track(uint8_t *raw, uint32_t cells)
{
    if (mfm_table[0] == 0) {
        init_table();
    }
    writer_t w = { .raw = raw, .pos = 0, .prev = 0 };

    while (w.pos < (int)(cells / 8)) {
        emit_byte(&w, 0x4e);
    }
}

/* ---- Verifier (independent decoder) ------------------------------------ */

static int track_cells;     /* length of the track being verified */

static inline unsigned cell(const uint8_t *raw, int i)
{
    if (i >= track_cells) {
        i -= track_cells;
    }
    return (raw[i >> 3] >> (7 - (i & 7))) & 1;
}

/* Read the data byte whose 16 cells start at cell index i. */
static uint8_t read_byte(const uint8_t *raw, int i)
{
    uint8_t b = 0;
    for (int k = 0; k < 8; k++) {
        b = (b << 1) | cell(raw, i + 2 * k + 1);
    }
    return b;
}

static bool is_sync(const uint8_t *raw, int i)
{
    uint16_t w = 0;
    for (int k = 0; k < 16; k++) {
        w = (w << 1) | cell(raw, i + k);
    }
    return w == SYNC_A1;
}

int mfm_verify_track(const uint8_t *raw, const mfm_layout_t *l, const uint8_t *sectors,
                     uint8_t cyl, uint8_t head)
{
    int good = 0;
    int seen[MFM_MAX_SECTORS + 1] = { 0 };

    track_cells = l->cells;
    uint8_t buf[4 + MFM_SECTOR_SIZE + 2];

    /* Also reject adjacent transitions (invalid MFM). */
    for (int i = 0; i < track_cells; i++) {
        if (cell(raw, i) && cell(raw, i + 1)) {
            return -1;
        }
    }

    /* Rolling 16-cell window; only on a first sync the next two are checked. */
    uint16_t window = 0;
    for (int i = 0; i < track_cells + 16; i++) {
        window = (window << 1) | cell(raw, i);
        if (window != SYNC_A1) {
            continue;
        }
        int start = i - 15;
        if (!(is_sync(raw, start + 16) && is_sync(raw, start + 32))) {
            continue;
        }
        i = start;
        int p = i + 48;
        uint8_t mark = read_byte(raw, p);
        if (mark != 0xfe) {
            i = p;
            window = 0;
            continue;
        }
        uint8_t id[10] = { 0xa1, 0xa1, 0xa1, 0xfe };
        for (int k = 4; k < 10; k++) {
            id[k] = read_byte(raw, p + 16 * (k - 3));
        }
        if (mfm_crc16(id, 10, 0xffff) != 0 || id[4] != cyl || id[5] != head ||
            id[6] < 1 || id[6] > l->sectors || id[7] != 2) {
            return -2;
        }
        uint8_t r = id[6];

        /* Find the data mark within the next ~60 bytes. */
        int q = p + 16 * 7;
        int end = q + 16 * 60;
        for (; q < end; q++) {
            if (is_sync(raw, q) && is_sync(raw, q + 16) && is_sync(raw, q + 32)) {
                break;
            }
        }
        if (q >= end || read_byte(raw, q + 48) != 0xfb) {
            return -3;
        }
        buf[0] = buf[1] = buf[2] = 0xa1;
        buf[3] = 0xfb;
        for (int k = 0; k < MFM_SECTOR_SIZE + 2; k++) {
            buf[4 + k] = read_byte(raw, q + 64 + 16 * k);
        }
        if (mfm_crc16(buf, sizeof(buf), 0xffff) != 0 ||
            memcmp(buf + 4, sectors + (r - 1) * MFM_SECTOR_SIZE, MFM_SECTOR_SIZE) != 0) {
            return -4;
        }
        if (!seen[r]++) {
            good++;
        }
        i = q + 64 + 16 * (MFM_SECTOR_SIZE + 2);
        window = 0;
    }
    return good;
}

/* ---- Rotational position -------------------------------------------------- */

uint32_t mfm_id_end_cell(const mfm_layout_t *l, int slot)
{
    /* Slot start + sync gap + A1 A1 A1 FE C H R N + CRC. */
    return (uint32_t)(GAP_4A + slot * (SECTOR_OVERHEAD + l->gap3) + GAP_SYNC + 8 + 2) * 16;
}

int mfm_sector_at(const mfm_layout_t *l, uint8_t cyl, uint8_t head, uint32_t pos, int *sector)
{
    uint8_t order[MFM_MAX_SECTORS];

    sector_order(order, l, cyl, head);
    for (int i = l->sectors - 1; i >= 0; i--) {
        uint32_t end = mfm_id_end_cell(l, i);
        if (pos >= end) {
            *sector = order[i];
            return (int)(pos - end);
        }
    }
    return -1;
}

/* ---- Write decoder --------------------------------------------------------- */

#define WR_MAX_CELLS    16384   /* one WGATE period: a sector is about 9000 */

/*
 * Intervals -> cells: each interval is a whole number of bitcells (2..4 in
 * valid MFM); a slow phase correction follows the writer's clock.
 */
mfm_wr_result_t mfm_decode_write(const uint16_t *intervals, int n, int tick_ns, int cell_ns,
                                 uint8_t *mark, uint8_t data[MFM_SECTOR_SIZE])
{
    static uint8_t cells[WR_MAX_CELLS];
    int nc = 0;
    /* Cell period in 1/256 ticks (cell_ns nominal). */
    int32_t period = (cell_ns * 256) / tick_ns;

    for (int i = 0; i < n && nc < WR_MAX_CELLS; i++) {
        int32_t t = (int32_t)intervals[i] * 256;
        int k = (t + period / 2) / period;
        if (k < 1) {
            continue;                   /* glitch: shorter than half a cell */
        }
        if (k > 8) {
            k = 8;                      /* long gap (should not happen in a write) */
        }
        if (k >= 2 && k <= 4) {
            period += (t / k - period) / 16;    /* follow the writer's clock */
        }
        for (int z = 1; z < k && nc < WR_MAX_CELLS; z++) {
            cells[nc++] = 0;
        }
        if (nc < WR_MAX_CELLS) {
            cells[nc++] = 1;
        }
    }

    /* Find three A1 syncs (0x4489) followed by a mark. */
    uint16_t w = 0;
    for (int i = 0; i < nc; i++) {
        w = (w << 1) | cells[i];
        if (w != SYNC_A1) {
            continue;
        }
        int start = i - 15;
        bool three = start + 48 <= nc;
        for (int s = 1; three && s < 3; s++) {
            uint16_t v = 0;
            for (int k = 0; k < 16; k++) {
                v = (v << 1) | cells[start + 16 * s + k];
            }
            three = v == SYNC_A1;
        }
        if (!three) {
            continue;
        }
        int p = start + 48;
        uint8_t buf[4 + MFM_SECTOR_SIZE + 2] = { 0xa1, 0xa1, 0xa1 };
        int need = 1 + MFM_SECTOR_SIZE + 2;
        int have = (nc - p) / 16;
        if (have < 1) {
            return MFM_WR_SHORT;
        }
        for (int b = 0; b < need && b < have; b++) {
            uint8_t v = 0;
            for (int k = 0; k < 8; k++) {
                v = (v << 1) | cells[p + 16 * b + 2 * k + 1];
            }
            buf[3 + b] = v;
        }
        if (buf[3] == 0xfe) {
            return MFM_WR_ID_FIELD;
        }
        if (buf[3] != 0xfb && buf[3] != 0xf8) {
            i = p;                      /* not a data mark: keep looking */
            w = 0;
            continue;
        }
        if (have < need) {
            return MFM_WR_SHORT;
        }
        if (mfm_crc16(buf, sizeof(buf), 0xffff) != 0) {
            return MFM_WR_BAD_CRC;
        }
        *mark = buf[3];
        memcpy(data, buf + 4, MFM_SECTOR_SIZE);
        return MFM_WR_OK;
    }
    return MFM_WR_NO_SYNC;
}

/* ---- Track write decoder (formatting) --------------------------------------- */

static inline unsigned bit_at(const uint8_t *c, uint32_t i)
{
    return (c[i >> 3] >> (7 - (i & 7))) & 1;
}

static uint16_t word_at(const uint8_t *c, uint32_t i)
{
    uint16_t w = 0;
    for (int k = 0; k < 16; k++) {
        w = (w << 1) | bit_at(c, i + k);
    }
    return w;
}

static uint8_t byte_at(const uint8_t *c, uint32_t i)
{
    uint8_t b = 0;
    for (int k = 0; k < 8; k++) {
        b = (b << 1) | bit_at(c, i + 2 * k + 1);
    }
    return b;
}

int mfm_decode_track_write(const uint16_t *intervals, int n, int tick_ns, int cell_ns,
                           uint8_t *cells, uint32_t cells_max,
                           mfm_fmt_sector_t *secs, uint8_t *data, int max_secs)
{
    /* Intervals -> cells, as mfm_decode_write (same clock following). */
    memset(cells, 0, cells_max / 8);
    uint32_t nc = 0;
    int32_t period = (cell_ns * 256) / tick_ns;
    for (int i = 0; i < n; i++) {
        int32_t t = (int32_t)intervals[i] * 256;
        int k = (t + period / 2) / period;
        if (k < 1) {
            continue;
        }
        if (k > 8) {
            k = 8;
        }
        if (k >= 2 && k <= 4) {
            period += (t / k - period) / 16;
        }
        nc += k;
        if (nc > cells_max) {
            nc = cells_max;
            break;
        }
        cells[(nc - 1) >> 3] |= 0x80 >> ((nc - 1) & 7);
    }

    int found = 0;
    int pending = -1;                   /* the ID field a data field belongs to */
    uint16_t w = 0;
    for (uint32_t i = 0; i + 16 <= nc; i++) {
        w = (w << 1) | bit_at(cells, i);
        if (i < 15 || w != SYNC_A1) {
            continue;
        }
        uint32_t s = i - 15;            /* first cell of the first A1 */
        if (s + 64 > nc || word_at(cells, s + 16) != SYNC_A1 || word_at(cells, s + 32) != SYNC_A1) {
            continue;
        }
        uint32_t p = s + 48;            /* the mark */
        uint8_t mark = byte_at(cells, p);
        if (mark == 0xfe) {
            if (p + 16 * 7 > nc || found >= max_secs) {
                break;
            }
            uint8_t id[10] = { 0xa1, 0xa1, 0xa1, 0xfe };
            for (int b = 0; b < 6; b++) {
                id[4 + b] = byte_at(cells, p + 16 * (1 + b));
            }
            mfm_fmt_sector_t *e = &secs[found];
            *e = (mfm_fmt_sector_t) { .c = id[4], .h = id[5], .r = id[6], .n = id[7],
                                      .id_ok = mfm_crc16(id, sizeof(id), 0xffff) == 0 };
            pending = found++;
            i = p + 16 * 7 - 1;
            w = 0;
        } else if (mark == 0xfb || mark == 0xf8) {
            if (pending < 0) {
                continue;               /* a data field without an ID field */
            }
            mfm_fmt_sector_t *e = &secs[pending];
            uint32_t len = e->n <= 3 ? 128u << e->n : 0;
            if (len && p + 16 * (1 + len + 2) <= nc) {
                uint8_t head[4] = { 0xa1, 0xa1, 0xa1, mark };
                uint16_t crc = mfm_crc16(head, 4, 0xffff);
                uint8_t *out = len == MFM_SECTOR_SIZE ? data + pending * MFM_SECTOR_SIZE : NULL;
                for (uint32_t b = 0; b < len + 2; b++) {
                    uint8_t v = byte_at(cells, p + 16 * (1 + b));
                    crc = mfm_crc16(&v, 1, crc);
                    if (out && b < len) {
                        out[b] = v;
                    }
                }
                e->data_ok = out && crc == 0;
                i = p + 16 * (1 + len + 2) - 1;
            }
            pending = -1;
            w = 0;
        }
    }
    return found;
}
