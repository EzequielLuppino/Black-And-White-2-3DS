#!/usr/bin/env python3
"""The HOME Menu's animated 3D banner, made from your own copy of the game:
the version's Kyurem (Black Kyurem from Black 2, White Kyurem from White 2;
the story cutscene's, lunging and rearing up, or with --motion idle the
title screen's) turning in front of the project's vortex, under its title,
with its cry from the title screen as the banner's sound, and the game's own icon (the
one the DS shows for the cartridge) as the HOME Menu's icon.

Give it your ROM and the port's .cia (the release's, or your own build's),
in any order, and it writes a .cia with the 3D banner next to the original:

    python3 make_banner.py black2.nds Black-And-White-2-3DS.cia
    -> Black-And-White-2-3DS-3D.cia (install it with FBI)

Or just the banner (and the icon, for bannertool), for port/tools/build_cia.sh:

    python3 make_banner.py --rom black2.nds -o banner.bnr --icon-png icon.png

Needs Python 3.10 or later, nothing else (the standard library only: pycgfx
and the stand-ins for its libraries are in this folder). The banner contains
the game's model, cry and icon, so the .cia it makes is yours alone: never
share it.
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
# The banner's sound: the cry the title screen plays when A is pressed, the
# wave archive of the Kyurem's form (src/system/pm_voice.c: Black Kyurem's is
# form 2's, White Kyurem's form 1's), made 16-bit stereo 44100 Hz: the HOME
# Menu plays a mono one (or 22050 Hz's) as a row of beeps.
CRY_WAVE_ARC = {"black": 687, "white": 686}
SOUND_RATE = 44100


def cry_from_rom(rom_bytes, tag):
    """The Kyurem's cry as 16-bit samples at SOUND_RATE (one channel's)."""
    import rom
    rate, pcm8 = rom.sdat_wave(rom.sdat(rom_bytes), CRY_WAVE_ARC[tag])
    n = len(pcm8) * SOUND_RATE // rate
    out = []
    for i in range(n):
        x = i * rate / SOUND_RATE
        k = int(x)
        a = pcm8[k]
        b = pcm8[k + 1] if k + 1 < len(pcm8) else 0
        v = round((a + (b - a) * (x - k)) * 256)
        out.append(max(-32768, min(32767, v)))
    return out


def kyurem_from_rom(rom_bytes, which=None, motion=None):
    """(tag, model, animation) of the ROM's version's Kyurem (or which), for
    the motion (scene.MOTIONS)."""
    import rom
    import scene
    game = rom.game(rom_bytes)
    if game is None:
        raise ValueError("this isn't a Pokemon Black 2 or White 2 ROM")
    tag = which or ("black" if game == "black2" else "white")
    archive = rom.file(rom_bytes, TITLE_ARCHIVE)
    m, a = scene.MOTIONS[motion or scene.DEFAULT_MOTION]["files"][tag]
    nsbmd, nsbca = rom.narc_member(archive, m), rom.narc_member(archive, a)
    if nsbmd[:4] != b"BMD0" or nsbca[:4] != b"BCA0":
        raise ValueError("the 3D archive doesn't hold Kyurem where expected")
    return tag, nsbmd, nsbca


def make_bnr(rom_bytes, which=None, keep=None, motion=None):
    """The .bnr's bytes (and the CGFX's size)."""
    import bnr
    import scene
    import to_cgfx
    motion = motion or scene.DEFAULT_MOTION
    tag, nsbmd, nsbca = kyurem_from_rom(rom_bytes, which, motion)
    with tempfile.TemporaryDirectory() as tmp:
        work = keep or tmp
        for step in KEY_STEPS:
            gltf = scene.build(tag, nsbmd, nsbca, os.path.join(HERE, "art"), work, step, motion)
            cgfx = to_cgfx.convert(gltf)
            if len(cgfx) <= SAFE_CGFX:
                break
        if keep:
            with open(os.path.join(keep, "banner.cgfx"), "wb") as f:
                f.write(cgfx)
    return tag, bnr.banner(cgfx, 2 * cry_from_rom(rom_bytes, tag), SOUND_RATE, 2), len(cgfx)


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
    ap.add_argument("--motion", choices=("idle", "action"),
                    help="idle: the title screen's breathing, amplified; "
                         "action: the story cutscene's Kyurem lunging and rearing up (the default)")
    ap.add_argument("--icon-png", help="also write the HOME Menu icon (the ROM's DS icon at 48 x 48) as this PNG")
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
        tag, banner, cgfx_size = make_bnr(rom_bytes, args.kyurem, args.keep, args.motion)
    except ValueError as e:
        sys.exit(str(e))
    import icon
    try:
        large, small = icon.scaled(icon.from_rom(rom_bytes))
    except ValueError as e:
        sys.exit(str(e))
    if args.icon_png:
        import pngio
        pngio.write(args.icon_png, 48, 48, large)
    if not args.cia:
        with open(args.output, "wb") as f:
            f.write(banner)
        print(f"Made {args.output} ({tag.capitalize()} Kyurem, CGFX {cgfx_size} bytes)")
        return
    import cia
    with open(args.cia, "rb") as f:
        original = f.read()
    try:
        smdh = icon.replace_bitmaps(cia.read_file(original, "icon"), large, small)
        out = cia.replace_files(original, {"banner": banner, "icon": smdh})
    except ValueError as e:
        sys.exit(f"{args.cia}: {e}")
    output = args.output or os.path.splitext(args.cia)[0] + "-3D.cia"
    with open(output, "wb") as f:
        f.write(out)
    print(f"Made {output} ({tag.capitalize()} Kyurem, the game's icon). Install it with FBI; it's yours alone: "
          "don't share it.")
    print("If the HOME Menu still shows the old banner, delete the title in System Settings > Data Management\n"
          "(your save is on the SD card, untouched) and install it again.")


if __name__ == "__main__":
    main()
