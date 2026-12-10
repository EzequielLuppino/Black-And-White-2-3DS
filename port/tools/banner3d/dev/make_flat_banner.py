#!/usr/bin/env python3
"""Remake port/game/cia/banner.png, the flat banner of the public .cia (no
game data): the vortex with the title over it, 256 x 128. Needs Pillow.

    python3 port/tools/banner3d/dev/make_flat_banner.py VORTEX_BIG.png TITLE.png OUT.png
(VORTEX_BIG.png: make_vortex.py's 256 x 128 render, art/vortex_big.png)"""
import sys
from PIL import Image

v = Image.open(sys.argv[1]).convert("RGBA").resize((256, 128), Image.LANCZOS)
t = Image.open(sys.argv[2]).convert("RGBA")
out = Image.new("RGBA", (256, 128), (0, 0, 0, 0))
out.alpha_composite(v, (0, -8))
out.alpha_composite(t, (0, 66))
out.save(sys.argv[3])
