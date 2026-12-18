# The HOME Menu's animated 3D banner

When the game is selected on the HOME Menu, the upper screen shows a banner. The released `.cia` has a flat one, the
project's own art (`port/game/cia/banner.png`: the vortex and the title). With your own ROM, this tool gives your
`.cia` the animated 3D one: the version's **Kyurem** (Black Kyurem from Black 2, White Kyurem from White 2), from the
story cutscene, crouching, lunging and rearing up on a turntable in front of the black-and-white vortex, under the
"BLACK & WHITE 2" title, with its cry from the title screen as the banner's sound. The HOME Menu's icon becomes the
game's own (the one the DS shows for the cartridge).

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

Options: `--kyurem white` (or `black`) for the other version's Kyurem (both ROMs have both), `--motion idle` for the
title screen's Kyurem and its breathing (amplified 4x: as it is, it moves about 2% of its size, which on a banner
looks still), `-o FILE` for the output, `--icon-png FILE` to also write the icon as a PNG, `--keep DIR` to keep the
glTF scene and the CGFX it made.

## What comes from where

- **Kyurem** (its model, textures and animation) comes from your ROM, at build time, from the 3D archive `a/1/5/8`
  (`ARCID_DEMO3D_RESOURCE`): the story cutscene's `bk_b03` (members 36/34, Black Kyurem: frames 660 to 940, crouch,
  lunge, rear up) and `wk_w03` (477/475, White Kyurem: frames 620 to 940, wings spread, rear up), each blended back to
  its first pose over 40 frames, without the cutscene's effect parts (its glowing cables, glow and tail generator);
  or, with `--motion idle`, the title screen's 447/446 and 455/454 (`src/ov162/title.c`). Nothing from the game is
  in this folder.
- **The icon** is the ROM's DS icon (32 x 32, in the ROM's banner), made 48 x 48 and 24 x 24 (`icon.py`).
- **The sound** is the Kyurem's cry, also from your ROM: the one the title screen plays when A is pressed, the
  sound archive's wave archive 687 (Black Kyurem) or 686 (White Kyurem), 8-bit 11025 Hz, made 16-bit stereo 44100 Hz (the HOME Menu plays a mono sound as a row of beeps).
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
| `rom.py` | which game a ROM is, its NitroFS files, Nitro archives and the sound archive's waves |
| `icon.py` | the ROM's DS icon as the HOME Menu's (the SMDH's two icons, laid out as bannertool's) |
| `nitro.py` | reads NitroSystem 3D models (NSBMD) and joint animations (NSBCA) |
| `kyurem_parts.py` | runs the model's render commands: every vertex is bound to one joint, with each joint's matrix per frame |
| `scene.py` | the banner as a glTF scene: Kyurem's atlas, joints, motion loop and turntable, the vortex and the title |
| `to_cgfx.py` | glTF to CGFX with pycgfx, plus the fixes the HOME Menu needs |
| `bnr.py` | the `.bnr` (a CBMD: the CGFX LZ11-compressed, a BCWAV: the Kyurem's cry, or silence), laid out as bannertool's |
| `cia.py` | the `.cia` with its banner and icon replaced: the ExeFS, the NCCH header, the TMD's sizes and hashes |
| `linalg.py`, `pngio.py` | matrices and PNGs, in plain Python |

The same ROM always gives the same banner: Black Kyurem's CGFX is the one tested on a New 3DS XL (393 KB). A
banner over 430 KB (White Kyurem's, at first) is made again with fewer animation keyframes (`KEY_STEPS`).

## What the HOME Menu needs (learnt on hardware)

Each of these cost a frozen or crashed HOME Menu before it was found (ours, and pokeplatinum-3ds's).

- **Few meshes and materials.** With one material per texture, Kyurem had 24 meshes and 12 materials, and the HOME
  Menu froze (Platinum's working banner has 11 meshes and 5 materials). Kyurem's textures are packed into one
  256 x 256 atlas (every texture coordinate of these models is inside its texture), so it has one material and a
  mesh per joint group: 9 meshes and 3 materials in all.
- **One Kyurem, about 1,750 triangles.** Both (3,824 triangles) froze it, at any size; the cutscene's Kyurem with its
  effect parts (2,563) crashed it, without them (1,747) it works. Making Giratina 4x as detailed crashed it too.
- **No scale curves.** A banner in which one joint (`j9`) had a scale curve crashed it; the same banner without it
  worked. The joints' scales only wobble by the fixed point's noise (under 0.1%), so none is animated.
- **No Euler flips.** pycgfx writes rotations as X, Y, Z angles; near 90 degrees of pitch those jump by 180 degrees
  between keys and the HOME Menu turns the joint the long way round (Kyurem's head spun). Each joint gets a fixed
  offset rotation, undone in its inverse bind matrix, that keeps its animated pitch far from 90 degrees.
- **Every material textured.** The unlit stage samples texture 0; a material without a texture gets one in its
  colour.
- **pycgfx's fixes:** each mesh names its node's bone, the bone lookup tree is rebuilt after pycgfx reorders the
  bones, and see-through materials are marked translucent (`to_cgfx.py`).
- **Keep the normals,** though the materials are unlit (a model without them crashed it).
- **It spins every banner** one turn per 10 seconds (faster when you move the upper screen, or blow into the
  microphone). The scene sits under an `autorotate` bone that turns the other way at the same rate, so it stays
  still; the vortex and the title are billboards (they face the camera whatever the HOME Menu's extra turn), so only
  Kyurem spins faster. Kyurem has its own turntable (a `_spin` bone, one turn per animation, starting a quarter turn
  counter-clockwise), written as one linear curve. The animation is 20 seconds (two of the HOME Menu's turns; Kyurem
  turning once per 10 seconds looked too fast): Kyurem's 320-frame loop is played twice in it, its curves looping
  every 10 seconds.
- **The sound must be stereo.** A mono one (ours or bannertool's, even silence) plays as a row of fast beeps; the cry
  is 16-bit stereo 44100 Hz, about 2 seconds (the limit is 3).
- **pycgfx's frames are 1/60 s.**
- **Only the band between its bars is drawn** (about y 40 to 212 of the 240-pixel screen).
- **The title is drawn at 1 texel per screen pixel** (256 px wide at its depth), dithered to the 3DS's RGBA4 colours.
- **The CGFX must stay under 512 KB;** the largest known to work is about 431 KB.
