#pragma once

/* Persisted emulated-RAM image ("suspend to SD").
 *
 * A real Palm keeps its RAM battery-backed: a reset re-runs the ROM boot code
 * with the storage heap still present, so every database survives. This module
 * reproduces that for the emulator: the whole BUS_RAM_SIZE image is written to
 * the SD card, and at boot it is loaded back before the CPU starts, after which
 * main.c runs m68k_warm_reset() instead of a cold reset. The OS then warm-boots
 * and finds its own storage RAM, exactly like a hardware reset.
 *
 * Layout: two independent slots (/state/ram.a, /state/ram.b), each a small
 * header (magic, length, sequence, CRC32 over the payload) followed by the raw
 * RAM image. A save always writes the slot that is NOT the newest (via a .tmp
 * file and rename), so a power loss mid-write leaves the previous good image
 * intact. Load picks the newest slot whose CRC matches.
 *
 * Not to be confused with the PDB backup/restore engine (components/installer),
 * which exports databases for portability/HotSync. This is a whole-machine
 * snapshot for resume. */

#include <stdint.h>
#include <stdbool.h>

typedef enum {
    STATE_OK = 0,
    STATE_NO_SD,        /* card missing / mount failed */
    STATE_NO_IMAGE,     /* no valid slot present */
    STATE_BAD_IMAGE,    /* headers present but no slot passed validation */
    STATE_IO,           /* file write/read failed */
} state_store_result_t;

/* Load the newest valid RAM image into the emulated RAM array.
 * Call after bus_init() and before starting the CPU task. On failure the caller
 * must cold-boot; the emulated RAM is reset to its power-on contents (zeroed,
 * with the ROM reset vector) before returning non-OK. */
state_store_result_t state_store_load_ram(void);

/* Save the current emulated RAM to the older slot. Call on the CPU task (the
 * only writer of emulated RAM) and prefer a moment when the emulated CPU is
 * stopped/idle so the storage heap is not mid-update. Blocks for a second or
 * two while the 2 MB image is written. */
state_store_result_t state_store_save_ram(void);

const char *state_store_result_str(state_store_result_t r);

/* Sequence number of the image most recently loaded or saved (0 if none). */
uint32_t state_store_last_seq(void);
