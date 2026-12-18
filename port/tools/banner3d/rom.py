"""Black 2 / White 2 ROMs: which game a ROM is, and files of its NitroFS and
members of its Nitro archives (NARC). Standard library only."""
import struct

# (game code in the ROM header at 0x0C, without the region letter)
GAMES = {b"IRE": "black2", b"IRD": "white2"}


def game(rom):
    """'black2' or 'white2' from the ROM's header, or None."""
    return GAMES.get(bytes(rom[0x0C:0x0F]))


def file(rom, path):
    """The bytes of the NitroFS file at path (like 'a/1/5/8')."""
    fnt_off, fnt_size, fat_off, _ = struct.unpack_from("<IIII", rom, 0x40)
    fnt = rom[fnt_off:fnt_off + fnt_size]

    def lookup(dir_id, name):
        sub_off, first_id = struct.unpack_from("<IH", fnt, (dir_id & 0xFFF) * 8)
        p, fid = sub_off, first_id
        while True:
            t = fnt[p]
            p += 1
            if t == 0:
                return None
            n = t & 0x7F
            nm = bytes(fnt[p:p + n]).decode("latin1")
            p += n
            if t & 0x80:
                sub = struct.unpack_from("<H", fnt, p)[0]
                p += 2
                if nm == name:
                    return "dir", sub
            else:
                if nm == name:
                    return "file", fid
                fid += 1

    cur = 0xF000
    parts = path.split("/")
    for k, part in enumerate(parts):
        found = lookup(cur, part)
        if found is None:
            raise ValueError(f"{path} isn't in this ROM")
        kind, value = found
        if k == len(parts) - 1:
            if kind != "file":
                raise ValueError(f"{path} is a folder")
            start, end = struct.unpack_from("<II", rom, fat_off + value * 8)
            return bytes(rom[start:end])
        cur = value


def narc_member(narc, index):
    """Member index of a NARC archive."""
    if narc[:4] != b"NARC":
        raise ValueError("not a NARC archive")
    p = struct.unpack_from("<H", narc, 0xC)[0]
    btaf_size, count = struct.unpack_from("<IH", narc, p + 4)
    if index >= count:
        raise ValueError(f"the archive has {count} members, not {index + 1}")
    start, end = struct.unpack_from("<II", narc, p + 12 + index * 8)
    p += btaf_size
    p += struct.unpack_from("<I", narc, p + 4)[0]          # BTNF
    base = p + 8                                           # GMIF's data
    return narc[base + start:base + end]


def sdat(rom):
    """The ROM's sound archive (SDAT): the NitroFS file that starts with it."""
    fat_off, fat_size = struct.unpack_from("<II", rom, 0x48)
    for k in range(fat_size // 8):
        start, end = struct.unpack_from("<II", rom, fat_off + k * 8)
        if rom[start:start + 4] == b"SDAT" and end - start > 0x40:
            return bytes(rom[start:end])
    raise ValueError("this ROM has no sound archive")


def sdat_wave(sdat_bytes, wave_arc):
    """(rate, samples) of the first wave of the SDAT's wave archive wave_arc,
    an 8-bit PCM one (a Pokemon's cry), the samples signed."""
    info, _, fat, _ = struct.unpack_from("<IIII", sdat_bytes, 0x18)
    record = info + struct.unpack_from("<I", sdat_bytes, info + 8 + 3 * 4)[0]   # WAVEARC
    count = struct.unpack_from("<I", sdat_bytes, record)[0]
    if wave_arc >= count:
        raise ValueError(f"the sound archive has {count} wave archives, not {wave_arc + 1}")
    entry = struct.unpack_from("<I", sdat_bytes, record + 4 + wave_arc * 4)[0]
    file_id = struct.unpack_from("<I", sdat_bytes, info + entry)[0] & 0xFFFFFF
    start, size = struct.unpack_from("<II", sdat_bytes, fat + 12 + file_id * 16)
    swar = sdat_bytes[start:start + size]
    if swar[:4] != b"SWAR":
        raise ValueError(f"wave archive {wave_arc} isn't a SWAR")
    wave = struct.unpack_from("<I", swar, 0x3C)[0]
    fmt, _, rate = struct.unpack_from("<BBH", swar, wave)
    if fmt != 0:
        raise ValueError(f"wave archive {wave_arc}'s wave isn't 8-bit PCM")
    return rate, [b - 256 if b > 127 else b for b in swar[wave + 12:]]
