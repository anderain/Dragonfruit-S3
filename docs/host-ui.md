# Host UI: Top Bar, Bottom Bar and Native Silkscreen

The Palm layout only occupies the middle of the 960x540 panel. The strips to the
left and right of it are free, and because the panel is presented rotated 90
degrees counter-clockwise (the Palm screen reads upright in portrait), they are
the **top** and **bottom** edges of the device:

```
panel x: 0..95   96..121  122..601  602..781  782..807  808..959
         TOP BAR  gap      screen    silk      gap       BOTTOM BAR
```

Both bars are host UI: taps there are intercepted by `input.c` and never reach
the emulated digitizer (`layout_panel_to_palm()` returns false for those
strips).

## Artwork pipeline

The graphics are drawn in portrait orientation as 1-bit black/white BMPs and
converted to C arrays:

```
assets/asset_*.bmp
      |  python tools/import_assets.py
      v
src/components/display/hostui_assets.c   (1bpp, MSB-first, 1 = ink)
```

`tools/make_layout_guides.py` generates the design sheets (red boxes around each
asset, blue for emulator output, green for structural lines) and blank canvases
at the exact sizes; see `assets/README.md` for the current dimensions.

The generated images are compiled into the firmware, so the UI does not depend
on the SD card. Re-run the importer after editing an asset.

## Layout contract (user/portrait coordinates)

Top bar, 540x96:

| asset   | size    | position |
|---------|---------|----------|
| menu    | 88x72   | (11, 10) |
| logo    | 310x72  | (115, 10)|
| refresh | 88x72   | (441, 10)|

Bottom bar, 540x152:

| asset   | size    | position | action |
|---------|---------|----------|--------|
| power   | 35x60   | (0, 46)  | save RAM, then deep sleep |
| date    | 72x72   | (51, 40) | vchrHard1 (Date Book) |
| addr    | 72x72   | (143, 40)| vchrHard2 (Address) |
| up      | 56x56   | (243, 16)| vchrPageUp |
| down    | 56x56   | (243, 80)| vchrPageDown |
| todo    | 72x72   | (327, 40)| vchrHard3 (To Do) |
| memo    | 72x72   | (419, 40)| vchrHard4 (Memo) |

The layout band (screen + silk) is shifted so the screen starts 26 px below the
top bar: `layout_set_top_inset(DISPLAY_HOST_TOP_INSET + DISPLAY_HOST_PALM_GAP)`
moves the default layout's topmost region to panel x=122; a custom palm.cfg
keeps its own placement. The bottom bar starts 26 px below the silk.

The bars have no background fill; the artwork sits directly on the paper, and a
2-px horizontal rule separates each bar from the Palm content 8 px clear of it
(top bar y=86..87, bottom bar y=0..1 bar-local).

The app buttons inject the same virtual characters as the real hardware buttons;
the ROM's Button preferences decide which application opens. They also wake a
sleeping Palm, exactly like the physical buttons.

## Rendering

`display_host_bars_draw()` (display.c) fills each bar white, blits the assets
into the backend's full-panel image, then pushes each bar once. The blit rotates
the portrait asset into the panel buffer:

```
panel_x = bar_x0 + asset_y + v
panel_y = 539 - (asset_x + u)
```

Because the bars live outside every layout region, Palm refreshes never touch
them; they are redrawn at boot and after a wake (`display_resume_after_wake`).
If a custom `palm.cfg` layout uses the strips (less than 148 px of margin on the
left or 152 px on the right), the corresponding bar is hidden.

## Silkscreen at native resolution

The Palm silk surface is 160x60, but the printed artwork is much finer than the
LCD. `silkscreen.c` therefore imports a **480x180** bitmap (3x supersampled) and
`surface.c` samples it with subpixel addressing: a panel pixel maps to a palm
pixel plus a subpixel, so the stock 3x layout renders the artwork 1:1 instead of
magnifying 160x60 into 3x3 blocks. Custom layouts still transform it through the
layout engine (nearest-neighbour at other scales), and touch mapping is
unchanged because the ROM's pen-button cells remain 28x28 palm pixels.

## Actions

- **MENU** pauses the emulated CPU (`g_emu_paused`) and opens the host menu over
  the Palm screen (see below). Tap the MENU button again, or choose RESUME, to
  close it and repaint.
- **REFRESH** forces a full-panel GC16 (quality waveform) from the composed
  image, clearing ghosting. While the menu is open it repaints the current menu
  page instead.
- **POWER** saves the 2 MB RAM image (see `docs/persistence.md`) and calls
  `esp_deep_sleep_start()`; the board has only a reset button, which boots again
  and restores the image.
- App / scroll buttons inject keys through the existing `EvtEnqueueKey` path.
  While the menu is open the scroll buttons page the file list; the app buttons
  are inert.

## Host menu

The menu is a 160x160 1-bpp Palm-style text UI rendered by
`components/hostui` and pushed with `display_show_screen()`: GC16 on open/close
and periodic de-ghost passes, A2 for selection/list updates. Only the display
task is parked for a redraw; the input task keeps sampling so taps are queued
instead of lost behind the e-ink push.

```
MENU
  RESUME
  FILES / INSTALL
  SAVE RAM
  BACKUP DBs
  RESTORE DBs
  REFRESH SCREEN
  ABOUT
  POWER OFF
```

- **FILES / INSTALL** lists `/sdcard/install` (flat, no subdirectories) and
  shows only `.prc/.pdb/.pqa` files. Copy files to that directory, open MENU,
  choose a file, then INSTALL.
- The confirmation page shows the file name, size and the Palm DB name parsed
  from the PDB header. If a same-named database already exists, it displays
  `! REPLACES EXISTING DATABASE` and still requires the explicit INSTALL tap.
- Installation reuses `installer_install_image()` (the same engine as the boot
  auto-installer and the console). On success the Launcher is refreshed; if the
  database requests reset-after-install the emulated Palm warm-resets.
- Installs are one file at a time. The source file is left in `/install`; a
  cold boot still re-runs the boot auto-installer, so remove or move files you
  do not want re-installed.
- **SAVE RAM** snapshots the paused machine to the state slots. Installation
  does not save automatically; use SAVE RAM or POWER after installing if you
  want the change persisted.
- **BACKUP DBs** exports the backup-flagged and built-in PIM RAM databases to
  `/sdcard/backup` as standard `.prc/.pdb` files. ROM databases are skipped and
  counted.
- **RESTORE DBs** reinstalls every file in `/sdcard/backup` (up to the existing
  16-file installer cap). It asks for confirmation twice, then shows the
  success/failure counts and a single `REBOOT` button: the running OS must not
  resume against the replaced databases. The restore is committed to the
  `/state` slots automatically once the rebooted Palm reaches its UI, so a later
  reset cannot silently load the pre-restore snapshot. The pre-restore state
  remains in the other slot.
- **POWER OFF** asks for confirmation, then saves and deep-sleeps.
- **ABOUT** shows the firmware name, JIT state, state sequence and free PSRAM.

Backup/restore needs a booted, awake Palm; the menu wakes a sleeping device and
shows `NOT READY` while the OS is still booting. On PaperS3 this menu is the
only on-device way to run the backup engine (the long-press side-button path and
`input_button_held()` do not exist on this board).

The menu canvas is pure C and unit-tested by `src/host/test_hostui.c`.
`assets/preview_menu.png` shows the menu, file list, install/backup/restore
confirmation, result, about, power and busy pages rendered at 3x.

The menu's state, 160x160 canvas and `/install` scan array are allocated from
**PSRAM**, not internal `.bss`. They add up to ~8 KB; keeping them out of the
internal DRAM leaves the contiguous block the 16 KB CPU task stack needs (the
ESP32-S3 otherwise silently fails to create the CPU task and the emulated Palm
never boots). Task-creation failures are now logged, and the CPU task retries
with a 12 KB stack before halting with an on-panel error.
