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
2. Copy it to the SD card as `sdmc:/3ds/Black-And-White-2-3DS/Black-And-White-2-3DS.3dsx`. Or, for an icon on the
   HOME Menu, download `Black-And-White-2-3DS.cia` instead and install it with FBI; it starts from the HOME Menu
   and uses the same folder. On an Old 3DS or 2DS it switches to a lighter mode by itself.
   Optional, on a PC: `python3 port/tools/banner3d/make_banner.py your.nds Black-And-White-2-3DS.cia` gives that
   `.cia` an animated 3D HOME Menu banner made from your ROM (your version's Kyurem lunging and rearing up on a
   turntable, roaring its title screen cry) and the game's own icon (Python 3.10 or later, nothing else;
   [port/tools/banner3d](port/tools/banner3d/README.md)). That `.cia` is yours alone: don't share it.
3. Put your `.nds` anywhere on the SD card, under any name.
4. Start **Black and White 2 3DS** from the Homebrew Launcher. The first time, a file browser opens: pick your
   `.nds` (D-pad and A, or touch it twice). The program checks it once (a few seconds to a minute) and remembers
   it; later starts go straight into the game.

Everything the program writes is in `sdmc:/3ds/Black-And-White-2-3DS/`:

- `black2.sav`: the save, a raw 512 KB DS save in the DS's own format. To continue a cartridge or emulator save,
  put its raw 512 KB `.sav` there under that name (keep a copy); the port's saves load on a DS or an emulator too.
  A save made by v0.1.x, whose layout was the port's own, is converted the first time it loads, and the original
  is kept as `black2.sav.old-layout`.
- `settings.txt`: the settings, a `name value` line each: the game file's path (`game_file`; delete the path to
  choose again), the FPS counter (`fps_counter 1`), the lower screen as a menu (`lower_menu`, in progress), the
  Nintendo Wi-Fi Connection server (`wfc_dns`, `wfc_port_shift`, below), and the extras below (`quick_menu`,
  `quick_start` and the `cheat_` switches), which the cheat menu also sets.
- `nvram.bin`: the DS's Wi-Fi settings and Wi-Fi user ID, which keep your friend code from one start to the next.
- `log.txt`, and the run before as `log-prev.txt`: attach them to bug reports.

## Extras

- **Quick X menu** (on unless `quick_menu 0`): X shows the field menu (Pokémon, Pokédex, Bag and the rest) on the
  lower screen without stopping the game. Touch an entry to open it; X again, or its return button, hides it. It
  goes dark during cutscenes and conversations and stays shown across map changes, saves and battles. The Union
  Room keeps the DS's menu.
- **Cheat menu**: touch the C-Gear's centre, in the field. It's a list on the upper screen in the game's own
  windows: switches for the quick X menu, quick start, no wild encounters, walking through walls while R is held,
  healing on entering a Pokémon Center, 5% shiny odds, no nickname question after a capture, EXP for captures, an
  EXP multiplier (off, ×2, ×4, ×8, ×16 or ×32), an Exp. Share for the whole party (half the EXP for those that
  didn't battle), trade evolutions on a level-up instead and the FPS counter; and, at once, a Pokémon Center's PC (the
  boxes and the rest, anywhere), a Pokémon Center's shop (medicine and Poké Balls, by your badges), healing the party, money, 99 Rare Candies and 99 Master Balls. The switches stay
  on from one start to the next. The C-Gear isn't there in battles or online, so none of it reaches them.
- **Memory Link and Challenge Mode without the other games** (on unless `unlock_extras 0`): the memories that
  need a Black or White save are there as from a finished Black save (unless you link a real one), and the
  Challenge Mode key is unlocked in either version; turn it on in Unova Link's Key System.
- **Fast-forward**: hold ZL. Up to four times as fast, as far as the console keeps up; the sound keeps its pace.
- **Quick start** (in the cheat menu): straight into the saved game, past the logos, the title and its menu. Hold
  L while the game starts to get them back (for Mystery Gift, for instance).

## Nintendo Wi-Fi Connection

The game's online features work through a community replacement for Nintendo's servers, as on a DS. The port
gives the game a Wi-Fi access point of its own that goes out through the 3DS's Wi-Fi, so there's nothing to set
up in the game: its Wi-Fi settings are already there.

- `wfc_dns` in `settings.txt` is the DNS server that sends the game's server names to the replacement. The
  default, `178.62.43.212`, is Kaeru WFC's; another service's DNS address works the same way.
- Tested on a New 3DS against a server of our own: Mystery Gift, the GTS (deposit, search, trade, a trade made
  while you were away), Random Matchup (free battles in every format) and the Wi-Fi Club (battles and trades
  with friends). Rating battles, Wi-Fi competitions and Game Sync need the Pokémon Global Link, which no
  replacement offers: a rating battle stops with the game's error message and goes back.
- Tested on the public servers in December 2026: the GTS works through Kaeru WFC, which sends DS games on to
  Wiimmfi. Keep `wfc_dns` at Kaeru's address: Wiimmfi's own DNS no longer takes a DS's connection (error 20100).
  Random Matchup fails on Wiimmfi's side for now. Wiimmfi reported a security breach in November 2026.
- Error 60000 means that the save was registered on another server (your own, for instance): the game finds a
  different profile on this one and stops. A save has to stay with the server it first connected to.
- To run a server of your own on your computer, see [port/tools/wfc_local](port/tools/wfc_local/README.md): it
  takes `wfc_dns` set to your computer's address, `wfc_port_shift 10000` and its `wfc-ca.txt` in the game's folder.

## Known issues

- A map change can drop a few frames; the title screen repeats a frame now and then.
- Local wireless play and infrared aren't available: the wireless answers as a radio with nobody around (the
  Nintendo Wi-Fi Connection works, above).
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
`port/tools/build_cia.sh` then packs the build into a `.cia` (it needs
[makerom](https://github.com/3DSGuy/Project_CTR) and [bannertool](https://github.com/carstene1ns/3ds-bannertool));
`port/tools/build_cia.sh ROM.nds` gives it the animated 3D banner, the cry and the icon made from your ROM
([port/tools/banner3d](port/tools/banner3d/README.md)).

## Repository layout

- `port/`: the 3DS port: the SDK compatibility layer (`port/nitro`), the graphics, the program
  (`port/game/app`), the ROM reader (`port/pak`). [docs/3ds-port.md](docs/3ds-port.md) describes the architecture
  and every performance step; [docs/3ds-port-plan.md](docs/3ds-port-plan.md) has the milestones.
- `port/tools/wfc_local/`: a Nintendo Wi-Fi Connection server of your own, for testing or playing on a local
  network.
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
