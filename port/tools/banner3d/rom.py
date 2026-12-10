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
