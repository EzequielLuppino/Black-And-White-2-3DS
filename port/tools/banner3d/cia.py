"""A CIA with its banner (and icon) replaced (cia.replace_files), in plain Python, for
the port's own CIA (makerom's: one content, an unencrypted NCCH whose ExeFS is
its last region, no RomFS). What changes, and so what is worked out again:
the ExeFS's files and their SHA-256s in the ExeFS header, the ExeFS's size
and its header's hash in the NCCH header, the NCCH's size, the content's size
and SHA-256 in the TMD (and the TMD's hashes over its records), and the CIA
header's content size. The signatures stay makerom's (homebrew CIAs aren't
Nintendo-signed; FBI installs them on a console with Luma3DS)."""
import hashlib
import struct

MEDIA = 0x200


def _align(x, a=64):
    return (x + a - 1) // a * a


def _sig_size(sig_type):
    return {0x10000: 0x200 + 0x3C, 0x10001: 0x100 + 0x3C, 0x10002: 0x3C + 0x40,
            0x10003: 0x200 + 0x3C, 0x10004: 0x100 + 0x3C, 0x10005: 0x3C + 0x40}[sig_type]


def _open(cia):
    """The CIA's parts, and its ExeFS's files as [name, bytes]."""
    cia = bytes(cia)
    hdr, typ, ver, cert, tik, tmd, meta, csize = struct.unpack_from("<IHHIIIIQ", cia, 0)
    tmd_at = _align(hdr) + _align(cert) + _align(tik)
    content_at = tmd_at + _align(tmd)
    meta_at = content_at + _align(csize)
    tmd_b = bytearray(cia[tmd_at:tmd_at + tmd])
    sig = _sig_size(struct.unpack_from(">I", tmd_b, 0)[0])
    th = 4 + sig                                 # the TMD header (after the signature type and signature)
    count = struct.unpack_from(">H", tmd_b, th + 0x9E)[0]
    if count != 1:
        raise ValueError(f"the CIA has {count} contents; the port's has one")
    rec = th + 0xC4 + 64 * 36                    # the content chunk records, after the 64 info records
    content_size = struct.unpack_from(">Q", tmd_b, rec + 8)[0]
    ncch = bytearray(cia[content_at:content_at + content_size])
    if ncch[0x100:0x104] != b"NCCH":
        raise ValueError("the content isn't an NCCH")
    if not ncch[0x18F] & 4:
        raise ValueError("the NCCH is encrypted; the port's isn't")
    romfs_off, romfs_size = struct.unpack_from("<II", ncch, 0x1B0)
    if romfs_size:
        raise ValueError("the NCCH has a RomFS; the port's hasn't")
    exefs_off, exefs_size, exefs_hash_size = struct.unpack_from("<III", ncch, 0x1A0)
    exefs = ncch[exefs_off * MEDIA:(exefs_off + exefs_size) * MEDIA]
    files = []
    for k in range(10):
        name, off, size = struct.unpack_from("<8sII", exefs, k * 16)
        if name.rstrip(b"\0"):
            files.append([name, bytes(exefs[0x200 + off:0x200 + off + size])])
    return (cia, tmd_at, content_at, meta_at, meta, tmd_b, th, count, rec, ncch, exefs_off, exefs_hash_size), files


def read_file(cia, name):
    """The bytes of the ExeFS file name ("banner", "icon") of the CIA."""
    _, files = _open(cia)
    for f in files:
        if f[0].rstrip(b"\0") == name.encode():
            return f[1]
    raise ValueError(f"the ExeFS has no {name}")


def replace_banner(cia, banner):
    """The CIA's bytes with its ExeFS banner replaced by banner (bytes)."""
    return replace_files(cia, {"banner": banner})


def replace_files(cia, new):
    """The CIA's bytes with ExeFS files replaced: new maps their names to bytes."""
    (cia, tmd_at, content_at, meta_at, meta, tmd_b, th, count, rec, ncch, exefs_off,
     exefs_hash_size), files = _open(cia)
    names = {f[0].rstrip(b"\0").decode() for f in files}
    for name in new:
        if name not in names:
            raise ValueError(f"the ExeFS has no {name}")
    for f in files:
        name = f[0].rstrip(b"\0").decode()
        if name in new:
            f[1] = bytes(new[name])
    # the ExeFS again: header, then each file at a 0x200 boundary
    head = bytearray(0x200)
    body = bytearray()
    for k, (name, data) in enumerate(files):
        struct.pack_into("<8sII", head, k * 16, name, len(body), len(data))
        struct.pack_into("32s", head, 0x200 - 32 * (k + 1), hashlib.sha256(data).digest())
        body += data
        body += bytes(_align(len(body), MEDIA) - len(body))
    new_exefs = bytes(head) + bytes(body)
    new_exefs += bytes(_align(len(new_exefs), MEDIA) - len(new_exefs))
    ncch = ncch[:exefs_off * MEDIA] + new_exefs
    units = len(new_exefs) // MEDIA
    struct.pack_into("<I", ncch, 0x1A4, units)
    struct.pack_into("<I", ncch, 0x104, len(ncch) // MEDIA)
    hashed = exefs_hash_size * MEDIA
    struct.pack_into("32s", ncch, 0x1C0, hashlib.sha256(new_exefs[:hashed]).digest())
    ncch = bytes(ncch)
    # the TMD: the content's size and hash, the info record's hash over the
    # chunk records, the header's hash over the info records
    struct.pack_into(">Q", tmd_b, rec + 8, len(ncch))
    struct.pack_into("32s", tmd_b, rec + 16, hashlib.sha256(ncch).digest())
    info = th + 0xC4
    struct.pack_into("32s", tmd_b, info + 4, hashlib.sha256(bytes(tmd_b[rec:rec + 0x30 * count])).digest())
    struct.pack_into("32s", tmd_b, th + 0xA4, hashlib.sha256(bytes(tmd_b[info:info + 64 * 36])).digest())
    # the CIA again
    out = bytearray(cia[:tmd_at]) + tmd_b
    out += bytes(content_at - len(out))
    out += ncch
    out += bytes(_align(len(out)) - len(out))
    if meta:
        out += cia[meta_at:meta_at + meta]
    struct.pack_into("<Q", out, 0x18, len(ncch))
    return bytes(out)
