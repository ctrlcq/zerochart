#!/usr/bin/env python3
"""Print src/font.h: the axis digits and the letters the box by the mouse needs, rendered from
a real font so they're smooth.

usage: tools/glyphs.py [font.ttf]   (needs Pillow; only to remake font.h)
One hex digit per pixel is its coverage, 0 to f.
"""
import sys
from PIL import Image, ImageDraw, ImageFont

PATH = sys.argv[1] if len(sys.argv) > 1 else "/usr/share/fonts/TTF/JetBrainsMonoNerdFont-Regular.ttf"
DIGITS = "0123456789.-:"
CHARS = DIGITS + ",+abdeghiklmostu"
SIZES = (12, 24)               # px: normal screens, HiDPI

print("/* Digits and some letters, from JetBrains Mono (Copyright 2020 The JetBrains Mono Project Authors,")
print(" * SIL Open Font License 1.1). Made by tools/glyphs.py: one hex digit a pixel, its coverage. */")
print("#pragma once\n")
print(f'#define FONT_CHARS "{CHARS}"\n')
print("/* h: how tall a digit is. A glyph starts `up` rows above that and stops after its last bit of ink. */")
print("struct font { int w, h, up; const char *g[%d]; };\n" % len(CHARS))
print("static const struct font FONTS[%d] = {" % len(SIZES))
for size in SIZES:
    font = ImageFont.truetype(PATH, size)
    w = round(font.getlength("0"))
    ink = lambda chars: (int(min(font.getbbox(c)[1] for c in chars)), int(max(font.getbbox(c)[3] for c in chars)))
    (d0, d1), (top, bottom) = ink(DIGITS), ink(CHARS)      # the same rows for every glyph, so they line up
    print("    { %d, %d, %d, {" % (w, d1 - d0, d0 - top))
    for c in CHARS:
        img = Image.new("L", (w, bottom - top), 0)
        ImageDraw.Draw(img).text((0, -top), c, font=font, fill=255)
        data = img.tobytes()
        rows = "".join("%x" % (v * 15 // 255) for v in data).rstrip("0")
        print(f'        "{rows}", /* {c} */')
    print("    } },")
print("};")
