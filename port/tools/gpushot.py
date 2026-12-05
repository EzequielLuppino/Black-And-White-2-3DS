#!/usr/bin/env python3
"""The screens as the console's GPU drew them (GET /gpushot.raw from the
game's network console, a PORT_NET build) as PNGs: the upper screen 400 x 240
and the lower 320 x 240.

usage: gpushot.py OUT_PREFIX   (writes OUT_PREFIX-top.png, OUT_PREFIX-bottom.png)
CONSOLE / CONSOLE_PORT as for console.sh."""
import os
import struct
import sys
import urllib.request

from PIL import Image

host = os.environ['CONSOLE']
port = os.environ.get('CONSOLE_PORT', '8080')
data = urllib.request.urlopen('http://%s:%s/%s' % (host, port, os.environ.get('SHOT', 'gpushot.raw')), timeout=30).read()


def picture(raw, width):
    # (the framebuffer's layout: a column of 240 pixels a screen x, bottom to top)
    px = struct.unpack('<%dH' % (width * 240), raw)
    im = Image.new('RGB', (width, 240))
    im.putdata([(((c >> 11) & 31) * 255 // 31, ((c >> 5) & 63) * 255 // 63, (c & 31) * 255 // 31)
                for y in range(240) for x in range(width) for c in (px[x * 240 + (239 - y)],)])
    return im


picture(data[:400 * 240 * 2], 400).save(sys.argv[1] + '-top.png')
picture(data[400 * 240 * 2:], 320).save(sys.argv[1] + '-bottom.png')
print(sys.argv[1] + '-top.png', sys.argv[1] + '-bottom.png')
