# Persistence: Whole-RAM Snapshot ("Suspend to SD")

A real Palm keeps its RAM battery-backed. Pressing the reset button re-runs the
ROM boot code with the storage heap still in place, so every database survives
without any export/import step. Dragonfruit-S3 reproduces that directly: the
2 MB emulated RAM is written to the SD card, and at boot it is loaded back
before the CPU starts, after which `m68k_warm_reset()` re-runs the ROM boot
code instead of a cold reset.

This is deliberately **not** the PDB backup/restore engine in
`components/installer`. That engine exports databases for portability (and
HotSync) and only covers databases that opt in via `dmHdrAttrBackup` or belong
to the built-in PIM apps. A whole-RAM snapshot covers everything — third-party
apps, Saved Preferences, Graffiti dictionaries, alarm state — and needs no
running OS to capture.

## Image layout

```
/sdcard/state/ram.a
/sdcard/state/ram.b
```

Each slot is a 40-byte header followed by the raw 2 MB RAM image:

| field       | meaning                                                   |
|-------------|-----------------------------------------------------------|
| `magic`     | `"DRAM"`                                                  |
| `version`   | format version (bumped when the header changes)           |
| `ram_bytes` | must equal `BUS_RAM_SIZE`                                 |
| `rom_crc`   | CRC32 of the ROM image — a different ROM invalidates it   |
| `seq`       | monotonically increasing save counter                     |
| `crc`       | CRC32 of the 2 MB payload                                 |
| `flags`     | reserved (bit 0 is intended for "verified to boot")       |

A save writes the slot that is **not** the newest (through `<slot>.tmp` and a
rename), so a power loss mid-write always leaves the previous image valid. A
load tries the newest slot first, validates the ROM and RAM CRCs, and falls
back to the other slot; if neither is valid the emulated RAM is reset to its
power-on contents (`bus_ram_cold_clear()`) and the device cold-boots normally.

## Saving

Three manual triggers exist today, plus the automatic post-restore commit described
below:

- the bottom host-UI bar's **POWER** button: saves the RAM image, then puts the
  ESP32 into deep sleep (the "off" state on a board that only has a reset
  button). Pressing reset starts it again and the saved image is restored;
- the host **MENU**'s `SAVE RAM` item, which snapshots the already-paused machine
  without sleeping (and shows the result on the menu);
- the debug console's `save` command (only usable when the serial bridge is in
  console mode), which snapshots without sleeping.

The CPU task services all of them. It waits up to ~200 ms for the emulated CPU to
STOP so the storage heap is not captured mid-update (the menu path is already
paused), writes the image (the POWER path also parks the display/input tasks to
show `SAVING...`/`POWER OFF`), then either returns or enters deep sleep. A 2 MB
save takes ~1.8 s on the PaperS3's SPI2 card; the emulator is paused for that
long.

## Booting from a snapshot

```
state: resumed RAM image: seq=1, 2097152 bytes, from /sdcard/state/ram.a
emu: CPU: warm boot from RAM image seq=1, PC=10C0....
```

The OS warm-boots and finds its databases. On this ROM that lands in the
Preferences app (normal reset behaviour) rather than the launcher, but Memo,
Address, To Do and installed applications are all intact.

While a valid snapshot is present, `/install` is **not** scanned: the installer
deletes and recreates databases, which would wipe their data. Delete
`/sdcard/state` to force a clean cold boot that re-runs `/install`.

## Restore from /backup

`MENU → RESTORE DBs` (or the console `restore`) replaces RAM databases in place.
That invalidates the running OS's cached LocalIDs, so the emulated Palm must
warm-reset before anything uses the new databases. The menu shows the counts and
a single `REBOOT` button; it cannot resume the OS without rebooting.

A restore also makes the existing `/state` image stale: it describes the
pre-restore RAM. To keep the restore across a later reset, the firmware commits
the restored RAM to the state slots automatically once the rebooted Palm reaches
its UI. The state store writes the older slot, so the pre-restore snapshot
remains available in the other slot as a rollback point. This is the one
automatic save in the system; it only happens after an explicit restore.

## Not implemented yet

- Automatic saves for normal use (the RAM is only persisted when asked); the
  post-restore commit described above is the one exception.
- Boot verification: `flags` is reserved for a "this image reached the UI"
  marker, which would let a corrupt-but-CRC-valid snapshot self-heal by
  falling back to a cold boot after a failed warm boot.
- Incremental (dirty-page) saves; every save rewrites the full 2 MB.
