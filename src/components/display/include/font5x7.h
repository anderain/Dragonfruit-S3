#pragma once

/* Shared 5x7 bitmap font.
 *
 * Glyphs are stored as ASCII art (see font5x7.c): the source IS the proof,
 * '#' is ink and anything else is blank. Only the characters the host UI and
 * the boot message screens draw are defined; an undefined character renders
 * as a blank cell (callers that want a visible fallback draw '?' first).
 *
 * Lowercase is folded to uppercase before lookup, matching the Palm IIIx's
 * built-in font look and keeping the table small. */

#define FONT5X7_W 5
#define FONT5X7_H 7

/* 7 row strings for `c`, or NULL if the glyph is not defined. */
const char *const *font5x7_glyph(char c);
