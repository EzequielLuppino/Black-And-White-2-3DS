#!/usr/bin/env python3
"""The HOME Menu's animated 3D banner, made from your own copy of the game:
the title screen's Kyurem (Black Kyurem from Black 2, White Kyurem from White
2) turning in front of the project's vortex, under its title.

Give it your ROM and the port's .cia (the release's, or your own build's),
in any order, and it writes a .cia with the 3D banner next to the original:

    python3 make_banner.py black2.nds Black-And-White-2-3DS.cia
    -> Black-And-White-2-3DS-3D.cia (install it with FBI)

Or just the banner, for port/tools/build_cia.sh:

    python3 make_banner.py --rom black2.nds -o banner.bnr

Needs Python 3.10 or later, nothing else (the standard library only: pycgfx
and the stand-ins for its libraries are in this folder). The banner contains
the game's model, so the .cia it makes is yours alone: never share it.
See README.md for what the banner is and what the HOME Menu needs."""
import argparse
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

TITLE_ARCHIVE = "a/1/5/8"      # ARCID_DEMO3D_RESOURCE: the title screen's 3D
# The largest CGFX known to work on a real HOME Menu is about 431 KB (Black
# Kyurem's is 414 KB): a bigger one is made again with fewer keyframes.
SAFE_CGFX = 430000
KEY_STEPS = (8, 12, 16, 24)


def kyurem_from_rom(rom_bytes, which=None):
    """(tag, model, animation) of the ROM's version's Kyurem (or which)."""
    import rom
    import scene
    game = rom.game(rom_bytes)
    if game is None:
        raise ValueError("this isn't a Pokemon Black 2 or White 2 ROM")
    tag = which or ("black" if game == "black2" else "white")
    archive = rom.file(rom_bytes, TITLE_ARCHIVE)
    m, a = scene.KYUREM_FILES[tag]
    nsbmd, nsbca = rom.narc_member(archive, m), rom.narc_member(archive, a)
    if nsbmd[:4] != b"BMD0" or nsbca[:4] != b"BCA0":
        raise ValueError("the title screen's archive doesn't hold Kyurem where expected")
    return tag, nsbmd, nsbca


def make_bnr(rom_bytes, which=None, keep=None):
    """The .bnr's bytes (and the CGFX's size)."""
    import bnr
    import scene
    import to_cgfx
    tag, nsbmd, nsbca = kyurem_from_rom(rom_bytes, which)
    with tempfile.TemporaryDirectory() as tmp:
        work = keep or tmp
        for step in KEY_STEPS:
            gltf = scene.build(tag, nsbmd, nsbca, os.path.join(HERE, "art"), work, step)
            cgfx = to_cgfx.convert(gltf)
            if len(cgfx) <= SAFE_CGFX:
                break
        if keep:
            with open(os.path.join(keep, "banner.cgfx"), "wb") as f:
                f.write(cgfx)
    return tag, bnr.banner(cgfx), len(cgfx)


def main():
    if sys.version_info < (3, 10):
        sys.exit("The 3D banner needs Python 3.10 or later.")
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                 epilog="Example: python3 make_banner.py black2.nds Black-And-White-2-3DS.cia")
    ap.add_argument("files", nargs="*", help="your ROM (.nds) and the port's .cia, in any order")
    ap.add_argument("--rom", help="your Pokemon Black 2 or White 2 ROM")
    ap.add_argument("--cia", help="the port's .cia to give the banner")
    ap.add_argument("-o", "--output", help="the .cia (or, without --cia, the .bnr) to write")
    ap.add_argument("--kyurem", choices=("black", "white"), help="the other version's Kyurem")
    ap.add_argument("--keep", help="keep the glTF scene and CGFX in this folder")
    args = ap.parse_args()
    for f in args.files:
        low = f.lower()
        if low.endswith(".cia"):
            args.cia = f
        elif low.endswith((".nds", ".srl")):
            args.rom = f
        else:
            ap.error(f"{f}: give a .nds ROM and a .cia")
    if not args.rom:
        ap.error("needs your ROM (.nds)")
    if not args.cia and not args.output:
        ap.error("needs the port's .cia (or -o banner.bnr)")

    with open(args.rom, "rb") as f:
        rom_bytes = f.read()
    print("Making the 3D banner from your ROM (a minute or so)...")
    try:
        tag, banner, cgfx_size = make_bnr(rom_bytes, args.kyurem, args.keep)
    except ValueError as e:
        sys.exit(str(e))
    if not args.cia:
        with open(args.output, "wb") as f:
            f.write(banner)
        print(f"Made {args.output} ({tag.capitalize()} Kyurem, CGFX {cgfx_size} bytes)")
        return
    import cia
    with open(args.cia, "rb") as f:
        original = f.read()
    try:
        out = cia.replace_banner(original, banner)
    except ValueError as e:
        sys.exit(f"{args.cia}: {e}")
    output = args.output or os.path.splitext(args.cia)[0] + "-3D.cia"
    with open(output, "wb") as f:
        f.write(out)
    print(f"Made {output} ({tag.capitalize()} Kyurem). Install it with FBI; it's yours alone: don't share it.")
    print("If the HOME Menu still shows the old banner, delete the title in System Settings > Data Management\n"
          "(your save is on the SD card, untouched) and install it again.")


if __name__ == "__main__":
    main()
