# tools/

Small host-side helpers used by the public build and artwork pipeline.

| Script | Purpose |
|---|---|
| `fetch_m5gfx.ps1` | Download M5GFX 0.3.1 into `src/components/M5GFX/` (gitignored, required for a firmware build). |
| `import_assets.py` | Pack the edited `assets/asset_*.bmp` artwork into `src/components/display/hostui_assets.c` (1bpp, MSB-first, 1 = ink). |
| `make_layout_guides.py` | Generate the blank layout guide sheets in `assets/` (`00_overview`, `10_top`, `20_bottom`, `30_silk`). It never overwrites existing artwork. |

## Firmware dependency

M5GFX is intentionally not committed. Run once after cloning:

```powershell
./tools/fetch_m5gfx.ps1
```

Then build with `./build.ps1` and flash with `./flash.ps1`.

## Artwork

The design contract (sizes, positions, the red/blue/green guide colors) is in
[`assets/README.md`](../assets/README.md). After editing a BMP:

```powershell
python tools/import_assets.py
```

The firmware compiles the generated `hostui_assets.c`, so the SD card is not
needed for the bars or the silkscreen.
