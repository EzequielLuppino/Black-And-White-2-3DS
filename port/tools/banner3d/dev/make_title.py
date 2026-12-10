#!/usr/bin/env python3
"""make_title.py FONT.ttf OUT.png [PREVIEW.png]: the banner's title, 'BLACK &
WHITE 2', in a logo style: BLACK dark with a white edge, WHITE chrome with a
dark edge, '&' and '2' electric blue, thick outlines and a drop shadow. Drawn
at 4x and reduced to 256x64 (the texture is drawn 1 texel per screen
pixel), then Floyd-Steinberg dithered to the 3DS's RGBA4 levels so its
gradients don't band (as GabeSud0/pokeplatinum-3ds prepares its logo).
Pillow only."""
import sys
from PIL import Image, ImageDraw, ImageFont

font_path, out = sys.argv[1], sys.argv[2]
preview = sys.argv[3] if len(sys.argv) > 3 else None
S = 4                       # drawn at 4x
TW, TH = 256, 64

def grad(w, h, stops):
    g = Image.new("RGBA", (w, h))
    px = g.load()
    for y in range(h):
        t = y / max(1, h - 1)
        c = stops[-1][1]
        for k in range(len(stops) - 1):
            t0, c0 = stops[k]; t1, c1 = stops[k + 1]
            if t <= t1:
                u = (t - t0) / (t1 - t0) if t1 > t0 else 0
                c = tuple(int(c0[i] + (c1[i] - c0[i]) * u) for i in range(3))
                break
        for x in range(w):
            px[x, y] = c + (255,)
    return g

CHROME = [(0, (255, 255, 255)), (0.45, (200, 205, 220)), (0.5, (120, 128, 150)), (0.75, (215, 220, 235)), (1, (160, 165, 185))]
DARK = [(0, (90, 95, 115)), (0.45, (40, 42, 55)), (0.5, (10, 10, 16)), (1, (50, 52, 70))]
BLUE = [(0, (210, 240, 255)), (0.45, (60, 170, 255)), (0.55, (20, 90, 220)), (1, (80, 180, 255))]

W, H = TW * S, TH * S
size = 46 * S * TW // 256 * 256 // 390      # (fits the four words in 256 px)
words = [("BLACK", DARK, (255, 255, 255), 1.0), ("&", BLUE, (16, 24, 48), 0.7),
         ("WHITE", CHROME, (20, 22, 34), 1.0), ("2", BLUE, (16, 24, 48), 1.35)]

def layout(size):
    d = ImageDraw.Draw(Image.new("L", (1, 1)))
    total, boxes = 0, []
    for text, _, _, k in words:
        f = ImageFont.truetype(font_path, int(size * k))
        b = d.textbbox((0, 0), text, font=f, stroke_width=5 * S // 2)
        boxes.append((f, b))
        total += b[2] - b[0] - S
    return total, boxes

# the biggest size that fits 248 px wide and 60 px high
size = 200
while True:
    total, boxes = layout(size)
    tallest = max(b[3] - b[1] for _, b in boxes)
    if total <= (TW - 8) * S and tallest <= (TH - 4) * S:
        break
    size -= 2

img = Image.new("RGBA", (W, H), (0, 0, 0, 0))
x = (W - total) // 2
for (text, stops, edge, k), (f, b) in zip(words, boxes):
    w, h = b[2] - b[0], b[3] - b[1]
    y = (H - h) // 2 - b[1]
    layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    d.text((x + 3 * S // 2, y + 2 * S), text, font=f, fill=(0, 0, 0, 140), stroke_width=3 * S, stroke_fill=(0, 0, 0, 140))
    d.text((x, y), text, font=f, fill=edge + (255,), stroke_width=5 * S // 2, stroke_fill=edge + (255,))
    inner = Image.new("L", (W, H), 0)
    ImageDraw.Draw(inner).text((x, y), text, font=f, fill=255, stroke_width=S, stroke_fill=255)
    rim = Image.new("RGBA", (W, H), (255, 255, 255, 255) if stops is DARK else (40, 44, 60, 255))
    layer.paste(rim, (0, 0), inner)
    m = Image.new("L", (W, H), 0)
    ImageDraw.Draw(m).text((x, y), text, font=f, fill=255)
    g = grad(W, H, [(t, c) for t, c in stops])
    # the gradient over the letters' own height, not the whole picture's
    g = grad(w, h, stops)
    gl = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    gl.paste(g, (x + b[0], y + b[1]))
    layer.paste(gl, (0, 0), m)
    img = Image.alpha_composite(img, layer)
    x += w - S

small = img.resize((TW, TH), Image.LANCZOS)
if preview:
    bg = Image.new("RGBA", (TW, TH), (88, 92, 108, 255))
    Image.alpha_composite(bg, small).resize((TW * 3, TH * 3), Image.NEAREST).save(preview)

# Floyd-Steinberg to RGBA4, on premultiplied colour
px = list(small.getdata())
r = [[p[0] * p[3] / 255.0 for p in px], [p[1] * p[3] / 255.0 for p in px], [p[2] * p[3] / 255.0 for p in px]]
a = [round(p[3] / 17) * 17 for p in px]
for ch in r:
    for y in range(TH):
        for xx in range(TW):
            i = y * TW + xx
            old = ch[i]; new = max(0, min(255, round(old / 17) * 17)); ch[i] = new; e = old - new
            if xx + 1 < TW: ch[i + 1] += e * 7 / 16
            if y + 1 < TH:
                if xx > 0: ch[i + TW - 1] += e * 3 / 16
                ch[i + TW] += e * 5 / 16
                if xx + 1 < TW: ch[i + TW + 1] += e / 16
outpx = []
for i in range(TW * TH):
    al = a[i]
    if al == 0:
        outpx.append((0, 0, 0, 0)); continue
    outpx.append(tuple(max(0, min(255, int(round(r[c][i] * 255 / al)))) for c in range(3)) + (al,))
res = Image.new("RGBA", (TW, TH))
res.putdata(outpx)
res.save(out)
print("wrote", out, "font size", size // S)
