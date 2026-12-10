#!/usr/bin/env python3
"""make_vortex.py OUT.png: the banner's background glow, our own art in the
way GabeSud0/pokeplatinum-3ds makes its portal (value-noise turbulence
twisted into spiral arms around the middle, a bright heart, an edge that
fades to transparent so the HOME Menu theme shows around it), but black and
white: the left half white with a warm (Reshiram) glow, the right half deep
black-blue with an electric (Zekrom) glow, a bright seam winding between.
Pillow only (no numpy): a 256x128 render, saved at 128x64."""
import math, random, sys
from PIL import Image

out = sys.argv[1]
W, H = 256, 128

def grid(cells, seed):
    r = random.Random(seed)
    return [[r.random() for _ in range(cells + 1)] for _ in range(cells + 1)]

GRIDS = [(c, grid(c, s)) for c, s in ((6, 1), (12, 2), (24, 3), (48, 4))]

def value_noise(g, cells, x, y):
    fx, fy = x / W * cells, y / H * cells
    ix, iy = int(fx), int(fy)
    tx, ty = fx - ix, fy - iy
    tx, ty = tx * tx * (3 - 2 * tx), ty * ty * (3 - 2 * ty)
    a, b = g[iy % cells][ix % cells], g[iy % cells][(ix + 1) % cells]
    c, d = g[(iy + 1) % cells][ix % cells], g[(iy + 1) % cells][(ix + 1) % cells]
    return (a * (1 - tx) + b * tx) * (1 - ty) + (c * (1 - tx) + d * tx) * ty

def lerp(a, b, t):
    return [a[i] + (b[i] - a[i]) * t for i in range(3)]

tb = [[sum(value_noise(g, c, x, y) / (i + 1) for i, (c, g) in enumerate(GRIDS)) for x in range(W)] for y in range(H)]
mx = max(max(r) for r in tb)
img = Image.new("RGBA", (W, H))
px = img.load()
for y in range(H):
    for x in range(W):
        t = tb[y][x] / mx
        ex, ey = (x - W / 2) / (W / 2), (y - H / 2) / (H / 2)
        r = math.hypot(ex, ey) + 1e-6
        a = math.atan2(ey, ex)
        sw = a + 3.0 * math.exp(-r * 1.8)                      # the twist, strongest in the middle
        arms = (0.5 + 0.5 * math.sin(4 * sw + 6 * t + 7 * r)) ** 1.6   # (sharper arms)
        # which side: the swirl's own angle, so the black and the white wind into each other
        side = 0.5 + 0.5 * math.tanh(3.2 * math.cos(sw + 0.6 * t))  # 1 white, 0 black
        white = lerp([0.62, 0.64, 0.74], [1.0, 1.0, 1.0], arms * (0.6 + 0.4 * t))
        white = lerp(white, [1.0, 0.5, 0.18], 0.4 * (1 - arms) * (1 - 0.7 * r))   # warm
        black = lerp([0.0, 0.01, 0.05], [0.08, 0.18, 0.62], arms * (0.6 + 0.4 * t))
        black = lerp(black, [0.25, 0.75, 1.0], 0.8 * arms * math.exp(-((r - 0.5) / 0.22) ** 2))  # electric
        c = lerp(black, white, side)
        seam = math.exp(-((side - 0.5) / 0.12) ** 2)
        c = lerp(c, [0.95, 0.95, 1.0], 0.55 * seam * (1 - r * 0.6))
        glow = math.exp(-(r / 0.24) ** 2)                     # the bright heart
        c = lerp(c, [1.0, 1.0, 1.0], 0.85 * glow)
        alpha = min(1.0, max(0.0, 1.0 - (r - 0.62) / 0.38)) ** 1.3
        alpha *= min(1.0, max(0.0, 0.75 + 0.25 * t))
        px[x, y] = tuple(int(255 * min(1.0, max(0.0, v))) for v in c) + (int(255 * alpha),)
img.resize((128, 64), Image.LANCZOS).save(out)
img.save(out.replace(".png", "_big.png"))
print("wrote", out)
