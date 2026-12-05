# Black and White 2 3DS

A native Nintendo 3DS port of Pokémon Black 2 and White 2. It isn't an emulator: the game's own code, decompiled to
C, is compiled for the 3DS's ARM11, the DS's 2D is drawn by the port and its 3D by the 3DS's GPU, at 60 frames a
second, with a wider screen and stereoscopic 3D from the 3D slider. It runs from the Homebrew Launcher.

**No game data is included.** This repository and its releases contain only code. The program reads the game's
files from your own dump of the cartridge. Never share a ROM or a save.

## What you need

- A **New 3DS, New 3DS XL or New 2DS XL** with custom firmware (Luma3DS) and the Homebrew Launcher. The port uses
  the New models' extra CPU cores; the original 3DS and 2DS aren't supported.
- **Your own dump** of Pokémon Black 2 or White 2, USA ("USA, Europe" English cartridge, NDSi Enhanced), as a plain
  `.nds` file. Full 512 MB dumps and trimmed ones both work. Black 2 is the version tested most.

## Install

1. Download `Black-And-White-2-3DS.3dsx` from the [releases](../../releases) (or build it, below).
2. Copy it to the SD card as `sdmc:/3ds/Black-And-White-2-3DS/Black-And-White-2-3DS.3dsx`.
3. Put your `.nds` anywhere on the SD card, under any name.
4. Start **Black and White 2 3DS** from the Homebrew Launcher. The first time, a file browser opens: pick your
   `.nds` (D-pad and A, or touch it twice). The program checks it once (a few seconds to a minute) and remembers
   it; later starts go straight into the game.

Everything the program writes is in `sdmc:/3ds/Black-And-White-2-3DS/`:

- `black2.sav`: the save, a raw 512 KB DS save. To continue a cartridge or emulator save, put its raw 512 KB
  `.sav` there under that name (keep a copy).
- `settings.txt`: the settings, a `name value` line each: the game file's path (`game_file`; delete the path to
  choose again), the FPS counter (`fps_counter 1`), the lower screen as a menu (`lower_menu`, in progress).
- `log.txt`, and the run before as `log-prev.txt`: attach them to bug reports.

## Known issues

- The Luma3DS Rosalina menu (L+Down+Select) opens over the game but can't be closed. The HOME menu and closing the
  lid work.
- A map change can drop a few frames; the title screen repeats a frame now and then.
- Wireless play, infrared and Nintendo Wi-Fi Connection aren't available: the wireless answers as a radio with
  nobody around.
- Only the USA (English) cartridges are supported.

## Build

You need Linux, WSL or macOS with `make`, `git` and Python 3.11 or newer, and
[devkitPro](https://devkitpro.org/wiki/Getting_Started) with its 3DS packages (`dkp-pacman -S 3ds-dev`: devkitARM,
libctru, citro3d and the 3DS tools). No ROM is needed to build.

```sh
export DEVKITPRO=/opt/devkitpro        # where devkitPro is installed
export DEVKITARM=$DEVKITPRO/devkitARM
export PATH=$DEVKITARM/bin:$DEVKITPRO/tools/bin:$PATH

make -C port TARGET=3ds -j8
# -> port/build/3ds/game/Black-And-White-2-3DS.3dsx
```

The first build compiles the whole game and the SDK libraries (about 1,200 game sources) and takes a while.
`PORT_DEBUG=1` builds the debug harness (scripted input, recordings, `env.txt` switches, a much longer log) and
`PORT_NET=1` adds a network console for testing on a console over Wi-Fi (`port/tools/console.sh`).

## Repository layout

- `port/`: the 3DS port: the SDK compatibility layer (`port/nitro`), the graphics, the program
  (`port/game/app`), the ROM reader (`port/pak`). [docs/3ds-port.md](docs/3ds-port.md) describes the architecture
  and every performance step; [docs/3ds-port-plan.md](docs/3ds-port-plan.md) has the milestones.
- `src/`, `include/`, `lib/`, `config/`, `generated/`, `tools/`: the decompiled game and libraries, from the
  pokebw2 decompilation (below), without its extracted assets. `port/text_ids/` holds the message IDs' names and
  numbers, which the build needs in place of the game's text.

## Thanks

- **[pokebw2](https://github.com/fuddlesworth/pokebw2)**, the decompilation of Pokémon Black 2 and White 2, and
  everyone who has contributed to it. This port is built on its C code and wouldn't exist without it.
- **[pokeplatinum-3ds](https://github.com/GabeSud0/pokeplatinum-3ds)** by GabeSud0, the same kind of port for
  Pokémon Platinum. This port follows its approach and reuses parts of it, and its menus are the model for this
  port's look.
- **[pret](https://github.com/pret)** and its decompilations ([pokeplatinum](https://github.com/pret/pokeplatinum),
  pokeheartgold and the others), the references for names and structure.
- ntrtwl's [NitroSDK](https://github.com/ntrtwl/NitroSDK) decompilation, whose ARM7 sound driver is in
  `port/nitro/arm7/`.
- devkitPro's [devkitARM](https://devkitpro.org), [libctru](https://github.com/devkitPro/libctru) and
  [citro3d](https://github.com/devkitPro/citro3d); Zenju's xBRZ (`port/nitro/src/port_xbrz.c`, a C version, GPL);
  Sean Barrett's [stb_image](https://github.com/nothings/stb) (public domain / MIT).

## Licence

GPL-3.0 (see [LICENSE](LICENSE)), like the decompilation it's built on. Pokémon and its games are the property of
Nintendo, The Pokémon Company, Game Freak and Creatures; this project isn't affiliated with or endorsed by them.
