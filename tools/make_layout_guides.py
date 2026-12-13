#!/usr/bin/env python3
"""Generate 24-bit BMP design guides for the Dragonfruit-S3 host UI.

Everything the PaperS3 draws is one-bit (black ink on white paper). This script
produces design sheets with red rectangles marking the exact pixel area of every
asset, plus blank canvases at the exact asset sizes, so the artwork can be drawn
1:1 and handed back for conversion to 1bpp.

Coordinates used here are USER orientation: the device held portrait, i.e. what
the viewer sees (the panel is a 960x540 landscape part rotated 90 degrees).
A user-space WxH bitmap occupies a panel-space HxW rectangle.

Character glyphs are parsed from src/components/display/display.c's font5x7
table, so the guide labels match the firmware font.

Usage:  python tools/make_layout_guides.py [outdir]
Default outdir: assets/
"""

import os
import re
import struct
import sys

WHITE = (255, 255, 255)
BLACK = (0, 0, 0)
RED = (255, 0, 0)
BLUE = (0, 0, 255)
GREEN = (0, 150, 0)
GRAY = (150, 150, 150)

# ----------------------------------------------------------------- data

# User-space canvases and the assets inside them.
TOP_W, TOP_H = 540, 96
TOP_ITEMS = [
    # name, w, h, x, y
    ("MENU", 88, 72, 11, 10),
    ("LOGO", 310, 72, 115, 10),
    ("REFRESH", 88, 72, 441, 10),
]
TOP_SEP_Y = 86           # horizontal separator (8 px above the Palm screen)

BOT_W, BOT_H = 540, 152
BOT_ITEMS = [
    # Real Palm IIIx proportions: power is a small standalone button at the far
    # left; MEMO stays pinned at the right and the rest of the row is spread
    # evenly towards it (centres 92 px apart, scroll just right of the screen
    # centre at x=271). Vertically centred in the bar.
    ("POWER", 35, 60, 0, 46),       # half size, flush left
    ("DATE", 72, 72, 51, 40),
    ("ADDR", 72, 72, 143, 40),
    ("UP", 56, 56, 243, 16),
    ("DOWN", 56, 56, 243, 80),
    ("TODO", 72, 72, 327, 40),
    ("MEMO", 72, 72, 419, 40),      # position pinned at the right
]
BOT_SEP_Y = 0            # separator at the bar's inner edge
LABELS = {"POWER": "PWR"}

SILK_W, SILK_H = 480, 180        # native panel resolution (palm 160x60 at 3x)
SILK_ITEMS = [
    # The ROM's pen-button cells (palm 28x28 -> 84x84 native) plus the Graffiti
    # writing area. The silk artwork itself is supersampled 3x, so it is drawn
    # 1:1 on the panel instead of being magnified from a 160x60 bitmap.
    ("APPS", 84, 84, 0, 12),
    ("MENU", 84, 84, 0, 96),
    ("CALC", 84, 84, 396, 12),
    ("FIND", 84, 84, 396, 96),
    ("GRAFFITI", 312, 168, 84, 12),
]
# Structural lines the artwork must keep (palm y=160 divider, palm x=98 split).
SILK_DIVIDER_Y = 0
SILK_SPLIT_X = 294

# Overview: whole device in user orientation (panel y -> user x, panel x -> user y)
OV_W, OV_H = 540, 960
OV_TOP = (0, 0, TOP_W, TOP_H)
OV_SCREEN = (30, 122, 480, 480)
OV_SILK = (30, 602, 480, 180)
OV_BOTTOM = (0, 808, BOT_W, BOT_H)

# ----------------------------------------------------------------- canvas


class Canvas:
    def __init__(self, w, h, bg=WHITE):
        self.w = w
        self.h = h
        self.buf = bytearray(bg * (w * h))

    def px(self, x, y, c):
        if 0 <= x < self.w and 0 <= y < self.h:
            i = (y * self.w + x) * 3
            self.buf[i] = c[0]
            self.buf[i + 1] = c[1]
            self.buf[i + 2] = c[2]

    def fill(self, x, y, w, h, c):
        for yy in range(y, y + h):
            for xx in range(x, x + w):
                self.px(xx, yy, c)

    def hline(self, x0, x1, y, c):
        for x in range(x0, x1 + 1):
            self.px(x, y, c)

    def vline(self, x, y0, y1, c):
        for y in range(y0, y1 + 1):
            self.px(x, y, c)

    def rect(self, x, y, w, h, c):
        """1-px outline of the w x h box whose top-left is (x, y)."""
        self.hline(x, x + w - 1, y, c)
        self.hline(x, x + w - 1, y + h - 1, c)
        self.vline(x, y, y + h - 1, c)
        self.vline(x + w - 1, y, y + h - 1, c)

    def save_bmp(self, path):
        row = (self.w * 3 + 3) & ~3
        pad = row - self.w * 3
        data = bytearray()
        for y in range(self.h - 1, -1, -1):          # BMP is bottom-up
            base = y * self.w * 3
            rgb = self.buf[base:base + self.w * 3]
            bgr = bytearray(self.w * 3)
            bgr[0::3] = rgb[2::3]                    # BMP stores B, G, R
            bgr[1::3] = rgb[1::3]
            bgr[2::3] = rgb[0::3]
            data += bgr
            data += b"\0" * pad
        hdr = struct.pack("<2sIHHI", b"BM", 54 + len(data), 0, 0, 54)
        dib = struct.pack("<IiiHHIIiiII", 40, self.w, self.h, 1, 24, 0,
                          len(data), 2835, 2835, 0, 0)
        with open(path, "wb") as f:
            f.write(hdr + dib + bytes(data))


# ----------------------------------------------------------------- font


def load_font(display_c):
    text = open(display_c, encoding="utf-8", errors="replace").read()
    start = text.index("font5x7[")
    end = text.index("};", start)
    block = text[start:end]
    font = {}
    for m in re.finditer(r"\['(.)' - ' '\]\s*=\s*\{([^}]*)\}", block):
        ch = m.group(1)
        rows = re.findall(r'"([^"]*)"', m.group(2))
        if len(rows) == 7:
            font[ch] = rows
    return font


FONT = {}


def text_w(s, scale):
    return len(s) * 6 * scale - scale


def draw_text(cv, x, y, s, color, scale=1):
    cx = x
    for ch in s.upper():
        if ch == " ":
            cx += 4 * scale
            continue
        rows = FONT.get(ch)
        if rows:
            for gy, row in enumerate(rows):
                for gx, c in enumerate(row):
                    if c == "#":
                        cv.fill(cx + gx * scale, y + gy * scale, scale, scale, color)
        cx += 6 * scale


def draw_label_in_box(cv, x, y, w, h, s, max_scale=3):
    """Center `s` inside the box, shrinking until it fits."""
    for scale in range(max_scale, 0, -1):
        if text_w(s, scale) <= w - 8 and 7 * scale <= h - 6:
            tx = x + (w - text_w(s, scale)) // 2
            ty = y + (h - 7 * scale) // 2
            draw_text(cv, tx, ty, s, BLACK, scale)
            return
    draw_text(cv, x + 2, y + 2, s, BLACK, 1)


def draw_items(cv, items, ox=0, oy=0):
    for name, w, h, x, y in items:
        x += ox
        y += oy
        cv.rect(x, y, w, h, RED)
        draw_label_in_box(cv, x, y, w, h, LABELS.get(name, name))


# ----------------------------------------------------------------- sheets


def sheet_top(path):
    cv = Canvas(TOP_W, TOP_H)
    draw_items(cv, TOP_ITEMS)
    cv.hline(0, TOP_W - 1, TOP_SEP_Y, GREEN)
    cv.hline(0, TOP_W - 1, TOP_SEP_Y + 1, GREEN)
    draw_text(cv, 6, 2, f"TOP BAR {TOP_W}X{TOP_H}", GRAY, 1)
    draw_text(cv, 300, TOP_SEP_Y + 3, "SEPARATOR", GREEN, 1)
    cv.save_bmp(path)


def sheet_bottom(path):
    cv = Canvas(BOT_W, BOT_H)
    draw_items(cv, BOT_ITEMS)
    cv.hline(0, BOT_W - 1, BOT_SEP_Y, GREEN)
    cv.hline(0, BOT_W - 1, BOT_SEP_Y + 1, GREEN)
    draw_text(cv, 6, BOT_SEP_Y + 4, "SEPARATOR", GREEN, 1)
    draw_text(cv, 6, BOT_H - 12, f"BOTTOM BAR {BOT_W}X{BOT_H}", GRAY, 1)
    cv.save_bmp(path)


def sheet_silk(path):
    cv = Canvas(SILK_W, SILK_H)
    draw_items(cv, SILK_ITEMS)
    # Structural lines that must stay in the artwork (palm y=160 divider, the
    # letter/number split of the Graffiti area at palm x=98).
    cv.hline(0, SILK_W - 1, SILK_DIVIDER_Y, GREEN)
    cv.vline(SILK_SPLIT_X, 0, SILK_H - 1, GREEN)
    draw_text(cv, 4, SILK_H - 12, "DIVIDER Y=0", GREEN, 1)
    draw_text(cv, SILK_SPLIT_X + 4, SILK_H - 12, "SPLIT X=294", GREEN, 1)
    draw_text(cv, 90, 20, "SILK 480X180 NATIVE (1BPP)", GRAY, 2)
    cv.save_bmp(path)


def sheet_overview(path):
    cv = Canvas(OV_W, OV_H)

    # Emulator-drawn areas (not assets) in blue.
    for (x, y, w, h) in (OV_SCREEN, OV_SILK):
        cv.rect(x, y, w, h, BLUE)
    draw_text(cv, OV_SCREEN[0] + 6, OV_SCREEN[1] + 6, "PALM SCREEN 480X480", BLUE, 2)
    draw_text(cv, OV_SILK[0] + 90, OV_SILK[1] + 20, "SILK 480X180 (NATIVE)", BLUE, 2)

    # Bars (assets) with their individual boxes.
    for (x, y, w, h) in (OV_TOP, OV_BOTTOM):
        cv.rect(x, y, w, h, BLUE)
    draw_items(cv, TOP_ITEMS, OV_TOP[0], OV_TOP[1])
    draw_items(cv, BOT_ITEMS, OV_BOTTOM[0], OV_BOTTOM[1])

    # Silk cells are already in native (480x180) coordinates: place them 1:1.
    draw_items(cv, SILK_ITEMS, OV_SILK[0], OV_SILK[1])
    cv.hline(OV_SILK[0], OV_SILK[0] + OV_SILK[2] - 1,
             OV_SILK[1] + SILK_DIVIDER_Y, GREEN)
    cv.vline(OV_SILK[0] + SILK_SPLIT_X, OV_SILK[1],
             OV_SILK[1] + OV_SILK[3] - 1, GREEN)

    # Bar/Palm separators (8 px inside each bar, full width).
    cv.hline(0, OV_W - 1, OV_TOP[1] + TOP_SEP_Y, GREEN)
    cv.hline(0, OV_W - 1, OV_TOP[1] + TOP_SEP_Y + 1, GREEN)
    cv.hline(0, OV_W - 1, OV_BOTTOM[1] + BOT_SEP_Y, GREEN)
    cv.hline(0, OV_W - 1, OV_BOTTOM[1] + BOT_SEP_Y + 1, GREEN)

    draw_text(cv, 6, 8, "DRAGONFRUIT-S3 UI LAYOUT (PORTRAIT, 1:1)", BLACK, 2)
    cv.save_bmp(path)


def asset_canvases(outdir):
    """Blank canvases at the exact asset size (no marks at all)."""
    made = []
    for name, w, h, _, _ in TOP_ITEMS + BOT_ITEMS:
        p = os.path.join(outdir, f"asset_{name.lower()}_{w}x{h}.bmp")
        if not os.path.exists(p):
            Canvas(w, h).save_bmp(p)
            made.append(os.path.basename(p))
    p = os.path.join(outdir, "asset_silk_480x180.bmp")
    if not os.path.exists(p):
        Canvas(SILK_W, SILK_H).save_bmp(p)
        made.append(os.path.basename(p))
    return made


def main():
    global FONT
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(root, "assets")
    os.makedirs(out, exist_ok=True)

    FONT = load_font(os.path.join(root, "src", "components", "display", "display.c"))

    sheets = [
        ("00_overview_540x960.bmp", sheet_overview),
        (f"10_top_{TOP_W}x{TOP_H}.bmp", sheet_top),
        (f"20_bottom_{BOT_W}x{BOT_H}.bmp", sheet_bottom),
        ("30_silk_480x180.bmp", sheet_silk),
    ]
    for name, fn in sheets:
        path = os.path.join(out, name)
        fn(path)
        print("wrote", os.path.relpath(path, root))

    for name in asset_canvases(out):
        print("wrote", os.path.relpath(os.path.join(out, name), root))

    print("\nRed  = asset box (draw inside). Blue = emulator output, not an asset.")
    print("Ink = black, paper = white, no grays or anti-aliasing.")


if __name__ == "__main__":
    main()
