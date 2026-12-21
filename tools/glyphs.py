#!/usr/bin/env python3
"""Print src/font.h: the axis digits, rendered from a real font so they're smooth.

usage: tools/glyphs.py [font.ttf]   (needs Pillow; only to remake font.h)
One hex digit per pixel is its coverage, 0 to f.
"""
import sys
from PIL import Image, ImageDraw, ImageFont

PATH = sys.argv[1] if len(sys.argv) > 1 else "/usr/share/fonts/TTF/JetBrainsMonoNerdFont-Regular.ttf"
CHARS = "0123456789.-:"
SIZES = (12, 24)               # px: normal screens, HiDPI

print("/* The price axis digits, from JetBrains Mono (Copyright 2020 The JetBrains Mono Project Authors,")
print(" * SIL Open Font License 1.1). Made by tools/glyphs.py: one hex digit a pixel, its coverage. */")
print("#pragma once\n")
print(f'#define FONT_CHARS "{CHARS}"\n')
print("struct font { int w, h; const char *g[%d]; };\n" % len(CHARS))
print("static const struct font FONTS[%d] = {" % len(SIZES))
for size in SIZES:
    font = ImageFont.truetype(PATH, size)
    w = round(font.getlength("0"))
    top = int(min(font.getbbox(c)[1] for c in CHARS))      # tallest ink, so every glyph lines up
    bottom = int(max(font.getbbox(c)[3] for c in CHARS))
    h = bottom - top
    print("    { %d, %d, {" % (w, h))
    for c in CHARS:
        img = Image.new("L", (w, h), 0)
        ImageDraw.Draw(img).text((0, -top), c, font=font, fill=255)
        data = img.tobytes()
        rows = "".join("%x" % (v * 15 // 255) for v in data)
        print(f'        "{rows}", /* {c} */')
    print("    } },")
print("};")
