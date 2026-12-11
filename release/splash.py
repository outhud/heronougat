#!/usr/bin/env python3
"""splash.py OUT.rgb565 [OUT.png] : HeroNougat's boot logo (owner 2026-12-11, design "D3"), 320x480 RGB565
little-endian, the format of the display's fbdev (hero-mddidrmfb: 16 bpp, stride 640). init.hero.rc writes it to
/dev/graphics/fb0 at post-fs-data; the composer keeps it until the first window. Material style (2016): blue-grey 900
field, a teal disc holding a nougat slice with a long shadow, the name and "Android 7.1 for the HTC Hero" in Roboto
(Apache 2.0). Drawn at 4x, scaled down, then 4x4 Bayer ordered dither to RGB565 (no gradient banding). No Android
robot, no HTC logo (the name only, as text). Deterministic: the same bytes every build."""
import random, sys
import numpy as np
from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

W, H, S = 320, 480, 4
FONT = '/usr/share/fonts/truetype/roboto/hinted/Roboto-%s.ttf'

def font(style, px): return ImageFont.truetype(FONT % style, int(px * S))
def P(*v): return [int(round(x * S)) for x in v]
def layer(): return Image.new('RGBA', (W * S, H * S), (0, 0, 0, 0))

def background(top, bottom):
    y = np.linspace(0, 1, H * S)[:, None, None]
    a = np.array(top, float) * (1 - y) + np.array(bottom, float) * y
    a = np.broadcast_to(a, (H * S, W * S, 3))
    return Image.fromarray(np.clip(a, 0, 255).astype(np.uint8), 'RGB').convert('RGBA')

def drop_shadow(img, shape, off, blur, alpha):
    sh = layer(); sh.putalpha(shape.split()[3].point(lambda v: v * alpha // 255))
    img.alpha_composite(sh.filter(ImageFilter.GaussianBlur(blur * S)), (off[0] * S, off[1] * S))

def long_shadow(img, shape, length=260, alpha=60, step=2):
    """Material long shadow: the shape's alpha dragged down-right at 45 degrees."""
    a = shape.split()[3]; acc = Image.new('L', a.size, 0)
    for i in range(0, length, step):
        moved = Image.new('L', a.size, 0); moved.paste(a, (i * S, i * S)); acc = ImageChops.lighter(acc, moved)
    sh = layer(); sh.putalpha(acc.point(lambda v: v * alpha // 255)); img.alpha_composite(sh)

def centred(d, text, y, f, fill):
    d.text(((W * S - d.textlength(text, font=f)) / 2, y * S), text, font=f, fill=fill)

img = background((38, 50, 56), (28, 37, 41))                      # Material blue-grey 900
cx, cy, R = 160, 178, 74
disc = layer(); ImageDraw.Draw(disc).ellipse(P(cx - R, cy - R, cx + R, cy + R), fill=(0, 150, 136))   # teal 500
long_shadow(img, disc)
drop_shadow(img, disc, (0, 4), 4, 90); img.alpha_composite(disc)
bar = layer(); d = ImageDraw.Draw(bar)                              # the nougat slice, tilted
w, h = R * 1.3, R * 0.78; x0, y0 = cx - w / 2, cy - h / 2
d.rounded_rectangle(P(x0, y0, x0 + w, y0 + h), radius=6 * S, fill=(121, 85, 72))                  # brown 500
d.rectangle(P(x0, y0 + h * 0.26, x0 + w, y0 + h * 0.74), fill=(255, 236, 179))                    # amber 100
rnd = random.Random(11)
for _ in range(12):
    nx, ny = rnd.uniform(x0 + 4, x0 + w - 12), rnd.uniform(y0 + h * 0.3, y0 + h * 0.7 - 6)
    rr = rnd.uniform(2.4, 3.8)
    d.ellipse(P(nx, ny, nx + 2 * rr, ny + 1.4 * rr), fill=rnd.choice([(139, 195, 74), (255, 167, 38), (161, 136, 127)]))
img.alpha_composite(bar.rotate(-12, resample=Image.BICUBIC, center=(cx * S, cy * S)))
d = ImageDraw.Draw(img)
centred(d, 'HeroNougat', 284, font('Medium', 32), (236, 239, 241))
centred(d, 'Android 7.1 for the', 330, font('Regular', 13), (144, 164, 174))
f1, f2 = font('Medium', 20), font('Light', 20)                     # "HTC Hero": HTC in the Hero-era green
w1, w2 = d.textlength('HTC', font=f1), d.textlength(' Hero', font=f2)
x = (W * S - w1 - w2) / 2
d.text((x, 352 * S), 'HTC', font=f1, fill=(140, 199, 81)); d.text((x + w1, 352 * S), ' Hero', font=f2, fill=(236, 239, 241))
centred(d, 'starting · this takes a few minutes', 448, font('Regular', 11), (120, 144, 156))

a = np.asarray(img.convert('RGB').resize((W, H), Image.LANCZOS), float)
bayer = np.array([[0, 8, 2, 10], [12, 4, 14, 6], [3, 11, 1, 9], [15, 7, 13, 5]], float) / 16 - 0.5
t = np.tile(bayer, (H // 4, W // 4))
r = np.clip(np.round(a[..., 0] / 255 * 31 + t), 0, 31).astype(np.uint16)
g = np.clip(np.round(a[..., 1] / 255 * 63 + t), 0, 63).astype(np.uint16)
b = np.clip(np.round(a[..., 2] / 255 * 31 + t), 0, 31).astype(np.uint16)
raw = ((r << 11) | (g << 5) | b).astype('<u2').tobytes()
open(sys.argv[1], 'wb').write(raw)
if len(sys.argv) > 2:                                              # the preview is decoded from the panel's bytes
    rgb = np.stack([(r * 255 + 15) // 31, (g * 255 + 31) // 63, (b * 255 + 15) // 31], -1).astype(np.uint8)
    Image.fromarray(rgb, 'RGB').save(sys.argv[2])
print('splash: %s (%d bytes)' % (sys.argv[1], len(raw)))
