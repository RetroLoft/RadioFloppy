/*
 * Empty formatted Atari disk. See st_format.h. The layouts below.
 */
#include <string.h>

#include "st_format.h"

#define SECTOR          512
#define HEADS           2
#define TRACKS          80
#define BOOT_EXEC_SUM   0x1234      /* big-endian word sum of an executable boot sector */

typedef struct {
    unsigned spt, spc, fat_sectors, root_entries, media;
} layout_t;

/* DD: 0 boot, 1-5 FAT 1, 6-10 FAT 2, 11-17 root (112), 18-1439 data
 * (711 clusters of 2 sectors). */
static const layout_t DD = { 9, 2, 5, 112, 0xf9 };
/* HD: 0 boot, 1-9 FAT 1, 10-18 FAT 2, 19-32 root (224), 33-2879 data
 * (2847 clusters of 1 sector). */
static const layout_t HD = { 18, 1, 9, 224, 0xf0 };

_Static_assert(TRACKS * HEADS * 9 * SECTOR == ST_BLANK_SIZE, "720 KiB");
_Static_assert(TRACKS * HEADS * 18 * SECTOR == ST_BLANK_HD_SIZE, "1.44 MB");

static void le16(uint8_t *p, unsigned v)
{
    p[0] = v & 0xff;
    p[1] = v >> 8;
}

static unsigned boot_sum(const uint8_t *b)
{
    unsigned sum = 0;
    for (int i = 0; i < SECTOR; i += 2) {
        sum += (b[i] << 8) | b[i + 1];
    }
    return sum & 0xffff;
}

static unsigned first_data(const layout_t *l)
{
    return 1 + 2 * l->fat_sectors + l->root_entries * 32 / SECTOR;
}

/* The system area: first_data(l) sectors. */
static void format_system(uint8_t *out, const layout_t *l, uint32_t serial)
{
    const unsigned total = TRACKS * HEADS * l->spt;

    memset(out, 0, first_data(l) * SECTOR);

    uint8_t *b = out;
    b[0] = 0x60;                        /* BRA.S, as TOS writes it */
    b[1] = 0x38;
    memcpy(b + 2, "RFLOPY", 6);         /* OEM / loader bytes */
    b[8] = serial & 0xff;               /* 24-bit serial number */
    b[9] = (serial >> 8) & 0xff;
    b[10] = (serial >> 16) & 0xff;
    le16(b + 11, SECTOR);               /* BPB, little endian */
    b[13] = l->spc;                     /* sectors per cluster */
    le16(b + 14, 1);                    /* reserved sectors (boot) */
    b[16] = 2;                          /* FATs */
    le16(b + 17, l->root_entries);
    le16(b + 19, total);
    b[21] = l->media;
    le16(b + 22, l->fat_sectors);
    le16(b + 24, l->spt);
    le16(b + 26, HEADS);
    le16(b + 28, 0);                    /* hidden sectors */
    if (l == &HD) {
        b[510] = 0x55;                  /* PC boot signature: a PC reads the disk too */
        b[511] = 0xaa;
    }

    /* Never executable: the word sum must not be 0x1234. */
    if (boot_sum(b) == BOOT_EXEC_SUM) {
        b[10] ^= 0x01;
    }

    /* Both FATs: media byte, then FF FF for the two reserved entries. */
    for (int f = 0; f < 2; f++) {
        uint8_t *fat = out + (1 + f * l->fat_sectors) * SECTOR;
        fat[0] = l->media;
        fat[1] = 0xff;
        fat[2] = 0xff;
    }
}

static void format(uint8_t *out, const layout_t *l, uint32_t serial)
{
    const unsigned total = TRACKS * HEADS * l->spt;

    format_system(out, l, serial);
    /* Data sectors: the fill byte TOS writes when formatting. */
    memset(out + first_data(l) * SECTOR, 0xe5, (total - first_data(l)) * SECTOR);
}

void st_format_blank(uint8_t *out, uint32_t serial)
{
    format(out, &DD, serial);
}

void st_format_blank_hd(uint8_t *out, uint32_t serial)
{
    format(out, &HD, serial);
}

unsigned st_format_system_bytes(bool hd)
{
    return first_data(hd ? &HD : &DD) * SECTOR;
}

void st_format_system(uint8_t *out, bool hd, uint32_t serial)
{
    format_system(out, hd ? &HD : &DD, serial);
}
