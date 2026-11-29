/*
 * A new, empty, formatted Atari disk image (plain C, also built in the host
 * tests). Two layouts, .ST:
 *  - DD 720 KiB: 80 tracks x 2 sides x 9 sectors, as TOS formats a
 *    double-sided disk;
 *  - HD 1.44 MB: 80 x 2 x 18, the PC 1.44 MB layout (the Falcon and a PC
 *    both read it).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define ST_BLANK_SIZE       737280u     /* DD: 80 x 2 x 9 x 512 */
#define ST_BLANK_HD_SIZE    1474560u    /* HD: 80 x 2 x 18 x 512 */

/*
 * Fill out[ST_BLANK_SIZE] with an empty FAT12 file system: boot sector
 * with BPB (not executable), two empty FATs, an empty root directory and
 * unused data sectors. serial: the 24-bit disk serial number (TOS uses it
 * to notice disk changes; make it differ between disks).
 */
void st_format_blank(uint8_t *out, uint32_t serial);

/* The same for HD into out[ST_BLANK_HD_SIZE]. */
void st_format_blank_hd(uint8_t *out, uint32_t serial);

/* Only the system area (boot sector, FATs, root directory): its size, and
 * the bytes. The rest of a blank image is 0xE5 (written in pieces). */
unsigned st_format_system_bytes(bool hd);
void st_format_system(uint8_t *out, bool hd, uint32_t serial);
