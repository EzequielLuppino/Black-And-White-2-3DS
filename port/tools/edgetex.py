#!/usr/bin/env python3
"""GET /edgetex.raw (PORT_EDGE_LINEAR=1): port_gx3d_pica.c's six edge marking
textures (256 x 256 RGBA8, tiled) as PNGs, each channel apart: OUT-NAME-C.png,
memory row 0 at the top (the 3D target's row 0 for the copies).
usage: edgetex.py OUT [file.raw]"""
import os, struct, sys, urllib.request
from PIL import Image
host = os.environ['CONSOLE']; port = os.environ.get('CONSOLE_PORT', '8080')
if len(sys.argv) > 2:
    data = open(sys.argv[2], 'rb').read()
else:
    data = urllib.request.urlopen('http://%s:%s/edgetex.raw' % (host, port), timeout=30).read()
    open(sys.argv[1] + '.raw', 'wb').write(data)
def morton(x, y):
    m = 0
    for i in range(3):
        m |= ((x >> i) & 1) << (2 * i) | ((y >> i) & 1) << (2 * i + 1)
    return m
names = ['did', 'eff', 'col', 'gt', 'lt', 'behind']
for n, name in enumerate(names):
    words = struct.unpack_from('<65536I', data, n * 262144)
    chans = [Image.new('L', (256, 256)) for _ in range(4)]
    px = [c.load() for c in chans]
    for y in range(256):
        for x in range(256):
            w = words[((y >> 3) * 32 + (x >> 3)) * 64 + morton(x & 7, y & 7)]
            for c, shift in enumerate((24, 16, 8, 0)):
                px[c][x, y] = (w >> shift) & 255
    for c, ch in enumerate('RGBA'):
        chans[c].save('%s-%s-%s.png' % (sys.argv[1], name, ch))
print('ok')
