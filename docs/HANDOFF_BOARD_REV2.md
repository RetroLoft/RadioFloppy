# Handoff: board revision 2 (state at 2026-10-23)

For whoever continues this work (a new Claude session or a person). Read
this first, next to `docs/HANDOFF_HFE.md` (the HFE player, on `main`).

## Where things stand

The rev 2 firmware is **merged into `main`** and runs on the rev 2 board.
**Revision 1 is history**: not supported any more. Do not flash current
firmware on a rev 1 board (GPIO20 is the buzzer there and the LED on J4
pin 3 on rev 2). The next board, v1.2, is ordered: see *Board v1.2* below.

## What changed from revision 1 to 2

Source: the U1 pads and their nets in the KiCad design (then `hardware/v1.1`,
now `hardware/v1.2`; all 44 pads checked) and the user's hardware description.

| Function | Rev 1 | Rev 2 | Circuit |
| --- | --- | --- | --- |
| Buzzer | GPIO20 | **GPIO46** | 1k to the BC817 base. GPIO46 is a strapping pin, pulled low at reset: silent while booting. |
| LED_STATUS | GPIO48 (DevKitC RGB LED) | **GPIO20** | 470R to J4, active high. Native USB D+ pad: `usb_phy_release_pins()` stays needed. |
| LED_ACTIVITY | GPIO38 | **GPIO48** | 470R to J4, active high. Also the DevKitC RGB LED data input: used as plain GPIO, that LED stays dark. |
| SD_CS | – | **GPIO38** | J5, external SD card module (SPI: CS, MOSI, CLK, MISO, 3V3, GND). |
| DS0/DS1 pull-ups | – | **10k to +5 V** (R4/R5) | Connector side of the SN74LVC245A. MOTOR and the other inputs still float while the Atari is off. |

Unchanged: all Shugart inputs and outputs, NOR flash (CS 10, MOSI 11,
CLK 12, MISO 13, IO2 14, IO3 9), I2C (SDA 47, SCL 21), buttons (SW_PREV 8,
SW_NEXT 19), UART0.

## What the first rev 2 firmware did (branch `wip/board-rev2`, merged and deleted)

- `main/board_pins.h`: rev 2 pin map; the SPI bus pins are named once
  (`PIN_SPI_*`) because the NOR flash and the SD card share them.
- **Shared SPI bus**: SD_CS is driven HIGH in the bootloader hook
  (`bootloader_components/early_pins`) and again with NOR_CS in
  `spi_cs_release()` (`main/board.c`, called from `app_main`), so a card in
  J5 can never answer NOR flash traffic, even before there is SD code.
- **Changed 2026-10-21 (user request):** setting `leds` (1 or 2 LEDs on
  J4, web Settings / API, settings record v6). J4 pin 3 (GPIO20) is now
  always disk activity; the WiFi status goes to J4 pin 1 (GPIO48) with 2
  LEDs, and with 1 LED to the DevKitC RGB LED (WS2812 on GPIO48, RMT
  channel without DMA, dim blue). The description below is the original
  rev 2 design, kept for history.
- `main/leds.c` (replaces the RMT/WS2812 `status_led.c`), plain GPIOs:
  - LED_ACTIVITY: on while drive B: is selected and MOTOR is active (armed).
  - LED_STATUS (WiFi): off = connected; 1 Hz blink = starting or joining;
    on = no connection for `LEDS_WIFI_GIVE_UP_MS` (60 s) or no network set
    (it keeps retrying and goes off once connected); 4 Hz blink = WiFi
    setup mode. The 60 s and the setup-mode blink were chosen by Claude,
    the rest by the user.
  - `wifi_net_get_status()` now reports `started` and `down_ms` for this.
  - Started in normal mode, without emulation (unsupported machine) and in
    setup mode.
- Removed: `led_test.c`, `button_test.c`, `status_led.c/.h`. The loopback
  test stays (useful on rev 2 too).
- README updated for rev 2.
- Build on the Windows laptop into a separate directory:
  `idf.py -B C:\Users\frank\esp\build-radiofloppy-rev2 -p COMx build flash`.

## Test results on the rev 2 board (2026-10-21 .. 10-23)

| Item | Result |
| --- | --- |
| Flash (app only), boot, image library on the NOR flash | OK (21 images, catalog intact; the library has since been removed) |
| DS0/DS1 pull-ups | OK with the Atari on: `"selected": false` when idle. RadioFloppy is an external drive with its own supply (J2), so the pull-ups stay powered when the Atari is off; but a switched-off Atari pulls every floppy line low through its unpowered chips (the select lines come straight from the YM2149), stronger than 10k. With the cable unplugged all lines are idle. Handled in the firmware since 2026-10-25, see below. |
| Atari reads a game through the emulator | OK |
| LEDs | Activity on J4 pin 3 OK. 1/2 LED setting (see below) switches at once. With 470R a standard green 3 mm LED is dim (about 2.5 mA). |
| SD card in J5 | OK: 32 GB SDHC mounted (SPI, 20 MHz), long file names, root directory created; the NOR flash keeps working next to it. |
| ST regression | `api_test.py` passes; `ui_test.py` only the known "full flash: NO_SPACE" failure (compression is on). |
| Not checked explicitly yet | Buttons left/right orientation; buzzer clicks on GPIO46; disk change while a game holds the drive. |

## Firmware changes after the first rev 2 version

- **Front panel LEDs** (setting `leds`, 1 or 2; web Settings, API): J4 pin 3
  (GPIO20) always shows disk activity. WiFi status (blinking while
  connecting, on when no connection can be made, off when connected, fast
  in setup mode): with 2 LEDs on J4 pin 1 (GPIO48), with 1 LED on the
  DevKitC RGB LED in dim blue (WS2812 on GPIO48 via an RMT channel without
  DMA). Default 1.
- **SD card** (`main/sd_card.c`): mounted at start-up on the shared SPI bus
  (own CS GPIO38, own lock), FAT with long file names, never formatted; a
  removed card is noticed, an inserted one mounted within about 10 s.
- **Root directory** (setting `root_dir`, settings record v7): the folder on
  the card where RadioFloppy works ("" = the card's root), strictly
  validated and only used below `/sd`; created when missing. The user's
  card has `My Floppies` set.

## Board v1.2 (built 2026-11-29, in the user's Falcon)

Design in `hardware/v1.2`, the successor of rev 2. Soldered by hand on a
hotplate (R2/R3 got 330R instead of 390R; the schematic keeps 390R), with
a new DevKitC. Test results are below the specification. The rev 2 design as it runs
today is the `hardware/v1.1` directory in the git history (up to 9e126d7).
Pin map: the same as rev 2, plus GPIO3. GPIO33-37 stay unusable (octal
PSRAM).

Made to be future-proof for the Falcon, DOS and Amiga, without jumpers:
what a pin does is chosen by the firmware per machine.

| Change | Parts (all 0805) | Why |
| --- | --- | --- |
| 1k pull-ups to +5 V on J1 pins 10 /DS0, 12 /DS1, 16 /MOTOR, 18 DIR, 20 /STEP, 22 /WDATA, 24 /WGATE, 32 SIDE1 | R4, R5 (were 10k), R7-R12 | Connector side of U3. The Falcon has no pull-ups on the computer side, see below. |
| Pin 2 readable as an input: 1k to +5 V, divider to GPIO3 (`DENS_3V3`, about 3.2 V) | R13 1k, R14 10k, R15 18k | PC density select. The ULN2003A output stays on pin 2 for disk change. |
| LED resistors 390R | R2, R3 (were 470R) | Brighter than 470R (user's choice). |
| U3 value corrected to SN74LVC245A**DW** | U3 | The footprint is SOIC-20W; the PW suffix is TSSOP and does not fit. |

Order the board at **1.2 mm** thickness: it fits the Gotek case better
(KiCad's stackup still says 1.6 mm, which only matters at the order).
`production/bom.csv` and `positions.csv` hold the SMT parts only, without
LCSC numbers (the first boards were soldered by hand on a hotplate). The
JLC plugin rewrites them with the through-hole parts on every run.

Why the Falcon needs this. With RadioFloppy as its internal drive the
Falcon said *Drive A: does not exist*. Raw idle levels
(`drive.input_levels`): DS0, DS1, WDATA, SIDE high; MOTOR, DIR, STEP,
WGATE low, so the drive is never armed. With the cable off RadioFloppy
those four lines stay low. A real Falcon drive, powered and without
cable, has pins 2, 10, 16, 18, 20, 22, 24, 32 high and 4, 6, 8, 12, 14,
26, 28, 30, 34 low: the drive pulls its inputs up. Firmware cannot fix
this on rev 2, the pull-ups must be on the connector side of U3.

The 1k value comes from reference designs (an enhanced Gotek type board:
1k on MOTOR, DIR, STEP, WDATA, WGATE, SIDE; the HxC CPLD board: 1k on
seven inputs), it was not measured on a real drive.

Test results (2026-11-29, Falcon, RadioFloppy as internal drive A:):

- **The Falcon sees the drive** once `drive_select` is DS0 (A:). The
  settings came along on the old flash chip and still said DS1.
- Idle levels: all inputs high (DS0, DS1, MOTOR, DIR, STEP, WDATA, WGATE,
  SIDE). DIR, STEP and WGATE were low on rev 2. **MOTOR now goes off**, so
  "motor off 2 s" saves work as intended.
- A game loads; HD disks work (see *HD disks* below).
- First power-up: brownout resets at `phy_init` (WiFi start) on USB
  power; fixed on the user's side (power), not a firmware issue.
- This DevKitC **resets when its UART port is opened** (the old one did
  not): opening the serial port to read the log restarts RadioFloppy.

Still to do on v1.2:

- **"Computer off" measured on v1.2 (2026-12-07, Falcon):** with the
  Falcon off all inputs read low despite the 1k pull-ups, `armed: false`:
  the STEP+WGATE rule still works, no change needed. A line (J1 pin 20)
  sits at 90 mV: the switched-off Falcon pulls it almost to ground, not
  through a diode to its 5 V (no back-powering). Current: about 4.9 mA
  per pull-up, about 40 mA for the 8 lines while the Falcon is off and
  RadioFloppy on. Harmless, but continuous. Next revision options:
  2.2k pull-ups (about 2 mA; check the Falcon still sees the drive, it
  did not with 10k), or pull-ups switched off by a transistor when the
  firmware sees "computer off".
- Check the other machines' levels the same way (STE, Mega, a machine
  without an internal drive).
- The open setup WiFi (both buttons 10 s) is not tested yet.

### HD disks (2026-11-29)

1.44 MB `.ST` images (80/2/18, also 79-84 cylinders) are played at 500
kbit/s: 200 000 cells of 1 us per track, GAP3 84 (`mfm_layout(18)`).
Read-only for now (writing needs the write decoder at 1 us cells).

- **Track memory**: one region of 4.37 MB holds two DD buffers (A/B) or
  one HD disk (4.2 MB). The track stride is a variable
  (`disk_track_stride`: 13000 DD, 25000 HD, 0 = no disk on a blank
  track), so a change of stride always goes through the blank track (see
  `disk_image.c`). When the new or the current disk is HD the current
  disk is taken out first (`take_out_current`), then the new one built.
- **From the SD card** an HD file is read track by track straight into
  the tracks (`disk_prepare_hd_sd`): 1.44 MB in one piece of PSRAM is
  often not free next to the kept sectors of a DD disk (measured: largest
  block 1.3 MB with 3 MB free). About 3.3 s without a disk. PSRAM uploads
  and the start-up disk still load the whole file.
- The PSRAM upload buffer is no longer kept after it became the active
  disk (it was never used again and blocked up to 1.44 MB).
- `GET /status` → `psram_largest`: largest free PSRAM block.
- **Falcon**: reads HD with J1 pin 2 not driven (high), so it detects
  HD itself. Test: `HD_TEST.ST` (FAT12, 3 text files made by a script):
  free space and file sizes right, the 1 064 000-byte file copied to the
  hard disk without errors. The real Falcon drive, powered without cable,
  measured 5 V on pin 2 with any disk (inconclusive: its outputs are
  probably gated by select).
- **Pin 2 test switch** `PUT /api/v1/debug/pin2` (`off`, `density` = low
  with an HD disk while selected, `low`), not saved: for PC and Amiga
  later.

HD writing (2026-11-30, tested on the Falcon: delete, copy a game,
re-insert): decoder with 1 us cells; an HD disk from the card keeps its
1.44 MB of sectors (allocated after the old disk is out); saving copies
only the changed 64 KiB blocks (copy on write, `disk_snapshot`); the
track rebuild buffer is in PSRAM. **After every disk change both RMT
channels restart together** (`flux_stream_resync`): without it the
played data sat a few ms off INDEX after an insert (not visible in the
encoder's own counters), reading mostly worked but every write was
rejected as "position". Blank HD disk: `POST /sd/disks` `"density":
"hd"` (PC 1.44 MB layout), web page choice 720 KB / 1.44 MB.
Copy test (2026-12-07, Double Bobble folder to a new HD disk and back,
compared byte for byte): first 9 sectors held the data of the sector
before (a received write was matched to the *next* WGATE when decoding
was late), then 4-8 sectors stayed empty ("no data mark": the receiver
was re-armed after the next write had begun). Fixed: each capture is
matched to its own WGATE by time (`drive_find_write_start`, ring of 8);
a small task on core 0 (priority 23) only copies and re-arms, decoding
runs in another task with 4 PSRAM slots; the snapshot holds the lock
one 64 KiB block at a time; the data lag behind INDEX is tracked and
corrected (`flux_stream_data_lag_us`, realigned while not selected).
Result: identical copy, 1496 sectors, 0 rejected. `write.rx_arm_max_us`
(API) was 1456 us against about 2 ms between HD writes: small margin.
`write.last_rejection` says why the last write was refused.
Formatting from the Falcon (2026-12-07): the receiver runs with partial
receive (one piece per DMA block, `rx_task` on core 0 collects them); a
capture longer than a sector slot goes into a track buffer (~400 KiB,
allocated per track) and `mfm_decode_track_write` finds ID and data
fields. Accepted when the track has the image's sector count, N=2, IDs
for this C/H, R 1..spt; otherwise refused with a reason. Tested: desktop
format of a new 1.44 MB disk (160 tracks x 18), then the Double Bobble
copy: identical. Re-arm time is now about 0.5 ms (only the last piece is
copied at the end of a write).
DD check after all of this (2026-12-07, Falcon): new 720 KB disk,
desktop format double sided (160 tracks x 9), the Double Bobble folder
copied to it (the .TXT did not fit) and back: every file identical,
3239 sectors, 0 rejected. Internal RAM: task stacks of remember, write
decoder, save and LEDs moved to PSRAM (free 20 -> 37 KiB); writing takes
the INDEX time from the stream when the pin was not seen (after a
realign), which had lost the FAT and directory sectors of a copy.
Pin 2 test (2026-12-07): the Falcon ignores J1 pin 2. With pin 2 low
(`debug/pin2` "low") a DD disk reads normally and an HD format on it
fails just as slowly as with pin 2 high; an HD disk reads normally too.
TOS finds the density itself. Pin 2 stays "off" (not driven).
Next: HFE at 500 kbit/s. The flux monitor does not start any more (no
internal RAM) and does not fit HD tracks (MON_MAX_FLUX).

Firmware still to write (the `machine` setting exists, only Atari is
supported):

| Machine | Pin 2 | Pin 34 |
| --- | --- | --- |
| Atari ST, Amiga | disk change (output) | ready |
| IBM PC / DOS | density (input, GPIO3) | disk change |

The Amiga pin use of pins 10-16 is not confirmed from A500 schematics yet.

Not on v1.2: a sense of whether the computer is powered (its +5 V is not
on the Atari floppy port), so the firmware still infers that from the
lines.

## Images on the SD card (done) and what comes next

The image library on the NOR flash is gone (`image_store.c`,
`img_codec.c`, `hfe_import.c` and their tests removed; the old catalogs
are erased once at start-up). Now:

- Images are files below the root directory. API: `/sd/files`,
  `/sd/folders`, `/sd/disks` (new blank 720K .ST), uploads with
  `"destination": "sd"`, `PUT /current {"sd_path"}` for .ST and .HFE
  (HFE decoded while it is streamed from the card, 8 KiB pieces). PSRAM
  uploads (.ST) stay for "play now".
- The NOR flash holds the settings (record v9: `last_sd`, `last_sd_crc`)
  and one copy of the last disk (`main/disk_copy.c`, up to 3 MiB,
  written about 5 s after the last change, data in 64 KiB erase blocks:
  2 MB in about 17 s). Start-up: the file from the card; without a
  readable card the copy (path and CRC must match); a card without the
  file: no disk. See `docs/FLASH_LAYOUT.md`.
- Buttons: previous/next image file in the folder of the disk inserted
  last (natural sort as the web page), no wrap-around.
- Writing: an .ST file on the card is writable unless it has the FAT
  read-only attribute (lock in the web page, `PUT /sd/files
  {"read_only"}`). A save (motor off 2 s) patches the changed 64 KiB
  blocks of the flash copy and commits it as pending (copy header v3),
  writes the same blocks into the file in place and checks its CRC, then
  marks the copy synced. A pending copy is written to the card at the
  next start-up; when the file was replaced or deleted meanwhile, the
  changes go to `<name> (changes).st`. Tested on the ST: Bolo copied from
  a real floppy onto a new disk and loaded from it (925 sectors). Power
  cut test (test build with a 20 s pause between journal and card, ESP
  RESET in the pause): the changes were written from the flash to the
  card at start-up, the image checked on a PC (FAT and folders intact).
- The MOTOR input reads as on all the time with the ST idle (seen
  2026-10-25), so "motor off 2 s" never triggered a save (it came after
  the 60 s fallback). A save now also starts when the emulated drive
  (DS0/DS1, setting `drive_select`) has not been selected for 3 s.
- **Atari switched off** (2026-10-25). Raw input levels measured
  (`GET /status` → `drive.input_levels`, 8 s each):

  | Line | Atari off | Atari on, idle at the desktop |
  | --- | --- | --- |
  | DS0, DS1, STEP, WDATA, WGATE, SIDE | low | high |
  | MOTOR, DIR | low | low |

  STEP (a pulse of a few us) and WGATE (at most one track, ~200 ms) are
  never low together while the Atari runs. So: both low → not a
  selection (`emulator_is_selected`, at once: no track/side flash on the
  display), and after 500 ms the drive is disarmed (outputs released,
  saves and disk changes no longer wait for a "writing" Atari);
  re-armed when the select line, STEP and WGATE are high again
  (`floppy_app.c`). Independent of DS0/DS1, so also for an ST without
  an internal drive where RadioFloppy is A:; only tested as B: on the
  user's ST. Other machines (STE, Mega, Falcon, other computers) may
  behave differently: check `input_levels` with the computer off.

Tested on the board: inserting .ST and HFE from the card, the flash
copy, the buttons (their task needs 8 KiB of stack for a step), and
starting without the card from the copy (Klax, HFEv3 2.9 MB: 6.7 s).

Later: HFE tracks read per cylinder when the Atari asks for them instead
of the whole disk in PSRAM; then raise `HFE_MAX_SEGMENTS` (keep
smoothing).

## Firmware update over WiFi (OTA, 2026-11-29)

`main/fw_update.c`, `POST /api/v1/firmware` (see `docs/API.md`). The
partition table has `otadata`, `ota_0`, `ota_1` (4 MB each; nvs and
phy_init kept their offsets). The v1.2 board got it with one USB flash;
`idf.py flash` also writes `otadata`, which sits where the old factory
app started. Rollback is on in the bootloader: a new image is confirmed
when WiFi connects, setup mode starts, or after 10 minutes.

Tested on the v1.2 board: random data and `bootloader.bin` refused
(running firmware unchanged); the real image installed in 4.5 s and
started from the other partition; a test build that aborts at start-up
was installed, crashed once and the bootloader went back to the previous
firmware by itself (about 6 s, settings and disk intact).

Web page (2026-11-29): Settings → Firmware shows the partition and has a
form to install a `RadioFloppy.bin` file (progress, waits for the restart).

### Online updates from GitHub Releases (2026-11-29)

The user wants RadioFloppy to find updates itself: `main/fw_online.c`
reads `api.github.com/repos/RetroLoft/RadioFloppy/releases/latest` over
HTTPS (ESP-IDF certificate bundle), at most once a day (SNTP time; the
last result is a blob in NVS namespace `fw_online`, so a restart neither
checks again nor forgets the banner), first a minute after WiFi is up,
and on *Check now*. A newer tag shows a banner on the home page and the
notes plus *Install* under Settings; the device downloads the asset
`RadioFloppy.bin` (redirects to GitHub's download host) through
`fw_update.c`. API: `GET /system/update`, `POST /system/update/check`,
`POST /system/update/install` (docs/API.md). Version compare:
`fw_version.c` (host test).

- **Internal RAM is tight.** Linking mbedTLS moved the heap enough that
  the WDATA receiver's 32 KiB DMA buffer (one piece, internal) no longer
  fitted at `disk_write_init` (disks stayed write-protected, "write
  receiver not available"). Even before, the largest block was only
  about 32 KiB. Fix: `disk_write_reserve()` takes the buffer at the
  start, before WiFi. TLS buffers go to PSRAM
  (`CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC`), the module's state too. The
  boot log line "Write: receiver …" shows the internal DMA RAM left.
- **Releases** are built by GitHub Actions on a tag `v<PROJECT_VER>`
  from `sdkconfig.defaults` only. A local `build/RadioFloppy.bin`
  contains the WiFi SSID and password of the local `sdkconfig` (checked:
  they are in the binary) and must never be published.
- Tested: the check reaches GitHub ("no firmware release published yet"),
  the daily limit holds across a restart, the page with a faked update.
  Release v1.0.1 (first one, built by the workflow in 2.5 min, checked
  free of credentials): the v1.2 board on 1.0.0 found it with *Check now*,
  downloaded and installed it from the web page in 22 s, restarted on
  1.0.1 (ota_1, confirmed, "up to date"); API and UI tests pass on it.

Next steps the user wants: update from the SD card.

## Working with this user

Same rules as in `docs/HANDOFF_HFE.md`: Dutch in conversation, English in
code and docs; phase by phase, ask before starting the next step; commit
and push only when asked.
