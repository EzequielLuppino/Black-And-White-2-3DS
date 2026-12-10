# The HOME Menu's animated 3D banner

When the game is selected on the HOME Menu, the upper screen shows a banner. The released `.cia` has a flat one, the
project's own art (`port/game/cia/banner.png`: the vortex and the title). With your own ROM, this tool gives your
`.cia` the animated 3D one: the title screen's **Kyurem** (Black Kyurem from Black 2, White Kyurem from White 2)
playing its idle loop and turning in front of the black-and-white vortex, under the "BLACK & WHITE 2" title.

## Making it

You need **Python 3.10 or later**, and nothing else: no packages, no devkitPro, no makerom or bannertool.

```sh
python3 port/tools/banner3d/make_banner.py black2.nds Black-And-White-2-3DS.cia
# -> Black-And-White-2-3DS-3D.cia, next to the .cia you gave it
```

Give it your ROM (`.nds`, Black 2 or White 2, any region the port runs) and the port's `.cia` (the release's or your
own build's), in any order. Install the new `.cia` with FBI. If the HOME Menu still shows the old banner, delete the
title in System Settings > Data Management (your save is on the SD card and isn't touched) and install it again:
the HOME Menu remembers a title's banner.

The `.cia` it makes contains the game's model, so it's **yours alone: never share it**. The ROM is only read.

Building the port yourself? `sh port/tools/build_cia.sh ROM.nds` makes your `.cia` with the 3D banner directly
(`make_banner.py --rom ROM.nds -o banner.bnr` is what it calls).

Options: `--kyurem white` (or `black`) for the other version's Kyurem (both ROMs have both), `-o FILE` for the output,
`--keep DIR` to keep the glTF scene and the CGFX it made.

## What comes from where

- **Kyurem** (its model, textures and animation) comes from your ROM, at build time: the title screen's 3D archive
  `a/1/5/8` (`ARCID_DEMO3D_RESOURCE`), members 447/446 (Black Kyurem) and 455/454 (White Kyurem); see
  `src/ov162/title.c`. Nothing from the game is in this folder.
- **The vortex and the title** (`art/`) are this project's own art. `dev/` remakes them (needs Pillow; not needed to
  build): `make_vortex.py`, `make_title.py` (with Black Ops One, under the SIL Open Font License, `dev/fonts/`),
  `make_flat_banner.py` (the released `.cia`'s flat banner).
- **The converter** is [skyfloogle/pycgfx](https://github.com/skyfloogle/pycgfx) (MIT, `pycgfx/`, at commit 6c2e0cd:
  the hardware-tested 1f78850 plus its licence). Its two libraries are replaced by small standard-library stand-ins
  (`shims/`: only the parts of Pillow and gltflib that pycgfx calls).
- **The approach, the model reader and the stand-ins** are adapted from
  [GabeSud0/pokeplatinum-3ds](https://github.com/GabeSud0/pokeplatinum-3ds)'s `tools/banner3d` (GPL-3.0, as this
  project), whose animated Giratina banner showed the way; its HOME Menu fixes were found by
  [daaaaavia/CBC-for-YANBF](https://github.com/daaaaavia/CBC-for-YANBF) (MIT). The model format knowledge is
  [apicula](https://github.com/scurest/apicula)'s.

## How it's made

| File | |
|---|---|
| `make_banner.py` | the whole thing: ROM (and `.cia`) in, `.cia` (or `.bnr`) out |
| `rom.py` | which game a ROM is, its NitroFS files and Nitro archives |
| `nitro.py` | reads NitroSystem 3D models (NSBMD) and joint animations (NSBCA) |
| `kyurem_parts.py` | runs the model's render commands: every vertex is bound to one joint, with each joint's matrix per frame |
| `scene.py` | the banner as a glTF scene: Kyurem's atlas, joints, idle loop and turntable, the vortex and the title |
| `to_cgfx.py` | glTF to CGFX with pycgfx, plus the fixes the HOME Menu needs |
| `bnr.py` | the `.bnr` (a CBMD: the CGFX LZ11-compressed, a silent BCWAV), laid out as bannertool's |
| `cia.py` | the `.cia` with its banner replaced: the ExeFS, the NCCH header, the TMD's sizes and hashes |
| `linalg.py`, `pngio.py` | matrices and PNGs, in plain Python |

The same ROM always gives the same banner: Black Kyurem's CGFX is the one tested on a New 3DS XL (414 KB). A
banner over 430 KB (White Kyurem's, at first) is made again with fewer animation keyframes (`KEY_STEPS`).

## What the HOME Menu needs (learnt on hardware)

Each of these cost a frozen or crashed HOME Menu before it was found (ours, and pokeplatinum-3ds's).

- **Few meshes and materials.** With one material per texture, Kyurem had 24 meshes and 12 materials, and the HOME
  Menu froze (Platinum's working banner has 11 meshes and 5 materials). Kyurem's textures are packed into one
  256 x 256 atlas (every texture coordinate of these models is inside its texture), so it has one material and a
  mesh per joint group: 9 meshes and 3 materials in all.
- **One Kyurem.** Both (3,824 triangles) froze it, at any size. Making Giratina 4x as detailed crashed it too.
- **Every material textured.** The unlit stage samples texture 0; a material without a texture gets one in its
  colour.
- **pycgfx's fixes:** each mesh names its node's bone, the bone lookup tree is rebuilt after pycgfx reorders the
  bones, and see-through materials are marked translucent (`to_cgfx.py`).
- **Keep the normals,** though the materials are unlit (a model without them crashed it).
- **It spins every banner** one turn per 10 seconds (faster when you blow into the microphone). The scene sits
  under an `autorotate` bone that turns the other way at the same rate, so it stays still; Kyurem has its own
  turntable (a `_spin` bone, one turn per animation), written as one linear curve. The animation is 20 seconds (two
  of the HOME Menu's turns; Kyurem turning once per 10 seconds looked too fast): Kyurem's 320-frame idle loop
  (frames 2284 to 2604, where its pose comes back exactly) is played twice in it, its curves looping every 10 seconds.
- **pycgfx's frames are 1/60 s.**
- **Only the band between its bars is drawn** (about y 40 to 212 of the 240-pixel screen).
- **The title is drawn at 1 texel per screen pixel** (256 px wide at its depth), dithered to the 3DS's RGBA4 colours.
- **The CGFX must stay under 512 KB;** the largest known to work is about 431 KB.
