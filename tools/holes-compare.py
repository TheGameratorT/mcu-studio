#!/usr/bin/env python3
"""Before/after strips for known-hole repairs: crops the MCU rows around a hole from several renderings of one photo
and stacks them (labelled) into one PNG. usage: holes-compare.py OUT.png MCU_INDEX MCUS_X MCU_SIZE FILE[=label] ..."""
import sys
from PIL import Image, ImageDraw, ImageFile

ImageFile.LOAD_TRUNCATED_IMAGES = True  # the damaged inputs end early

out, mcu, mx, size = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
row = mcu // mx
strips = []
for arg in sys.argv[5:]:
    path, _, label = arg.partition('=')
    im = Image.open(path).convert('RGB')
    top, bot = max(0, (row - 6) * size), min(im.height, (row + 10) * size)
    s = im.crop((0, top, im.width, bot))
    s = s.resize((1600, max(1, s.height * 1600 // s.width)))
    d = ImageDraw.Draw(s)
    d.rectangle((0, 0, 8 * len(label or path) + 10, 16), fill=(0, 0, 0))
    d.text((4, 2), label or path, fill=(255, 255, 0))
    strips.append(s)
w = max(s.width for s in strips)
res = Image.new('RGB', (w, sum(s.height for s in strips) + 4 * len(strips)), (255, 0, 255))
y = 0
for s in strips:
    res.paste(s, (0, y)); y += s.height + 4
res.save(out)
print(out, res.size)
