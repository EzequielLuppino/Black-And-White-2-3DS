"""A HOME Menu banner file (.bnr, a CBMD) from a CGFX and a sound, in plain
Python, as bannertool's makebanner -ci lays it out: the CBMD header, the CGFX
LZ11-compressed at 0x88, then the sound as a BCWAV (16-bit PCM, mono or stereo).

    bnr.banner(cgfx_bytes, samples=None, rate=22050, channels=1) -> bytes
    (samples: 16-bit samples, each channel's in turn; None: a second of silence, as the port's
    build_cia.sh gives bannertool)"""
import struct


def lz11(data):
    """LZ11 compression (the 3DS's 0x11 format): a greedy match finder over
    a 4 KB window, with a hash chain on 3-byte prefixes."""
    n = len(data)
    if n >= 1 << 24:
        out = bytearray(b"\x11\0\0\0" + struct.pack("<I", n))
    else:
        out = bytearray(struct.pack("<I", 0x11 | (n << 8)))
    heads, prev = {}, [-1] * n
    i = 0

    def insert(p):
        if p + 3 <= n:
            key = data[p:p + 3]
            prev[p] = heads.get(key, -1)
            heads[key] = p

    while i < n:
        flag_at = len(out)
        out.append(0)
        flags = 0
        for bit in range(8):
            if i >= n:
                break
            best_len, best_dist = 0, 0
            if i + 3 <= n:
                cand = heads.get(data[i:i + 3], -1)
                tries = 0
                while cand >= 0 and i - cand <= 0x1000 and tries < 64:
                    length = 3
                    limit = min(n - i, 0x10110)
                    while length < limit and data[cand + length] == data[i + length]:
                        length += 1
                    if length > best_len:
                        best_len, best_dist = length, i - cand
                        if length == limit:
                            break
                    cand = prev[cand]
                    tries += 1
            if best_len >= 3:
                flags |= 0x80 >> bit
                d = best_dist - 1
                if best_len <= 0x10:
                    out += bytes((((best_len - 1) << 4) | (d >> 8), d & 0xFF))
                elif best_len <= 0x110:
                    l = best_len - 0x11
                    out += bytes((l >> 4, ((l & 0xF) << 4) | (d >> 8), d & 0xFF))
                else:
                    l = best_len - 0x111
                    out += bytes((0x10 | (l >> 12), (l >> 4) & 0xFF, ((l & 0xF) << 4) | (d >> 8), d & 0xFF))
                for p in range(i, i + best_len):
                    insert(p)
                i += best_len
            else:
                out.append(data[i])
                insert(i)
                i += 1
        out[flag_at] = flags
    while len(out) % 4:
        out.append(0)
    return bytes(out)


def bcwav(samples, rate, channels=1):
    """A 16-bit PCM BCWAV of samples (each channel's in turn when stereo,
    as bannertool's makecwav keeps them), laid out as bannertool's."""
    n = len(samples) // channels
    pcm = struct.pack("<%dh" % len(samples), *samples)
    data_block = b"DATA" + struct.pack("<I", 0x20 + len(pcm)) + bytes(0x18) + pcm
    table = 4 + 8 * channels                                   # the channel infos' table
    info = bytearray(b"INFO" + struct.pack("<I", 0))
    info += struct.pack("<BBH", 1, 0, 0)                       # PCM16, no loop
    info += struct.pack("<IIII", rate, 0, n, 0)               # rate, loop start, loop end, reserved
    info += struct.pack("<I", channels)
    for c in range(channels):                                  # each channel's info, after the table
        info += struct.pack("<HHi", 0x7100, 0, table + 0x14 * c)
    for c in range(channels):                                  # its samples, 0x18 + its place into DATA's data
        info += struct.pack("<HHi", 0x1F00, 0, 0x18 + 2 * n * c)
        info += struct.pack("<HHi", 0, 0, -1)                  # no ADPCM info
        info += struct.pack("<I", 0)
    info += bytes(-len(info) % 0x20)
    info[4:8] = struct.pack("<I", len(info))
    size = 0x40 + len(info) + len(data_block)
    head = bytearray(b"CWAV" + struct.pack("<HHII", 0xFEFF, 0x40, 0x02010000, size))
    head += struct.pack("<HH", 2, 0)
    head += struct.pack("<HHII", 0x7000, 0, 0x40, len(info))
    head += struct.pack("<HHII", 0x7001, 0, 0x40 + len(info), len(data_block))
    head += bytes(0x40 - len(head))
    return bytes(head + info + data_block)


def banner(cgfx, samples=None, rate=22050, channels=1):
    """The .bnr's bytes: the CBMD with the CGFX (for every region) and the sound
    (a mono sound plays as a row of beeps on the HOME Menu: give a sound
    stereo, at 44100 Hz)."""
    if samples is None:
        samples = [0] * rate
    packed = lz11(cgfx)
    cwav_at = 0x88 + len(packed)
    cwav_at = (cwav_at + 0x1F) & ~0x1F
    head = bytearray(b"CBMD" + bytes(4))
    head += struct.pack("<14I", 0x88, *([0] * 13))
    head += bytes(0x84 - len(head))
    head += struct.pack("<I", cwav_at)
    out = head + packed
    out += bytes(cwav_at - len(out))
    return bytes(out + bcwav(samples, rate, channels))


def unlz11(data):
    """LZ11 decompression (to check lz11)."""
    size = data[1] | data[2] << 8 | data[3] << 16
    pos = 4
    if size == 0:
        size = struct.unpack_from("<I", data, 4)[0]
        pos = 8
    out = bytearray()
    while len(out) < size:
        flags = data[pos]
        pos += 1
        for bit in range(8):
            if len(out) >= size:
                break
            if not flags & (0x80 >> bit):
                out.append(data[pos])
                pos += 1
                continue
            b = data[pos]
            ind = b >> 4
            if ind == 0:
                length = ((b & 0xF) << 4 | data[pos + 1] >> 4) + 0x11
                disp = ((data[pos + 1] & 0xF) << 8 | data[pos + 2]) + 1
                pos += 3
            elif ind == 1:
                length = ((b & 0xF) << 12 | data[pos + 1] << 4 | data[pos + 2] >> 4) + 0x111
                disp = ((data[pos + 2] & 0xF) << 8 | data[pos + 3]) + 1
                pos += 4
            else:
                length = ind + 1
                disp = ((b & 0xF) << 8 | data[pos + 1]) + 1
                pos += 2
            for _ in range(length):
                out.append(out[-disp])
    return bytes(out)
