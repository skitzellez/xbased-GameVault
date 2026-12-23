#!/usr/bin/env python3
"""make_icon.py OUT_DIR: xbased's icon (xbased.ico, 16-256 px) and logo
(logo.png, a wordmark beside the orb) drawn with Pillow: a glowing green
orb with three tilted orbit rings, as the dashboard draws it (ui.c ui_orb).
make_icon.py --android RES_DIR: Android's adaptive icon's layers (the orb
inside the circle every launcher's mask leaves, over ic_launcher_background)."""
import math
import os
import sys

from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont


def orb(size):
    s = size * 4                      # drawn large, scaled down (antialiasing)
    im = Image.new('RGBA', (s, s), (0, 0, 0, 0))
    c = s / 2
    r = s * 0.30
    # the glow
    glow = Image.new('RGBA', (s, s), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    gd.ellipse((c - r * 1.45, c - r * 1.45, c + r * 1.45, c + r * 1.45), fill=(110, 230, 40, 150))
    glow = glow.filter(ImageFilter.GaussianBlur(s * 0.06))
    im.alpha_composite(glow)
    # the sphere: a radial gradient, its light up and left
    sph = Image.new('RGBA', (s, s), (0, 0, 0, 0))
    px = sph.load()
    lx, ly = c - r * 0.35, c - r * 0.40
    for y in range(int(c - r), int(c + r) + 1):
        for x in range(int(c - r), int(c + r) + 1):
            d = math.hypot(x - c, y - c)
            if d > r:
                continue
            k = math.hypot(x - lx, y - ly) / (r * 1.6)
            k = min(1.0, k)
            edge = max(0.0, (d - r * 0.92) / (r * 0.08))
            g = (1 - k)
            col = (int(30 + 170 * g * g), int(90 + 165 * g), int(10 + 60 * g * g), 255)
            a = int(255 * (1 - edge * 0.6))
            px[x, y] = (col[0], col[1], col[2], a)
    im.alpha_composite(sph)
    # the rings
    rings = Image.new('RGBA', (s, s), (0, 0, 0, 0))
    for i, (rx, ry, rot) in enumerate(((1.42, 0.46, 0.5), (1.55, 0.52, -0.6), (1.30, 0.40, 1.6))):
        ring = Image.new('RGBA', (s, s), (0, 0, 0, 0))
        rd = ImageDraw.Draw(ring)
        w = max(2, int(s * 0.018))
        rd.ellipse((c - r * rx, c - r * ry, c + r * rx, c + r * ry), outline=(215, 255, 130, 230 - i * 40), width=w)
        ring = ring.rotate(math.degrees(rot), resample=Image.BICUBIC, center=(c, c))
        rings.alpha_composite(ring)
    im.alpha_composite(rings)
    return im.resize((size, size), Image.LANCZOS)


# Android's adaptive icon: its layers are 108 dp, of which a launcher's mask
# (a circle, a square, a drop) always leaves the 66 dp circle in the middle;
# the orb's longest ring ends 0.465 of its size from the centre
ANDROID = (('mdpi', 1), ('hdpi', 1.5), ('xhdpi', 2), ('xxhdpi', 3), ('xxxhdpi', 4))
ANDROID_ORB = 66 / 108 / (2 * 0.475)


def mono(size):
    """the one-colour icon (Android 13's themed icons): the orb's edge and rings, alpha only"""
    s = size * 4
    c, r = s / 2, s * 0.30
    a = Image.new('L', (s, s), 0)
    w = max(2, int(s * 0.026))
    ImageDraw.Draw(a).ellipse((c - r, c - r, c + r, c + r), fill=110)
    for rx, ry, rot in ((1.42, 0.46, 0.5), (1.55, 0.52, -0.6), (1.30, 0.40, 1.6)):
        ring = Image.new('L', (s, s), 0)
        ImageDraw.Draw(ring).ellipse((c - r * rx, c - r * ry, c + r * rx, c + r * ry), outline=255, width=w)
        a = ImageChops.lighter(a, ring.rotate(math.degrees(rot), resample=Image.BICUBIC, center=(c, c)))
    im = Image.new('RGBA', (s, s), (255, 255, 255, 0))
    im.putalpha(a)
    return im.resize((size, size), Image.LANCZOS)


def android(res):
    for name, k in ANDROID:
        n = round(108 * k)
        m = round(n * ANDROID_ORB)
        m += (n - m) % 2
        for draw, f in ((orb, 'ic_launcher_foreground.png'), (mono, 'ic_launcher_monochrome.png')):
            layer = Image.new('RGBA', (n, n), (0, 0, 0, 0))
            layer.alpha_composite(draw(m), ((n - m) // 2, (n - m) // 2))
            d = os.path.join(res, 'mipmap-' + name)
            os.makedirs(d, exist_ok=True)
            layer.save(os.path.join(d, f), optimize=True)
    print("Android's icon layers in", res)


def main():
    if len(sys.argv) > 2 and sys.argv[1] == '--android':
        android(sys.argv[2])
        return
    out = sys.argv[1] if len(sys.argv) > 1 else '.'
    os.makedirs(out, exist_ok=True)
    big = orb(256)
    big.save(os.path.join(out, 'icon256.png'))
    big.save(os.path.join(out, 'xbased.ico'), sizes=[(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)])
    # the logo: the orb and the name beside it, on transparency
    font_path = os.path.join(os.path.dirname(__file__), '..', '..', 'native', 'app', 'ui', 'fonts', 'Play-Bold.ttf')
    font = ImageFont.truetype(font_path, 300)
    o = orb(512)
    w = 512 + 40 + int(font.getlength('xbased')) + 40
    logo = Image.new('RGBA', (w, 512), (0, 0, 0, 0))
    logo.alpha_composite(o, (0, 0))
    txt = Image.new('RGBA', logo.size, (0, 0, 0, 0))
    td = ImageDraw.Draw(txt)
    td.text((552, 70), 'xbased', font=font, fill=(150, 255, 60, 255))
    glow = txt.filter(ImageFilter.GaussianBlur(18))
    logo.alpha_composite(glow)
    logo.alpha_composite(txt)
    logo.save(os.path.join(out, 'logo.png'))
    print('icon and logo in', out)


if __name__ == '__main__':
    main()
