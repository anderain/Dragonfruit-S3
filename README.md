<p align="center">
  <img src="docs/logo.webp" alt="Dragonfruit-S3" width="480">
</p>

# Dragonfruit-S3

![Dragonfruit-S3 running Palm OS](docs/image-1-stack.webp)

Dragonfruit-S3 is a port of the Dragonfruit Palm IIIx emulator to the
**M5Stack PaperS3** (ESP32-S3, 8 MB PSRAM, 960×540 raw parallel e-paper). It
boots Palm OS 3.x to the launcher, supports stylus, Graffiti and the silkscreen
buttons, and adds a PaperS3 display/touch/SD backend, a host UI and an on-device
menu for installing applications and managing databases.

Get firmware: [Release](https://github.com/anderain/Dragonfruit-S3/releases) | [M5 Burner](https://burner.m5stack.com/9NEUTW)

## Usage

### What you need

- M5Stack PaperS3
- A Palm IIIx / Palm OS 3.x ROM. The port has been verified with
  **`Palm-IIIx-3.1.rom`**. The ROM is copyrighted and is not included in this
  repository; obtain your own copy.
- A FAT32 microSD card
- Docker Desktop (the firmware builds in a reproducible ESP-IDF container)
- Python with `esptool` and `pyserial` on the host
- Windows PowerShell for the provided build/flash scripts

### Prepare the SD card

Only `palm.rom` is required. The other entries are optional.

```text
palm.rom         (required)  Palm IIIx ROM image, read into PSRAM at boot.
palm.cfg         (optional)  Screen/silkscreen layout plus serial settings.
digitizer.cfg    (optional)  GT911 touch sensitivity tuning.
install/         (optional)  Flat directory of .prc/.pdb/.pqa files.
backup/          (optional)  PDB backup destination / restore source.
state/           (created)   Whole-RAM snapshot slots (ram.a / ram.b).
```

- `/install` is browsed by the on-device MENU and is also auto-installed on a
  cold boot. Files stay in place, so a cold boot re-runs them. A valid `/state`
  snapshot skips the scan; delete `/state` to let `/install` run again.
- `/backup` is written by `MENU → BACKUP DBs` and read by `RESTORE DBs`.
- `/state` is written by `MENU → SAVE RAM`, the bottom-bar POWER button or the
  console `save` command. Delete it for a first-boot-like cold start.

To change the layout, copy [`palm.cfg.example`](palm.cfg.example) to the card as
`palm.cfg` and edit it.

### Build and flash

```powershell
git clone https://github.com/anderain/Dragonfruit-S3.git
cd Dragonfruit-S3

./tools/fetch_m5gfx.ps1     # fetch M5GFX 0.3.1 (gitignored dependency)
./build.ps1                 # ESP-IDF build inside Docker
./flash.ps1 -Port COM5 -Monitor
```

The ROM is not embedded in the firmware. Put your `Palm-IIIx-3.1.rom` on the SD
card as `palm.rom` and insert the card before powering on. If the card or ROM is
missing or invalid, the device prints the reason on the e-paper panel.

### First boot

1. Insert the SD card and power on (or press reset).
2. Follow the Palm OS setup: welcome, digitizer calibration, country/time.
3. The launcher appears. Use the stylus for taps and Graffiti, or the printed
   silkscreen buttons.
4. The top bar provides MENU and a manual REFRESH. The bottom bar mirrors the
   Palm IIIx machine buttons (POWER, Date Book, Address, scroll up/down, To Do,
   Memo).

### The MENU

Open it with the top-bar MENU button. The entries are:

```text
RESUME
FILES / INSTALL
SAVE RAM
BACKUP DBs
RESTORE DBs
REFRESH SCREEN
ABOUT
POWER OFF
```

- **RESUME** closes the menu and resumes emulation.
- **FILES / INSTALL** browses `/install` and installs a selected database.
- **SAVE RAM** snapshots the whole emulated RAM to `/state`.
- **BACKUP DBs** exports the backup-flagged and built-in PIM databases to
  `/backup`.
- **RESTORE DBs** restores `/backup` into RAM. It asks for confirmation twice
  and requires a reboot afterwards.
- **REFRESH SCREEN** repaints the panel with the quality waveform to clear
  ghosting.
- **ABOUT** shows the JIT state, state sequence and free PSRAM.
- **POWER OFF** saves the RAM image and enters deep sleep.

### Install a PDB or PRC

1. Copy the `.prc`, `.pdb` or `.pqa` file into `/install` on the SD card.
2. Open MENU → FILES / INSTALL.
3. Tap the file. The confirmation page shows its name, size and Palm database
   name.
4. If a same-named database already exists, the page warns
   `REPLACES EXISTING DATABASE`.
5. Tap INSTALL. The Launcher is refreshed; a database that requests
   reset-after-install triggers a warm reset.
6. Installation does not save automatically. Use SAVE RAM or POWER if you want
   the change to survive a power cycle.

Installs are one file at a time. The source file is left in `/install`; a cold
boot will install it again, so remove or move files you do not want re-run.

### Backup and restore

- **BACKUP DBs** exports the PIM and `dmHdrAttrBackup` databases to `/backup`.
  ROM databases are skipped and counted.
- **RESTORE DBs** reinstalls the files in `/backup`, up to the 16-file installer
  cap. It asks for confirmation twice, then shows `N OK / M FAIL`.
- A restore replaces databases in place, so the running OS must not resume
  against them. The result page has a single **REBOOT** button; MENU/RESUME are
  ignored while the reboot is pending.
- After the rebooted Palm reaches its UI, the restored RAM is committed to
  `/state` automatically. The pre-restore image remains in the other slot as a
  rollback point.

### Saving, reset and power

- **SAVE RAM** writes the current 2 MB emulated RAM to `/state`.
- **POWER** saves the RAM image and enters deep sleep. The board's reset button
  boots again and restores the snapshot.
- A reset button press warm-boots from `/state` without losing databases.
- Delete `/state` for a clean cold boot. `/install` will run again.
- Normal use does not save automatically; use SAVE RAM or POWER.

### PC build (optional)

The emulator core and the Palm OS integration build on a PC with a thin ESP-IDF
shim.

```bash
cmake -S src/host -B build-host
cmake --build build-host
./build-host/dragonfruit -r Palm-IIIx-3.1.rom -c 150000000
```

Host options:

- `-r <rom>` — ROM path
- `-c <cycles>` — cycle cap
- `-i <file>` — queue a PRC/PDB/PQA to install once Palm OS boots
- `-b <dir>` — export RAM databases on exit
- `--ui` — interactive SDL3 window (build with `-DHOST_UI=ON`)

CMake also builds host-side self-tests:

- `test_layout` — layout transforms and panel/Palm round-trips
- `test_hostui` — menu pages, confirmations, result targets and canvas rendering
- `test_touch_config` — GT911 config checksum/parse/serialize
- `test_jit_cache` — segmented JIT block cache
- `test_jit_codegen` — Xtensa codegen fingerprint (takes a ROM path)

### Troubleshooting

- **No panel image**: check that the card is FAT32 and contains `/palm.rom`;
  check the serial log. Delete `/state` to force a cold boot.
- **`EMU` shows only ~3 MHz**: the JIT probe guard may be holding the JIT off.
  Fully power-cycle the board (unplug power/USB for a few seconds), then check
  the boot log for `JIT exec pool`.
- **Install fails**: the file may be corrupt or larger than the 512 KB install
  cap, or the database may still be open in a Palm app.
- **Restore requires a reboot**: expected; the OS cannot resume with cached
  database references.
- **Backup is incomplete**: ROM databases are intentionally skipped; only PIM
  and backup-flagged RAM databases are exported.

## Upstream

Dragonfruit-S3 is a PaperS3 port of
[Dragonfruit](https://github.com/megabytefisher/Dragonfruit). The upstream
project targets the M5Paper; this fork adds the PaperS3 display/touch/SD
backend, host UI, on-device MENU, installer and persistence.

## Design

The emulator core is portable C and has no ESP-IDF or board dependencies:

- **CPU** — a switch-dispatched 68000 interpreter with vectored interrupts and
  the `STOP` instruction used for sleep.
- **Bus** — a 24-bit address space with 2 MB RAM, the ROM window and the
  DragonBall register block.
- **Peripherals** — MC68EZ328 interrupt controller, 100 Hz timer, wall-clock RTC,
  GPIO, SPI (digitizer and battery ADC), UART and the LCD controller.

On the device, a burst JIT translates hot ROM blocks to native Xtensa and caches
them in executable internal memory. Only ROM is translated, so applications
loaded into emulated RAM stay on the interpreter. An ESP32-P4 RISC-V backend is
present but currently interpreter-only.

The PaperS3 layer adds the M5GFX `Panel_EPD` 960×540 backend, GT911 touch, SPI2
microSD, battery ADC, the host UI bars and the native-resolution silkscreen.
Palm integration includes pen injection through `EvtEnqueuePenPoint`, the
PRC/PDB/PQA installer, database backup/restore and whole-RAM snapshots.

The PC harness compiles the same core with `src/host/esp_shim.h`, writes PNG
snapshots headlessly and has an optional SDL3 window for interactive testing.

```text
src/main        ESP-IDF entry point and FreeRTOS tasks
src/components  m68k, bus, dragonball, display, input, layout, config,
                rom_loader, installer, hostui, state_store, m5_sd
src/host        PC harness and host-side self-tests
assets          artwork design sheets and the 1bpp import pipeline
docs            refresh timings, JIT, persistence, host UI notes
tools           fetch_m5gfx.ps1 and the artwork import/guide scripts
```

Performance: the JIT reaches about **14.9 MHz (~90% of a real IIIx)** on the
PaperS3. The panel sets the interaction rate: a fast full-area update costs
~0.35 s and a quality update ~1.34 s. See
[docs/paper-s3-refresh-timings.md](docs/paper-s3-refresh-timings.md),
[docs/esp32-s3-jit.md](docs/esp32-s3-jit.md),
[docs/persistence.md](docs/persistence.md) and
[docs/host-ui.md](docs/host-ui.md) for the measured details.

## License

MIT. See [LICENSE](LICENSE).

Dragonfruit-S3 is based on Dragonfruit by Kevin Fisher. Palm OS and Palm IIIx
ROMs are copyrighted by their respective owners and are not distributed here.

![Dragonfruit-S3 next to a Palm IIIe](docs/image-2-side-by-side.webp)
