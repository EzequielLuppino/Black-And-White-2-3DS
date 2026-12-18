"""The HOME Menu's icon from the game's own: the 32 x 32 icon the DS shows
for the cartridge (in the ROM's banner), made 48 x 48 and 24 x 24 and put
into the title's SMDH (the ExeFS's "icon"), whose names and settings stay
as they were. Standard library only.

    icon.from_rom(rom) -> (32, 32, rgba)
    icon.scaled(icon32) -> (large 48 x 48 rgba, small 24 x 24 rgba)
    icon.replace_bitmaps(smdh, large, small) -> the SMDH's bytes

The SMDH's icons are RGB565, in 8 x 8 tiles (row by row), each tile's
pixels in Morton (Z) order, as bannertool's makesmdh writes them."""
import struct

SMDH_SIZE = 0x36C0
SMALL_AT, LARGE_AT = 0x2040, 0x24C0


def from_rom(rom):
    """The DS icon (4 bits a pixel, 16 BGR555 colours, colour 0 clear) as
    32 x 32 RGBA, row by row; clear pixels black."""
    banner = struct.unpack_from("<I", rom, 0x68)[0]
    if banner == 0 or banner + 0x240 > len(rom):
        raise ValueError("the ROM has no icon")
    bitmap = rom[banner + 0x20:banner + 0x220]
    palette = struct.unpack_from("<16H", rom, banner + 0x220)
    colours = [((c & 31) * 255 // 31, (c >> 5 & 31) * 255 // 31, (c >> 10 & 31) * 255 // 31) for c in palette]
    colours[0] = (0, 0, 0)
    out = bytearray(32 * 32 * 4)
    for tile in range(16):
        for y in range(8):
            for x in range(8):
                byte = bitmap[tile * 32 + y * 4 + x // 2]
                index = (byte >> (4 * (x & 1))) & 15
                px, py = (tile % 4) * 8 + x, (tile // 4) * 8 + y
                o = (py * 32 + px) * 4
                out[o:o + 4] = bytes(colours[index]) + b"\xff"
    return 32, 32, bytes(out)


def _resize(w, h, rgba, nw, nh):
    """Area-averaged resize (each output pixel the mean of the input area it covers)."""
    out = bytearray(nw * nh * 4)
    for oy in range(nh):
        y0, y1 = oy * h / nh, (oy + 1) * h / nh
        for ox in range(nw):
            x0, x1 = ox * w / nw, (ox + 1) * w / nw
            acc, total = [0.0] * 4, 0.0
            for iy in range(int(y0), min(h, int(y1 + 0.999999))):
                fy = min(y1, iy + 1) - max(y0, iy)
                for ix in range(int(x0), min(w, int(x1 + 0.999999))):
                    f = (min(x1, ix + 1) - max(x0, ix)) * fy
                    if f <= 0:
                        continue
                    o = (iy * w + ix) * 4
                    for c in range(4):
                        acc[c] += rgba[o + c] * f
                    total += f
            o = (oy * nw + ox) * 4
            out[o:o + 4] = bytes(min(255, round(a / total)) for a in acc)
    return bytes(out)


def scaled(icon32):
    """(48 x 48, 24 x 24) RGBA of the 32 x 32 icon: each DS pixel covers 1.5
    pixels of the large icon (area-averaged, so the edges between them are
    softened rather than some pixels doubled), and the small one is the
    large one halved."""
    w, h, rgba = icon32
    large = _resize(w, h, rgba, 48, 48)
    return large, _resize(48, 48, large, 24, 24)


def _morton(x, y):
    return ((x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 | (x & 4) << 2 | (y & 4) << 3)


def bitmap(size, rgba):
    """The SMDH bitmap (RGB565, tiled) of a size x size RGBA icon."""
    out = bytearray(size * size * 2)
    for y in range(size):
        for x in range(size):
            o = (y * size + x) * 4
            r, g, b = rgba[o], rgba[o + 1], rgba[o + 2]
            tile = (y // 8) * (size // 8) + x // 8
            i = tile * 64 + _morton(x & 7, y & 7)
            struct.pack_into("<H", out, i * 2, (r >> 3) << 11 | (g >> 2) << 5 | b >> 3)
    return bytes(out)


def replace_bitmaps(smdh, large, small):
    """The SMDH with its two icons replaced (large: 48 x 48 RGBA, small: 24 x 24)."""
    if smdh[:4] != b"SMDH" or len(smdh) < SMDH_SIZE:
        raise ValueError("the title's icon isn't an SMDH")
    out = bytearray(smdh)
    out[SMALL_AT:SMALL_AT + 24 * 24 * 2] = bitmap(24, small)
    out[LARGE_AT:LARGE_AT + 48 * 48 * 2] = bitmap(48, large)
    return bytes(out)
