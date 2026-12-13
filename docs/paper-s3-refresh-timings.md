# PaperS3 (ED047TC1 / M5GFX `Panel_EPD`) E-paper Refresh Timings

Measured on the M5Stack PaperS3 raw parallel panel, driven by M5GFX 0.3.1
`Panel_EPD` (no IT8951 controller). Times are wall-clock from
`pushGrayscaleImage()` entry to `waitDisplay()` return, i.e. everything the
display task spends on one frame, including the pixel copy into M5GFX's
internal buffer.

Unlike the IT8951, **the PaperS3 panel is not timed by dirty area**. Every LUT
step scans all 540 gate lines and clocks all 960 source pixels:

```
960 px / 4 px-per-byte + 8 line_padding = 248 B per line
248 B @ 16 MHz ≈ 124 µs per line
540 lines ≈ 67 ms per LUT step   (full panel, every step, regardless of rect)
```

So the cost of a refresh is:

```
refresh_ms ≈ steps(mode) × 67 ms + pixel-conversion (a few ms)
```

| Mode (`epd_mode_t`) | LUT rows / steps | Full-panel cost | Used for |
|---------------------|-----------------:|----------------:|----------|
| `epd_fastest`       | 5                | ~335 ms         | live DU/A2 updates, first 40 (boot) frames |
| `epd_fast`          | 8                | ~536 ms         | later GC16 redraws, 3 of every 4 idle de-ghost cleans |
| `epd_text`          | 12               | ~800 ms         | (available, currently unused) |
| `epd_quality`       | 20               | ~1340 ms        | every 4th idle de-ghost clean |

Note that a push whose pixels are already at their target ends early: the idle
de-ghost repaint of an unchanged frame measured 121 ms even in a 5-step mode,
because the driver stops as soon as no pixel has a pending LUT step left.

## Why the dirty rectangle does not make updates cheaper

The dirty-rect tracking in `paper_epd.cpp` still helps the CPU side (smaller
copy, less LUT step bookkeeping) and keeps the pixels outside the rect at their
current level, but the panel scan cost is unchanged. Measured on hardware:

| Change | Rect pushed | Mode | Before fix | After fix |
|--------|-------------|------|-----------:|----------:|
| 251 B  | 480×480     | text (12) | 22 234 ms | — |
| 315 B  | 332×441     | fastest (5) | 6 614 ms | ~350 ms (expected) |
| 313 B  | 324×441     | fastest (5) | 6 693 ms | ~350 ms (expected) |

Reducing the rect from 480×480 to 332×441 did **not** reduce the time; changing
the waveform did.

## The other half: composing the frame is not free either

A refresh measured two separate costs:

```text
display: refresh #32 DU (634 B) 412 ms
paper_epd: push 480x477 @148,33 mode=4 273 ms
```

The 139 ms difference was `region_load()`, which recomposes the **whole**
region box (480x480) on every refresh even when only 40x84 changed, and it ran
the full inverse transform (`layout_region_panel_to_palm`: two integer
divisions plus a rotation switch) per panel pixel — 230 400 times. Measured
consistently at ~150 ms regardless of the dirty rectangle.

`surface_fill_row()` now uses `layout_region_row_map()`: the inverse is
separable along a row (axis-aligned 90-degree rotation + integer scale), so one
Palm pixel is sampled and replicated `scale` times. The host self-test asserts
the row map reproduces `layout_region_panel_to_palm` exactly for all four
rotations and non-uniform scales. Together with branch-free 4bpp packing and a
single log line per refresh, the difference is down to ~35 ms.

## The 20× regression: task-priority starvation

`Panel_EPD` creates a background task named `epd` that performs the actual
panel scan (`Panel_EPD::task_update`). Its defaults are:

```cpp
uint8_t task_priority    = 2;
uint8_t task_pinned_core = -1;   // created from core 0 -> lands on core 1
```

On this firmware the m68k interpreter task runs on core 1 at priority 5 and
yields to the idle task for 1 ms every 20 ms. The writer therefore received
roughly 5 % of the core, which matches the measured slowdown almost exactly
(6.6 s observed vs ~0.35 s of panel time).

`paper_epd.cpp` now raises the writer above the emulator
(`vTaskPrioritySet(xTaskGetHandle("epd"), 6)`). While a frame is scanning the
panel is the bottleneck anyway, so the emulator pauses ~0.35 s per 5-step push
and runs at full speed between pushes.

Runtime core migration was not an option: IDF's standard FreeRTOS does not
compile `vTaskCoreAffinitySet()` (that API is Amazon-SMP-only), and the
`Panel_EPD` task priority/core are fixed at creation time.

## Policy implications

1. **Fewer steps beats a smaller rectangle.** Pick the shortest waveform the
   content tolerates, and coalesce updates instead of pushing every change.
2. **Batch changes.** A push blocks the display task for the full scan, so two
   changes 100 ms apart should share one push wherever possible (the diff is
   always taken against what the panel actually shows).
3. **`epd_quality` is a de-ghost operation, not a live mode.** At ~1.34 s it is
   only worth it when the user is idle; Dragonfruit's idle-clean tier is the
   only caller.
4. **The right-to-left wipe is the panel's scan order**, not tearing or missing
   data — it is simply visible at these speeds and unavoidable.

## Measuring again

Each refresh logs one line with the rectangle, mode and duration of the panel
push, plus the total refresh time (compose + scan):

```text
paper_epd: push 36x6 @460,213 mode=4 180 ms (n=50)
display: refresh #50 DU (11 B) 241 ms
```

`paper_epd` logs the first 20 pushes, anything over 500 ms, and every 50th push
afterwards, so the serial log stays out of the hot path. A separate
`display: refresh #N GL16 idle-clean, N ms` line marks each de-ghost repaint.

If a push reports seconds rather than the table above, check the
`EPD writer task prio -> 6` line at boot: if the writer was not found, it is
still contending with the emulator core.
