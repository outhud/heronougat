#!/usr/bin/env python3
"""splash.py OUT.rgb565 [OUT.png] : HeroNougat's boot logo (owner 2026-12-02), 320x480 RGB565 little-endian, the
format of the display's fbdev (hero-mddidrmfb: 16 bpp, stride 640). init.hero.rc writes it to /dev/graphics/fb0 at
post-fs-data, once the display driver is loaded; SurfaceFlinger replaces it when it starts. Nothing runs meanwhile.
Drawn here with Pillow and Noto Sans (SIL OFL): a nougat bar (two chocolate layers, cream with nut pieces), the name
and a subtitle. No Android robot, no HTC marks."""
import random, struct, sys
from PIL import Image, ImageDraw, ImageFont

W, H = 320, 480
S = 3                                                   # drawn at 3x, then scaled down (smooth edges)
FONT = '/usr/share/fonts/truetype/noto/NotoSans-%s.ttf'
img = Image.new('RGB', (W * S, H * S))
d = ImageDraw.Draw(img)
for y in range(H * S):                                 # warm dark background, slightly lighter at the middle
    t = 1 - abs(y / S - H * 0.42) / (H * 0.6)
    d.line([(0, y), (W * S, y)], fill=(int(22 + 16 * t), int(16 + 11 * t), int(12 + 7 * t)))
bx, by, bw, bh = 90 * S, 120 * S, 140 * S, 96 * S                      # the nougat bar
choc, cream = (92, 58, 34), (240, 228, 205)
d.rounded_rectangle([bx, by, bx + bw, by + bh], radius=14 * S, fill=choc)
d.rectangle([bx, by + 22 * S, bx + bw, by + bh - 22 * S], fill=cream)
rnd = random.Random(7)                                  # fixed: the same logo every build
for _ in range(16):
    x, y = rnd.randint(bx + 8 * S, bx + bw - 14 * S), rnd.randint(by + 26 * S, by + bh - 32 * S)
    r = rnd.randint(3, 5) * S
    d.ellipse([x, y, x + 2 * r, y + int(1.4 * r)], fill=rnd.choice([(201, 141, 74), (143, 181, 106), (176, 116, 62)]))
d.rounded_rectangle([bx + 6 * S, by + 5 * S, bx + bw - 6 * S, by + 12 * S], radius=3 * S, fill=(118, 78, 48))   # a highlight on top
def centred(text, y, font, fill):
    w = d.textlength(text, font=font)
    d.text(((W * S - w) / 2, y * S), text, font=font, fill=fill)
centred('HeroNougat', 250, ImageFont.truetype(FONT % 'Bold', 38 * S), cream)
centred('Android 7.1 for the HTC Hero', 304, ImageFont.truetype(FONT % 'Light', 15 * S), (191, 174, 150))
centred('starting...', 430, ImageFont.truetype(FONT % 'Regular', 13 * S), (140, 124, 104))
img = img.resize((W, H), Image.LANCZOS)
raw = bytearray()
for r, g, b in img.getdata():
    raw += struct.pack('<H', (r >> 3) << 11 | (g >> 2) << 5 | b >> 3)
open(sys.argv[1], 'wb').write(raw)
if len(sys.argv) > 2:
    img.save(sys.argv[2])
print('splash: %s (%d bytes)' % (sys.argv[1], len(raw)))
