#!/usr/bin/env python3
"""Draws crx2mlv.ico (film frame with an RGGB Bayer patch, arrow to a plain frame). Run once; the .ico is committed."""
import os
from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))


def draw(n):
    s = 4 * n                                     # supersample
    im = Image.new('RGBA', (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    r = s * 0.18
    d.rounded_rectangle([s * 0.04, s * 0.04, s * 0.96, s * 0.96], r, fill=(28, 32, 40, 255))
    # film strip: perforations top and bottom
    for i in range(5):
        x = s * (0.14 + i * 0.165)
        d.rounded_rectangle([x, s * 0.11, x + s * 0.09, s * 0.19], s * 0.02, fill=(90, 98, 112, 255))
        d.rounded_rectangle([x, s * 0.81, x + s * 0.09, s * 0.89], s * 0.02, fill=(90, 98, 112, 255))
    # Bayer 2x2 on the left (compressed raw), solid frame on the right (decoded)
    c = [(214, 64, 64), (70, 186, 92), (70, 186, 92), (64, 112, 224)]
    x0, y0, q = s * 0.12, s * 0.30, s * 0.20
    for k in range(4):
        x, y = x0 + (k % 2) * q, y0 + (k // 2) * q
        d.rectangle([x, y, x + q - s * 0.015, y + q - s * 0.015], fill=c[k] + (255,))
    # arrow
    ay = s * 0.50
    d.polygon([(s * 0.555, ay - s * 0.09), (s * 0.66, ay), (s * 0.555, ay + s * 0.09)], fill=(240, 240, 240, 255))
    d.rectangle([s * 0.53, ay - s * 0.03, s * 0.58, ay + s * 0.03], fill=(240, 240, 240, 255))
    d.rounded_rectangle([s * 0.69, s * 0.30, s * 0.89, s * 0.70], s * 0.03, fill=(236, 186, 90, 255))
    return im.resize((n, n), Image.LANCZOS)


big = draw(256)
big.save(os.path.join(HERE, 'crx2mlv.ico'), sizes=[(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)],
         append_images=[draw(k) for k in (16, 24, 32, 48, 64, 128)])
big.save(os.path.join(HERE, 'crx2mlv-icon.png'))
print('wrote crx2mlv.ico')
