# A native Nintendo 3DS port

This document describes how Pokémon Black 2 and White 2 can run natively on a
Nintendo 3DS, rather than in an emulator. It is the architecture and the
reasoning behind the port; the milestones are in
[3DS port plan](3ds-port-plan.md). The reference implementation is
[GabeSud0/pokeplatinum-3ds](https://github.com/GabeSud0/pokeplatinum-3ds),
which does the same for Pokémon Platinum.

The target is a New 3DS program with:

- **60 FPS**: the game's 30 Hz field is drawn at 60 by interpolating the 3D
  between its frames.
- **Stereoscopic 3D**: the 3D is drawn twice, once per eye, with a per-scene
  convergence distance.
- **Full resolution**: the DS's 256x192 pictures fill the 3DS's screens
  instead of sitting in the middle of them.

**Status (2026-11-14):** the port builds and links. Every one of the game's
1,218 sources and the in-tree SDK libraries compile with devkitARM GCC under
`SDK_PORT_3DS`; `libbw2.a`, the ELF and `pokebw2.3dsx` are produced. The
program mounts a data pack made from the player's own ROM, runs the game's
`main()` on a 3DS thread, draws both DS screens with the port's software 2D
renderer, composites the 3D between the 2D layers (`port_compose.c`), and
forwards the buttons and touch screen. The 3D is drawn by the PICA200
renderer (`port_gx3d_pica.c`), the CPU rasterizer (`port_gx3d_raster.c`,
toon/highlight shading and anti-aliasing) being its reference and its
stereo/in-between backend; the title screen's Pokémon renders with the
GPU, its depth compared in the DS's own fixed-point cells and the
remaining pixel differences the sub-pixel cases documented under
Graphics. Audio runs the original ARM7 sequencer
(`port/nitro/arm7/`), 60 FPS interpolates the 3D between the game's 30 Hz
frames, the 3D slider gives stereo 3D, the pictures are drawn at 1.25 times
the DS's size, and the wireless is a virtual radio with nobody around
(`port_wm.c`). The milestones in [3DS port plan](3ds-port-plan.md) record
what is done and what is not.

Nothing in the game's own code is rewritten for the port. The decompiled C is
compiled with devkitARM GCC, the in-tree NitroSDK, NitroSystem and TwlSDK
sources are compiled with the same compiler, and the port supplies the
hardware those libraries expect. The MWCC matching build is untouched: port
code is behind `SDK_PORT_3DS`, so both ROMs still rebuild byte for byte.

## Why this decompilation is a good base

The decompilation is complete for both USA/Europe ROMs, and it already
contains the SDK sources the port needs:

| What | Where | Size |
| --- | --- | --- |
| Game C | `src/` | 1,218 files |
| Game headers | `include/` | 1,023 files |
| Library C | `lib/` | 572 files, 13 libraries |
| Overlays | `src/ov000` … `src/ov343` | 344 overlays, 260 with code |
| Overlay code | `config/*/arm9/overlays/*/delinks.txt` | 3.27 MB of text |
| NARC archives | `src/system/gfl_use.c` | 308 paths |
| ROM | `orig/` | 512 MB |

Unlike Platinum, there is no bootstrap step: `lib/nitro`, `lib/nnsys` and
`lib/twl` are in the tree, built by the same `configure.py`/`ninja` build that
matches the ROMs. The port reuses those sources with GCC instead of fetching
Nintendo's or pret's copies.

The main module is laid out as the ROM has it:

| Section | Range |
| --- | --- |
| `.text` | `0x02004000`–`0x0208ee28` |
| `.exceptix` | `0x0208ee28`–`0x0208ee58` |
| `.rodata` | `0x0208ee58`–`0x0209907c` |
| `.data` | `0x02099080`–`0x0209d740` |
| `.bss` | `0x0209d740`–`0x0214f500` |

The autoloads are `itcm` (`0x01ff8000`–`0x01ff939c`), `dtcm`
(`0x02fe0000`–`0x02fe00c0`), `ltd_autoload_0` (`0x02700000`–`0x0276dde0`),
`autoload_2` (`0x02400000`–`0x02400020`) and `autoload_3`
(`0x06898000`–`0x06898020`).

## Architecture

```text
  game's own C (src/, 1,218 files)
        |
        v
  libnitro (NitroSDK)  libnitrosystem (NitroSystem)  libtwl (TwlSDK)
        |                        |                        |
        +------------------------+------------------------+
                                 v
                    port/nitro: the DS hardware, in software
                    - memory map, I/O registers, DMA
                    - interrupts, threads, timers, alarms
                    - ARM7 services (card, RTC, PM, touch, sound, wireless)
                    - FS backed by the data pack
                    - overlays linked into the program
                                 |
                                 v
                    port/game: the 3DS program
                    - libctru, Citro3D
                    - 2D renderer, 3D capture and PICA200 drawing
                    - compositor, stereo, 60 FPS, full resolution
                    - audio thread, save file, log
```

The game runs its own `main()` from `src/system/main.c`. The port does not
replace the entry point: it starts the game's thread, lets `SystemInit` and
`GFLAppInit` run, and drives the frame from the V-blank path the game already
waits on.

## Port tree

The port lives beside the decompilation, not inside it:

```text
port/
  nitro/        NitroSDK compatibility and DS hardware emulation
  nnsys/        NitroSystem build for the port
  twl/          TwlSDK build for the port
  game/         the 3DS program, game build and generated headers
  pak/          portable data-pack reader
  builder/      ROM verification, NitroFS extraction and packing
  tools/        overlay IDs, overlay tables, generated headers
  patches/      SDK patches, active only under SDK_PORT_3DS
```

The matching build keeps using `lib/` and `src/` unchanged. The port build
compiles the same files with a different compiler and a different set of
defines, so a change to a game file cannot break the ROM match unless it is
inside `#if defined(SDK_PORT_3DS)`.

### What to reuse from the reference port

The reference port's files map to the port tree as follows:

| Reference file | Role |
| --- | --- |
| `3ds_port/common.mk` | flags, toolchain, include paths |
| `3ds_port/nitro/src/port_memory.c` | DS memory areas |
| `3ds_port/nitro/src/port_ioreg.c` | DS I/O registers |
| `3ds_port/nitro/src/port_dma.c` | four DMA channels |
| `3ds_port/nitro/src/port_os.c` | V-blank, halt, terminate |
| `3ds_port/nitro/src/port_thread.c` | SDK threads on machine threads |
| `3ds_port/nitro/src/port_arm7.c` | ARM7 service registration |
| `3ds_port/nitro/src/port_fs.c` | NitroFS backed by the pack |
| `3ds_port/nitro/src/port_overlay.c` | overlay reset and labels |
| `3ds_port/nitro/src/port_gx3d.c` | geometry engine capture |
| `3ds_port/nitro/src/port_render2d.c` | 2D renderer |
| `3ds_port/nitro/src/port_snd.c` | ARM7 sequencer |
| `3ds_port/nitro/src/port_sound_chip.c` | sound chip |
| `3ds_port/nitro/src/port_upscale.c` | pixel upscaling and tiling (not used by the CPU blit) |
| `3ds_port/nitro/src/port_wide.c` | wider-screen layout |
| `3ds_port/game/app/main_3ds.c` | 3DS program, frame hook, stereo, blit |
| `3ds_port/game/app/port_compose_pica.c` | the reference's PICA compositor (not ported) |
| `3ds_port/pak` | data-pack reader |
| `builder/extract_rom.py`, `builder/pack.py` | ROM extraction and packing |
| `tools/game_overlays.py` | overlay data sections and table |
| `tools/prepare_game_overlay_ids.py` | overlay ID constants |

BW2's port adds what the reference keeps in its GPU path, in software:

| BW2 file | Role |
| --- | --- |
| `port/game/app/port_compose.c` | the compositor: under + 3D + over, the DS's blend and brightness formulas |
| `port/nitro/src/port_gx3d_raster.c` | the CPU rasterizer: toon/highlight, anti-aliasing, stereo shifts |
| `port/nitro/src/port_gx3d_image.c` | the scene and in-between image rings, left and right eyes |
| `port/nitro/arm7/` | the original ARM7 sound driver, built with `SDK_ARM7` and renamed `N7_*` |
| `port/nitro/src/port_wm.c` | the virtual wireless radio |

The game-specific parts (overlay count, UI layout, display capture, mosaic,
dual 3D) are BW2's own.

## Compatibility layer

### One define

Everything the port changes is behind `SDK_PORT_3DS`. The matching build does
not define it, so MWCC sees the original code. The port build defines:

```text
-DSDK_ARM9 -DSDK_TS -DSDK_4M -DSDK_CODE_ARM -DSDK_FINALROM
-DNNS_FINALROM -DSDK_PORT_3DS
```

`SDK_TS` selects the DS (not DSi) code paths in the SDK, `SDK_4M` the 4 MB
memory size, and `SDK_FINALROM` the release build. The port reports DS mode at
runtime too (`OS_IsRunOnTwl()` returns FALSE), so the game takes its DS paths.

### Memory

The DS's fixed areas become ordinary memory:

| Area | Port allocation |
| --- | --- |
| Main memory | 8 MB `NitroPort_MainMem` |
| ITCM | 32 KB `NitroPort_Itcm` |
| WRAM | 32 KB `NitroPort_Wram` |
| DTCM | 16 KB `SDK_AUTOLOAD_DTCM_START` |
| Palettes | 2 KB `NitroPort_Pltt` |
| OAM | 2 KB `NitroPort_Oam` |
| VRAM | 512 KB + 128 KB + 256 KB + 128 KB + 656 KB |
| I/O registers | 1 MB `NitroPort_IoReg` |

The SDK's `HW_MAIN_MEM`, `HW_ITCM`, `HW_WRAM`, palette, OAM and VRAM addresses
point at these arrays under `SDK_PORT_3DS`. Code that only stores and reads
back register values works unchanged. Registers with side effects (the
divider, the 3D command FIFO, DMA) get a software implementation that reads
the same array.

The game's arenas are the DS ones:

| Arena | Low | High |
| --- | --- | --- |
| Main (DS) | `0x021fd080` (`OV290_BSS_END`) | `0x023e0000` |
| Main (DSi) | `LTD_AUTOLOAD_0_BSS_END` | `0x02f80000` |
| ITCM | `0x01ff8000` | `0x02000000` |
| DTCM | `0x02fe0000` | IRQ stack end |

The port runs in DS mode, so the main arena is the DS one: about 1.7 MB of
game heap. `GFLAppInit` sets up the same heaps as on the DS:

| Heap | Size |
| --- | --- |
| Root 0 | `0x6000` |
| Root 1 | `0x1a3e00` |
| DTCM | `0x2000` |
| Child 7 | `0x27000` |
| Root 9 (extra) | `0x3f00` |

The 3DS has far more memory than a DS, but the game's pointers and sizes are
32-bit and its allocator expects the DS layout. Keeping the DS arena is the
safe choice; a later option can enlarge it if a scene needs more.

### I/O registers and DMA

`port/nitro/src/port_ioreg.c` is the register file. `port_dma.c` implements
the four DMA channels:

- immediate and geometry-FIFO transfers run at once;
- V-blank transfers run at the next V-blank and repeat if asked;
- H-blank transfers run line by line while the frame is drawn;
- display-start, main-memory-display, DS card and GBA cartridge timings are
  reported as not implemented and stay pending.

The geometry FIFO is drained immediately by the command decoder, so the port
advertises it as empty/under-half and keeps the real matrix stack levels and
overflow results. `MI_SendGXCommandAsync` keeps its DMA IRQ/callback protocol.

### Threads, interrupts and timers

NitroSDK schedules its own threads. The port keeps that scheduler and changes
what saving and loading a context means: each SDK thread is played by a 3DS
thread (or a POSIX thread on a PC), and only one runs game code at a time.
`OS_SaveContext` remembers which machine thread plays the context;
`OS_LoadContext` wakes it and waits. Interrupts switch threads at the end of
the interrupt, as the DS's assembly does.

Timers and alarms are counted in software. The port raises pending interrupts
when the CPU unmasks them, and clears interrupt requests by clearing bits
rather than storing a whole register.

The V-blank count in shared memory (`HW_VBLANK_COUNT_BUF`) is the ARM7's; the
port's frame hook increments it at every V-blank and clears it at boot, as the
ARM7 does. `OS_GetVBlankCount` reads it, and game code steps animations by the
number of V-blanks since the last update. Without it the count never moves and
the title screen's `do { ... } while (--frames != 0)` with `frames == 0`
iterates about four billion times before returning (the title appeared to
hang).

### ARM7 services

The DS has a second processor. The port virtualizes its services through PXI:

| Service | Port behaviour |
| --- | --- |
| Card / backup | reads and writes the save file |
| RTC | host clock |
| PM | power state, amplifier |
| Touch panel | no touch input (or the 3DS's touch, later) |
| Sound | the real ARM7 sequencer, on an audio clock |
| Wireless | a radio with nobody around |

`NitroPort_InitArm7Services` registers the handlers before `CARD`, `RTC`,
`PM`, `TP` and `WM` initialize. The original SDK command processors run
unchanged; the port only answers their requests.

### File system and data pack

The game reads its files from NitroFS. The port replaces the cartridge with a
data pack made from the player's own ROM:

**Since 2026-12-05 the program reads the player's `.nds` directly** and the pack
below is optional (a developer's path). The ROM is picked on the console in a
small file browser (`port/game/app/port_rompick.c`, in the port's menu style),
checked by the SHA-1 of the part of the image the game uses (header 0x80's
size: Black 2 `0x11831A00` bytes, `e6fa639e0da8de9198f822087db98c91d05fd707`;
White 2 `0x117DD400`, `466433438e6351a05102ce3ba0f97e2376fada81`), so full and
trimmed dumps both work, and kept in `settings.txt` as `game_file`. Each later
start checks only the header (game code, header CRC, used size).
`pak_open_nds` (port/pak) indexes the ROM's FAT in place and `NitroPort_OpenRom`
(port_fs.c) walks its name table into the same paths the pack's manifest had;
the block cache, the read-ahead and the warm list work unchanged on top. With
no `game_file` and a pack in the folder, the pack is used (the old way).

The data pack (the old way):

- The ROM is a plain `.nds` dump of Pokémon Black 2 or White 2, USA, exactly
  as the decompilation's `b2_us.sha1` / `w2_us.sha1` expect: Black 2
  `e51e6dfb8678a3d19dcd2a10691b96a569ca0abb`, White 2
  `b5d7490be7b415b8f1e672a53e978a9cc667e56a`. A decrypted or trimmed dump
  (`.cia`, `.3ds`, an emulator's cache) is not accepted; the SHA-1 is of the
  whole 512 MB image.
- `builder/extract_rom.py` verifies the ROM's SHA-1 and extracts NitroFS.
- `builder/pack.py` writes `black2-nitrofs-1.pak` or `white2-nitrofs-1.pak`.
- `port/pak` reads it: `BW2PAK\0\0`, version 1, a 32-byte build ID, the ROM's
  raw 20-byte SHA-1, and a 12-byte index sorted by NitroFS file ID.
- `port/nitro/src/port_fs.c` maps NitroFS paths to IDs through a small
  `manifest.json` sidecar and serves `FS_*` calls from the pack.

The pack is uncompressed and read on demand, with a 4 MB block cache. Nothing
from the ROM is committed to the repository; the pack is private to the
player.

### Overlays

BW2 has 344 overlays. On the DS, an overlay is loaded from the cartridge into
a shared area, over whatever was there before, and its data is reset on every
load. The port links every overlay into the program and keeps the reset:

- `port/tools/game_overlays.py` renames each overlay's `.data`/`.bss` to
  `ovl_data_<id>`/`ovl_bss_<id>` and writes a table of bounds.
- `port/nitro/src/port_overlay.c` snapshots the initial data, copies it back
  on load, clears `.bss`, and runs the overlay's static initializers.
- Each overlay gets a label address: ITCM or DTCM for overlays the DS loaded
  there, otherwise `0x40000000 + (id << 20)`. The game's overlay manager only
  compares these labels to detect collisions; it never reads them.

The overlay IDs are linker symbols (`OVERLAY_<n>_ID` in
`include/gfl/overlay.h`). The port replaces them with constants generated from
the overlay table, and also defines the symbols in a linker script for any
code that still refers to them.

BW2's overlay regions:

| Region | Overlays |
| --- | --- |
| Main memory | 335 |
| Extended main memory (`0x02400020`+) | 8 (`ov218`–`ov225`) |
| VRAM (`0x06898020`) | 1 (`ov169`) |

The overlay manager allows 20 main, 4 ITCM and 4 DTCM overlays loaded at once.
`ov169` runs from VRAM, at `0x06898020` (the LCDC VRAM at `0x06800000` plus
`0x98020`); its placement is an open question (see Risks).

### TwlSDK

BW2 is an NDSi-enhanced ROM, and its `SystemInit` and `GFL_SndInit` call TwlSDK
unconditionally:

- `PM_GetAmp` / `PM_SetAmp` in `SystemInit`;
- `SCFG_*` for the DSi system configuration;
- `SNDEX_Init` in the sound system;
- `CAMERA_*` in overlay 257.

The port answers as a DS (`OS_IsRunOnTwl()` FALSE) but still provides these
calls, so the game's unconditional paths link and run. The DSi-only parts of
the SDK (`ltd_autoload_0`) are compiled but not used in DS mode.

## The frame model

BW2's main loop is in `src/system/main.c`:

```c
SystemInit();
GFLAppInit();
OS_SetIrqFunction(OS_IE_H_BLANK, GFLAppIRQHBlank);
OS_SetIrqFunction(OS_IE_V_BLANK, GFLAppIRQVBlank);
...
while (TRUE) {
    Machine_ProcessExitRequest();
    GFLAppUpdate();
    GameUpdate();
    GflUse_NoOpFrameHook();
    GFL_G3DSysCheckSwapBuffers();
    ...
    OS_WaitIrq(TRUE, OS_IE_V_BLANK);
    GameUpdateVBlank();
    ...
}
```

The game waits with `OS_WaitIrq`, which sleeps on `OSi_IrqThreadQueue`. The
port's frame hook is therefore driven from the V-blank path, not from
`OS_Halt` as in Platinum:

1. The game finishes its frame and calls `OS_WaitIrq`.
2. The port hooks `OS_WaitIrq` to do what `NitroPort_Halt` does in Platinum:
   finish the frame, run `NitroPort_OnFrame`, and raise the V-blank interrupt.
3. The interrupt wakes the game thread, which runs `GameUpdateVBlank` and
   starts the next frame.

The port also raises extra V-blanks when a long load takes several DS frames,
so the game's V-blank task list is emptied as it would be on hardware.

#### The stall pump

The V-blank, the DS's timers and the sound driver's alarm replies all run off
the frame hook, which runs off the game's `OS_WaitIrq`. A game that stops
waiting therefore freezes its own clock: no V-blanks, no timer interrupts, no
alarm replies. BW2 does this twice at boot (diagnosed in Azahar,
2026-11-14): at the end of the intro movie, the game arms a sound alarm, and
then its main thread waits in a bare loop for the alarm's callback to set a
flag, while its prio-4 thread waits out an `OS_Sleep` whose `OS_SetAlarm`
drives TIMER1. On the DS the hardware delivers both; the port did not, and
the game stood still on a black screen with 127 alarm replies queued.

`NitroPort_StallPump` fixes it: when the game makes no frame for two seconds
(`NitroPort_FrameStalled`, stamped by `NitroPort_NoteFrame` in the frame
hook), the audio thread's clock (port_snd.c, after each mixed buffer) runs
the V-blanks (at 60 Hz), `NitroPort_SyncTimers` and
`NitroPort_SoundPumpReplies` for the game, as the DS's hardware would. Its
interrupts run with `sForeignIrq` set: the handlers run (their callbacks set
the flags the game's loops wait on), but the scheduler switch stays for the
game's thread, which cannot be made to hand the CPU over from another
thread. The stall detector's tell-alls that found this: `[alarm]` (queued
replies), `[thread]` (each SDK thread's state and queue), `[spin]` (spin
waiters, by caller PC), `[vcnt]` (V-count polls) and `[stack]` (each machine
thread's stack, walked for return addresses; the adopted thread's bounds come
from `NitroPort_NoteAdoptedStack`).

## Graphics

### 2D

The port draws the DS's 2D picture in software (`port_render2d.c`). It
supports:

- BG modes 0–5: text BGs (4 and 8 bpp, flips, extended palettes), affine BGs,
  and extended affine BGs (16-bit map entries, 256-colour and direct-colour
  bitmaps), with scrolling and affine transforms;
- OBJs: normal and affine (double size), 4 and 8 bpp with extended palettes,
  1D and 2D character mapping, bitmap OBJs, alpha;
- windows, blending and master brightness;
- H-blank register changes (line by line).

BW2 uses BG modes 0, 1, 3 and 5, not mode 6. It uses mosaic (`G2_BG*Mosaic`,
`NNS_G2dSetRendererOverwriteMosaicFlag`) and display capture
(`GX_SetCapture` in `double3Ddisp.c`, the title, encounter effects, Pokéwood,
`system/screentex.c` and `demo3d_capture.c`). The port's renderer has both:
BG mosaic snaps each block to its top-left pixel (`MOSAIC`'s BG width and
height, the BG's mosaic bit), OBJ mosaic does the same per sprite (the
register's OBJ size, the OAM mosaic bit, latched as melonDS's
`ApplySpriteMosaicX`), and `GX_SetCapture` is `NitroPort_CaptureEngineA`.

The renderer produces two layers: what is behind the 3D and what is in front
of it, with per-pixel alpha over the 3D. The compositor draws the 3D between
them.

### 3D

The DS's geometry engine is emulated in software (`port_gx3d.c`):

- matrices use row vectors and signed 20.12 fixed point;
- matrix and vector stacks are 31 levels deep;
- polygon RAM is 2048 polygons, vertex RAM 6144 vertices;
- triangles are clipped and projected to screen space, with depth, reciprocal
  W, texture coordinates and DS RGB555 colour;
- lighting, toon shading, fog, edge marking and alpha test are applied;
- the scene is captured at `SWAP_BUFFERS`, with the 3D registers as the game
  had them.

The captured scene is drawn in software, at the DS's 256x192
(`port_gx3d_raster.c`): perspective-correct textured triangles, the DS's
texture formats, a depth/W buffer, the draw order, toon and highlight
shading (the `TOON_TABLE` entries, the DS's 6-bit modulation), anti-aliasing
(the opaque polygons' edges take their coverage as alpha, blended by the
compositor), and edge marking (`port_gx3d_edge.c`). Fog and the sun-shadow
stencil are not drawn.

The PICA200 renderer (`port_gx3d_pica.c`: the reference port's classic path,
stripped of its compose, sun-shadow, xBRZ and grade passes) is ported: each
scene's triangles become GPU vertices and batches
(`NitroPort_Gx3dBuildBatchesDepths`), the DS's textures are decoded into a
cache (`port_gx3d_texture.c`) and drawn with the passthrough shader into a
256x192 RGBA8 target with D24S8 depth/stencil, read back and published
through `NitroPort_Gx3dSubmitRGBA8`. `PORT_GPU=0` (debug builds, env.txt)
keeps the CPU rasterizer instead. The in-between scene isn't drawn by the
GPU yet, so the interpolation is off with it.

### The DS's W-buffer and the GPU's depth map (2026-11-14)

The DS's W-buffer keeps the W itself: the CPU rasterizer's depth is the
perspective-correct-interpolated clip W (`depth = (1<<18)/iz`, iz the
interpolated `1/W` in 2^18 fixed point, so depth = W in 20.12), and the
LESS test makes the smaller W nearer, the larger W farther. The far plane
is the scene's largest W. The GPU path maps the same value linearly:
`z = -(d - lo) * k` over the scene's d range (d = W/4096). Because z is
affine in w, the PICA's per-pixel W-buffer result ((z/w interpolated in
screen space, times the pixel's w) is exactly `(d_pixel - lo) k`, the
CPU's own ordering.

An earlier attempt mapped `1/d` instead (believing the W ran reversed):
the depth ordering came out inverted, and the title's Kyurem body (its
texture `0c937050` quads, W up to 31 against the background's 4) drew
over everything as a white wash. The Kyurem still showed because its
batches draw first; the wash came from the far-body quads landing at the
PICA's near end. `docs/3ds-port.md` once described a "reversed W-buffer"
with the near plane at W = 4096 and the far plane at W near 0; that was
read from a misleading comment in the rasterizer, and is wrong: the
comment now says what the code does.

The `[pbat]` batch log and the `[ab] cover` per-texture coverage (below)
found the culprit batches: the log's screen boxes and W ranges of each
batch, compared with the CPU's per-texture raster, showed the wash
batches were drawn at the wrong end of the depth. The wash texture
`0c937050` is the Kyurem's own body (white palette modulated by
dark-blue vertex colours), not a glow: its quads span the screen with W
0.039..31 (the whole depth range), which is why a depth bug showed as a
full-screen wash.

After the fix the pictures agree structurally; what remains at the
frozen title is the glow's overlapping quads at nearly the same depth
resolving to different winners: the CPU's fixed-point depth
(`2^18/iz` in 2^18 fixed point) quantizes the near-ties one way, the
GPU's exact float map the other, so each renderer samples a different
one of the texture's rows (the radial's red-tinted top vs its
white/pink bottom). The pixel probe (`[probe]` lines, below) showed it:
at (112,100) the CPU's winner is triangle 2112 (W 4068) and the GPU's
1225 (W 4077), each drawing its own texel correctly. Matching the DS's
tie-breaking exactly needs the same fixed-point quantization on the
GPU; the on-screen difference is only which glow layer wins, so the
title still reads correctly.

(The last paragraph turned out to be wrong. The pixel probe and the
offline host replay of the scene showed the real story, below: the
rasterizer's stepped interpolation, not the near-tie, decided the
winners.)

### The rasterizer's stepped interpolation drifted (2026-11-14)

The A/B harness's depth readback (the `[probe]` lines' `gpu depth`
words, `NitroPort_PicaAbDepth`) let the GPU's stored depth be read
directly, and the frozen scene's triangles were replayed through the
real rasterizer on the PC (`replay_cpu`): the exact integer arithmetic
of any pixel, offline. Both showed the GPU's winner at (112,100) was
triangle 1225 while the CPU drew 2112 there - and that the CPU
rasterizer itself never drew 1225 at all at that pixel, because its
stepped `iz` was **negative** there.

The rasterizer steps its per-pixel values by truncated increments:
`izDx = (dux*W0 + dvx*W1 + dwx*W2) >> 29`, then `iz += izDx` a pixel.
The step's fractional part is thrown away, so the accumulated `iz`
drifts from the true affine interpolation by up to a unit a pixel: for
1225 (a big glow quad, iz 10..207 over 128 pixels) the step was 1.54
units a pixel, truncated to 1, and at (112,100) the stepped iz was -12
where the exact affine is +28. The DS interpolates with fractional
steps, so this drift is not the DS's behaviour; it made the depth and
the texture coordinates of every large triangle wrong (and the
interpolated colours of most triangles flat: their 0..31 step per
pixel truncated to 0). The rasterizer now steps the exact numerators
(`nsu`, `ntv`, `niz`, `dAcc`, the colour accumulators) and truncates
only the value sampled at the pixel, as the DS's fixed-point
interpolation does; the 8-pixel perspective divisions keep their lerp.
`replay_pic` renders the fixed rasterizer's whole picture offline with
the real texture bytes (`ab-tex.txt`) for comparison.

### The GPU depth holds the DS's integer iz (2026-11-14)

The A/B harness's depth readback (the `[probe]` lines' `gpu depth`
words, added with the harness's `NitroPort_PicaAbDepth`) let the PICA's
stored depths be read directly, and the frozen scene's triangles were
replayed through the real rasterizer on the PC (`replay_cpu`): the
exact integer arithmetic of any pixel, offline. What they showed:

- the CPU rasterizer's stepped per-pixel values truncated their steps
  (see above); after the step fix, the GPU's depth and the CPU's
  disagreed by +1 unit at every pixel whose fractional part was past a
  half: the 24-bit buffer rounds its value, the CPU truncates. The
  GPU's z now carries half a unit less, so the buffer's rounding lands
  on the CPU's truncation;
- the PICA clips vertices past the screen's clip volume, and its
  clip-vertex interpolation of the depth is not the triangle's own: the
  flash's quads whose expanded corners ran past the screen's edge came
  out with depths off by thousands of units, on a third of the screen.
  The expanded vertices are clamped to the screen now, so the PICA's
  triangles keep their own interpolation;
- the GPU's depth is now built directly on the CPU's exact affine: each
  vertex's z = -w * (iz - 1/2) * 2^-24 where iz is the CPU's own
  per-pixel affine `(N0 + Nx*(px - x0) + Ny*(py - y0)) / 2^29` (the
  same arithmetic as the rasterizer's setup, `izi_affine` in
  port_gx3d_vertex.c) evaluated at the vertex's clamped position, and
  the viewport is `C3D_DepthMap(true, 1, 1)` so the buffer stores
  `2^24 - iz`: the depth test compares exactly the integers the DS's
  fixed-point pipeline compares, cell for cell, and ties (equal cells)
  resolve by draw order as on the CPU. The far plane is the clear's
  `0xFFFFFF` (iz 0.5); the CPU's `iz <= 0` skips never draw over the
  clear, as the GPU's saturated depth has them never pass the LESS test.
- The fog reads the depth buffer, so a fogged W-buffered scene keeps
  the range-spread mapping (`z = -w (d - lo) k`, its old values, now in
  the PICA's Z-buffer mode whose linear `z/w` interpolation is the
  CPU's own affine structure); the fog table is unchanged. Z-buffered
  scenes were already the same structure (both interpolate the 24-bit
  depth linearly), and are left as they were.

This only needs the PICA to interpolate `z/w` linearly in screen
space; the self-test (`[gx3d] ztest` lines, below) was to check that
once at start-up with three triangles of known z and w, but its
triangles did not draw in Azahar (to be diagnosed). The remaining
difference between the two pictures is the PICA's own barycentric
rounding against the CPU's exact integer stepping (a sub-cell sliver
at the cell boundaries) and the DS's 8-pixel-perspective-division
texture sampling against the GPU's smooth interpolation (a texel here
and there at the texture rows' boundaries).

### The texture anchors keep their fraction (2026-11-14)

The CPU rasterizer's 8-pixel texture anchors divided `su` by `iz` to
whole texels and lerped those: the anchor's fractional s was lost, so
the sampled texel came out the next row along wherever the smooth
coordinate crossed a boundary (floor-then-lerp instead of
lerp-then-floor). The DS's division keeps the fraction. The anchors
now divide `su * 8` by `iz` (the coordinate in 1/8 texels) and lerp
that, and the sampled texel is `s8 >> 3`: the fraction survives, and
the CPU's sampled texel agrees with the smooth perspective-correct
coordinate's floor (the offline A/B's same-iz same-colour pixels went
13,940 to 15,294). On the PICA the remaining texel differences stay
whatever its sampler's own rounding is, about a row here and there.

### What still differs on the frozen title (2026-11-14)

With all the above, the frozen title's two pictures (the GPU's and the
CPU rasterizer's) agree structurally everywhere - the same model, the
same flash, the same gold and blue masses - and differ at the pixel
level in three known ways, all sub-pixel:

- the CPU's edge anti-aliasing: the pixels inside the 2^-10
  barycentric sliver blend with what's behind them; the GPU draws them
  opaque (its own edges stay hard). About a third of the differing
  pixels are these soft edges;
- the PICA's barycentric rounding against the CPU's exact integers:
  where two nearly-coplanar glow layers' iz planes are within the
  PICA's noise of each other, the winner flips (the radial's adjacent
  rows; either looks the same);
- the PICA's texture sampler's own rounding against the CPU's (a texel
  row here and there), and the modulate's 8-bit rounding against the
  CPU's 5-bit `(t v + 15) / 31` (a 5-bit step here and there).

The A/B harness's numbers for the frozen scene: lit gpu 49152 cpu
49152, missing 0, extra 0, alpha diff 0 (before today's fixes: extra
1457, alpha diff 1507, and the CPU's picture had black dots where its
stepped interpolation had failed). The differing pixels went 39,030
to about 35,000-38,000 as the reference itself was fixed; the
remaining ones are the sub-pixel cases above.

### The GPU/CPU comparison harness (PORT_GPU_AB)

Debug builds compare each GPU scene with the CPU rasterizer's picture of
the same scene (env.txt switches):

- `PORT_GPU_AB=1` rasterizes every 8th scene on the CPU too and logs the
  differences (`[ab]` lines: pixels lit, missing, extra, differing, the
  per-channel deltas, the alphas), and writes `ab-gpu-top.bmp`,
  `ab-cpu-top.bmp` (both pictures), `ab-gpua-top.bmp`/`ab-cpua-top.bmp`
  (their alphas as greys) and `ab-diff-top.bmp` (a difference map: blue
  only the CPU drew, red only the GPU, yellow both but differently, grey
  the same) beside the log. `ab-scene.txt` and `ab-tex.txt` hold the scene's
  triangles (screen x/y in 16.8, clip W in 20.12, RGB555 colour, depth,
  S/T in 1/16 texels) and the raw texel bytes and palettes through the
  mapped banks, for offline study. `PORT_GPU_TEXLOG`-style `[tex]` lines log
  each texture as the GPU converts it.
- `PORT_GPU_FREEZE=1` copies the first scene whose triangle count is in the
  given range (2150..2250 at the moment: the title's) and draws it again
  and again instead of the newest, so the two renderers always draw the
  same polygons at the same time; the game keeps running. The texture
  bytes are still live, so an animated scene's textures keep changing
  under a frozen scene.
- `PORT_GPU_BATCHLOG=1` logs each batch of each new scene as the GPU draws
  it (`[pbat]` lines: its texture, palette, polygon attributes, its screen
  box, its vertices' W range and their DS depths' range; 24 scenes at
  most, each once). With a hex texture parameter instead of `1`, only that
  texture's batches are logged.
- `PORT_GPU_SKIPTEX=<hex texture param>` leaves that texture's batches out
  of the GPU's draw entirely, so a scene can be seen (frozen, usually)
  without them: what the other batches leave behind identifies what the
  suspect texture covers. The CPU per-texture counterpart: the frozen
  scene's first A/B comparison rasterizes each distinct texture's
  triangles alone and logs `[ab] cover` lines (its lit pixels and screen
  box).
- Each compared scene, several pixels are probed inside the CPU rasterizer
  (`[probe]` lines: the winning triangle, its sampled texel, the
  interpolated vertex colour, the depth, the GPU's raw RGBA8 pixel and
  the PICA's stored depth word there), so one pixel's whole pipeline can
  be compared between the two renderers. The PICA's depth words are read
  back for this (`NitroPort_PicaAbDepth`; `PORT_GPU_AB` turns it on), and
  the whole depth/stencil buffer is written beside the log
  (`ab-depth.bin`), so the two depth fields can be diffed offline. The
  Kyurem's texture's hash is logged while it changes (`[thash]` lines),
  for checking the GPU texture cache keeps up with the game's animated
  textures.
- (2026-11-14) `Snap_WriteBmp` wrote its rows R, G, B where a BMP holds
  B, G, R: every BMP analysis before the fix had red and blue swapped.
  The pixel probe found it (the rasterizer's `[probe]` RGB555 didn't
  match the BMP's colours at the same pixel).
- The rasterizer is host-testable, so its exact per-pixel arithmetic is
  replayed offline: `replay_cpu` (probes), `replay_pic` (whole pictures
  with the real texture bytes), and the gpusim (`NitroPort_Gx3dSimulateGpu`)
  models the PICA's pipeline on the PC, giving an instant A/B without the
  emulator. The offline and the emulator agree on the pictures (the
  differences above came from these tools).

The harness showed the two renderers disagreeing; the differences so far
are the known GPU issues above (the title's glow coverage), not the scene
capture. The CPU rasterizer's title picture matches melonDS's (the ground
truth, below), so the CPU path is the reference for the GPU path.

`NNS_G3dGeSendDL` sends a display list straight to the FIFO on the port
instead of starting the SDK's asynchronous GX DMA. The geometry engine decodes
the FIFO as the words arrive, so there is nothing to wait for. The DMA path
waits on a GXFIFO interrupt chain that only advances when the main thread
yields; a thread spinning in `NNS_G3dGeWaitSendDL` never pumps it, and the
title froze on its first display list.

BW2's 3D is heavy: hundreds of `NNS_G3d` and `NNS_G2d` calls across
the game. The field, battles and encounter effects all use it. The port keeps
the DS's geometry work on its own thread so the game keeps its speed.

### Display capture and dual 3D

BW2 uses the DS's display capture to copy the 2D/3D picture into VRAM, and
`src/gfl/double3Ddisp.c` sets up two 3D displays:

- engine A: BG0 as 3D, BG mode 5;
- engine B: BG0 as 3D, BG mode 5;
- OAM entries for the captured picture.

The port must implement `GX_SetCapture` (mode A, AB, source 2D/3D, VRAM
destination) and the dual-3D setup. The reference port's renderer does not
have display capture, so this is new work for BW2.

### 60 FPS

The game runs its field at 30 Hz. The port draws in-between frames:

- the game's 3D scene is captured at each `SWAP_BUFFERS`;
- `NitroPort_Gx3dMidOf` builds an interpolated scene between the previous and
  current scene;
- the geometry thread rasterizes both the scene and its in-between scene into
  two image rings (`port_gx3d_image.c`);
- the frame hook shows the in-between image on the V-blank after a new scene
  arrives, then the scene itself on the next;
- 2D is published once per game frame and reused for the in-between frame.

The interpolation is on in the program (`NitroPort_Gx3dSetInterpolation(1)`).
It has no speed option yet, so it is not turned off when the game runs faster
than 30 Hz: at 60 Hz every V-blank has a new scene, and the in-between image
(halfway between two consecutive scenes) is shown each time.

### Where the last frames go: the field with the C-Gear (2026-12-05)

The heaviest place found so far is the Aspertia lookout early in the game, with
3D on and the C-Gear's screen showing: about 59 frames a second on a New 3DS,
measured with a replay of the walk there (the user's save and recording, kept
outside the repository). The game itself keeps up (it misses 0 to 2 of 60
frames there); the display thread doesn't quite: per frame it draws both
engines' 2D (about 7 ms, nearly all of it engine B, the C-Gear's screen),
composes (1 ms) and transfers (2 ms), about 14 ms of the 16.7, with peaks over.
The C-Gear's screen is drawn again in full nearly every frame: its lamps and
panels fade by palette and its sprites animate each frame, and its other parts
change too, so drawing only the lines that changed seldom applies.

What was measured (the same replay each time):

| Change | Frames a second |
| --- | --- |
| Before (engine B on the display thread) | 58.3 |
| Engine B drawn every other frame when only its palettes changed (kept: `PORT_PLTT_HALF=0` turns it off) | 59.0 |
| Engine B's helper on core 3 | 48.8 (the system holds that core) |
| Engine B's helper on core 0, the game's priority | 56.1 |
| The same at a lower priority | 41.5 |
| Every other frame when only palettes and sprites changed | 59.0 (no more than palettes alone) |
| Engine B's helper on core 1 (as before, with a share of that core) | 47, and Rosalina's menu froze the console |

What is left, if the last frame is wanted: engine B's full draw itself
(`port_render2d.c`, a 256x192 picture of several layers with blending and
windows, ~7 ms, ~140 ns a pixel) made cheaper. For instance, the layers drawn
once into an index buffer and only the colour look-up done again when the
palette alone changes, or the per-pixel layer walk specialised for the
C-Gear's few layers. No other core has room: core 1 freezes Rosalina, core 3
answers too late, core 0 is the game's and the GPU's.

### Stereoscopic 3D

The port draws the 3D twice, once per eye. Each projected vertex moves on the
screen by:

```text
shift = strength * max(w - convergence, -w) / w * 128   (w > 1)
```

pixels, where `w` is the vertex's clip-space w. `convergence` is the scene's
geometric mean of the 5th and 95th percentile of `w` (a histogram of 1/16
octaves from the float's bits), followed a tenth of the way per scene, so
the scene sits at a comfortable depth. 2D stays at screen depth. Flat
(orthographic) vertices (`w <= 1`) stay at the screen's depth. The strength
is the 3DS's 3D slider (`osGet3DSliderState`), scaled to about 0.01 at the
top; slider down means one flat image. The left eye's picture is the usual
image, the right eye's is published after it, and the program blits both to
the upper screen's `GFX_LEFT`/`GFX_RIGHT` framebuffers. The lower screen has
one eye.

### Full resolution

The DS's pictures are drawn 1.25x bigger:

- the lower screen's 256x192 fills its 320x240 exactly;
- the upper screen's 320x240 sits in the middle of its 400x240;
- the blit is nearest-neighbour (`NitroPort_ComposeBlit`): no smoothing;
- `smooth3d` (2x and downsample) is not implemented.

BW2's UI is laid out for the DS's 256x192 screens. The wider 320-DS-pixel
canvas, with the game's windows anchored to the screen's edges
(`NitroPort_WideWindows`), is the next step; it needs BW2's own window anchors
and screen splits, so the picture is scaled instead of widened. `port_upscale.c`
(the GPU compositor's upscaling) is not used by this port's CPU blit.

## Audio

The port runs the real ARM7 sequencer on an audio clock:

- the ARM9 game's PXI sender enqueues immutable command-list pointers
  (`NitroPort_HandleSound`);
- the audio producer executes the original SDK ARM7 command processor,
  sequencer, envelopes and channel allocation (`port/nitro/arm7/`, built
  with `SDK_ARM7` and its globals renamed `N7_*`);
- the sound chip is emulated (`port_sound_chip.c`);
- alarms are queued for the game thread to deliver (`NitroPort_SoundPumpReplies`
  in the frame hook).

The audio thread (`main_3ds.c`) mixes 512-frame buffers into the 3DS's DSP
with libctru's NDSP, at 32768 Hz stereo, on the game's core above the game's
threads. Without `dspfirm.cdc` it runs the sequencer silently, so the game
still gets its command replies. The driver's tick is the DS's 5.2095 ms
(`SND_PROC_INTERVAL`), not a frame or a millisecond count.

BW2's sound system (`src/system/snd_sys.c`) opens the sound archive, sets up
five players and 16 tracks, and loads the next BGM in a thread while the old
one fades out. The port keeps that structure; only the hardware underneath is
replaced.

The sound thread runs above the game on core 0, as it must keep up with the
speaker. The game's own sound thread sleeps and wakes around the V-blank, as
on the DS.

## Save

BW2's save is 512 KB:

| Region | Offset | Size |
| --- | --- | --- |
| Main save | `0x00000` | `0x26000` |
| Backup | `0x26000` | `0x26000` |
| Extra saves | `0x4c000`–`0x7e000` | `0x32000` |
| Gifts | `0x7e000` | `0x400` |
| Gifts backup | `0x7e400` | `0x400` |
| Keys | `0x7e800` | `0x400` |

The port stores it as a raw 512 KB `.sav` file, as emulators keep them, so a
save can be copied in or out. The backup SPI service reads and writes the
file; the game's own save code is unchanged.

## Wi-Fi

BW2 uses Wi-Fi lightly: 23 call sites of `GFL_NetBoot`,
`NetSystem_CountConnected`, `GFL_NetIsWifi` and `GFL_NetIsInfrared`, plus
`DWC_`, `VCT_` and `WM_` symbols. There is no `PPW_`, `WVR_`, `SOC_`, `SSL_` or
`WCM_` in game code.

The port answers as a radio with nobody around (`port_wm.c`):

- the WM requests are carried out (initialize, enable, power, parent start,
  scan, measure channel), the shared `WMStatus` kept up to date with the
  fields Black 2's WM library reads, and each callback answered a V-blank or
  more later, in order;
- a scan always finds no parent, a connection has none to make, and every
  channel measures empty;
- `GFL_NetBoot` and `NetSystem_*` therefore see no one connected, and
  `GFL_NetIsWifi` and `GFL_NetIsInfrared` stay FALSE.

This keeps the game's main loop and its memory-priority logic working. Real
Wi-Fi (and infrared) is a later milestone; DWC is not run.

## Build and toolchain

The port build uses devkitARM:

```text
-march=armv6k -mtune=mpcore -mfpu=vfp -mfloat-abi=hard -mtp=soft
-mword-relocations -ffunction-sections -D__3DS__
```

and the port C flags:

```text
-std=gnu99 -fgnu89-inline -fno-strict-aliasing -fno-short-enums
-fsigned-char -fwrapv -fno-aggressive-loop-optimizations
-fno-delete-null-pointer-checks -O2 -g
```

The link uses `-specs=3dsx.specs -lcitro3d -lctru -lm`, and
`-Wl,--allow-multiple-definition`: the game's TwlSDK carries a DS
`DSP_WriteProcessPipe` and libctru the 3DS's, and the port wants libctru's
for NDSP (the game's camera DSP isn't reachable in DS mode). The output is a
`.3dsx` for the Homebrew Launcher, and optionally a `.cia` forwarder.

The ARM7 sound driver in `port/nitro/arm7/` is built a second time with
`-DSDK_ARM7` and pret's headers, and its globals renamed `N7_*` by
`objcopy --redefine-syms` (one mapping generated from all its definitions).
The host build skips it and links a silent stub.

A clean `make -C port TARGET=3ds -j8` builds and links
`port/build/3ds/game/Black-And-White-2-3DS.3dsx`; `python3 configure.py && ninja` still
checks both ROMs byte for byte. The ROMs are the build's own check; the
program's behaviour is verified in Azahar (see below).

### Build environment

When devkitPro is installed somewhere other than `/opt/devkitpro`, set
`DEVKITPRO` explicitly:

```sh
export DEVKITPRO=/path/to/devkitpro
export DEVKITARM=$DEVKITPRO/devkitARM
export PATH=$DEVKITARM/bin:$DEVKITPRO/tools/bin:$PATH
```

That install has devkitARM 16.1.0, libctru, citro3d and the tools the port
needs (`picasso`, `3dsxtool`, `smdhtool`, `bin2s`, `3dslink`). The port's
`common.mk` reads `DEVKITARM` and `DEVKITPRO` from the environment, so the
exports above are enough; no edit to the Makefiles is needed.

### Testing on real hardware

The port is also tested on a real 3DS; the loop is the same as Azahar's, with
the build over the network instead of a copied file:

```sh
# 1. the program
make -C port TARGET=3ds -j8
# -> port/build/3ds/game/Black-And-White-2-3DS.3dsx
#    Copy it to sdmc:/3ds/Black-And-White-2-3DS/ and put your own .nds
#    anywhere on the SD card: the program's file browser picks it at the
#    first start. Steps 2-3 are the old data-pack way, optional.

# 2. (optional) the data pack, into port/build/pak/ (never committed)
make -C port TARGET=3ds pak ROM="Pokemon - Black Version 2 (USA, Europe) (NDSi Enhanced).nds"
# -> black2-nitrofs-1.pak (284,349,268 bytes for Black 2) and manifest.json
#    (White 2: BUILD_ID=white2-nitrofs-1; `stage` copies the pack under the
#    name the program opens, and the program reads its build ID)

# 3. copy to the SD card, in the same folder:
#    sdmc:/3ds/Black-And-White-2-3DS/Black-And-White-2-3DS.3dsx
#    sdmc:/3ds/Black-And-White-2-3DS/black2-nitrofs-1.pak
#    sdmc:/3ds/Black-And-White-2-3DS/manifest.json
#    sdmc:/3ds/Black-And-White-2-3DS/black2.sav   (optional: an existing raw 512 KB save)
#    (`make -C port TARGET=3ds stage` puts these in port/build/sd, ready to copy)

# 4. run it, either from the Homebrew Launcher or over the network
3dslink -a <3ds-ip> port/build/3ds/game/Black-And-White-2-3DS.3dsx
```

The program writes `sdmc:/3ds/Black-And-White-2-3DS/log.txt` (buffered and
written once a second, so a crash loses at most the last second), keeping the previous run as `log-prev.txt`. The log starts
with the data pack it opened and what the port did; a game that stops making
frames for ten seconds is reported there. A crash before the program starts
is read from the 3DS's error screen or from `3dslink`'s output.

The data pack is private. `port/build/` and `*.pak`/`*.sav` are in
`.gitignore`; no ROM data is committed or uploaded.

### Testing in Azahar (no hardware on this machine)

With no 3DS at hand, the emulator test loop is Azahar (the flatpak), driving
the same debug build:

```sh
# run the debug build from the SD card the emulator sees
SD=$HOME/.var/app/org.azahar_emu.Azahar/data/azahar-emu/sdmc
env QT_QPA_PLATFORM=xcb flatpak run org.azahar_emu.Azahar -w "$SD/3ds/Black-And-White-2-3DS/Black-And-White-2-3DS.3dsx"

# the window's picture (X11 capture; Azahar's own screenshot key often
# doesn't land through xdotool)
import -window "$(xdotool search --name Azahar | head -1)" /tmp/opencode/shot.png
```

and the port's log is the same `sdmc:/3ds/Black-And-White-2-3DS/log.txt`, readable on the
host through the flatpak's data directory. Azahar's own log is
`~/.var/app/org.azahar_emu.Azahar/data/azahar-emu/log/azahar_log.txt`.

**Closing Azahar** must use the kill script, not a blanket `pkill -9 bwrap`:
Azahar's sandbox wrappers are named `bwrap`, and so are Chromium's — a sweep
over every `bwrap` kills the browser along with the emulator. For the
emulator itself the reliable one-liners are by PID, or through flatpak
(neither can match anything else):

```sh
for pid in $(pgrep -x azahar); do kill -9 $pid 2>/dev/null; done
flatpak kill org.azahar_emu.Azahar
```

Never `pkill -f azahar` or `pgrep -f "...azahar..."`: `-f` matches the
full command line, and since the command's own text contains "azahar", it
matches your own shell and kills it too (the shell dies with 137/143 —
the footgun, not the emulator). `pgrep -x` matches only the exact process
name. The script
kills the `azahar` binary by name, then only the `bwrap`,
`azahar-launcher` and `zenity` processes whose command line mentions azahar,
sweeping a few times (the kills unwind through bwrap's layers slowly):

```sh
# (kept at /tmp/opencode/kill-azahar.sh)
for w in $(xdotool search --name "Azahar" 2>/dev/null); do xdotool windowclose "$w" 2>/dev/null; done
sleep 4
for p in $(ps -eo pid,comm | awk '$2=="azahar"{print $1}'); do kill -9 "$p" 2>/dev/null; done
for i in 1 2 3 4; do
    for p in $(ps -eo pid,comm,args | awk '$2=="bwrap" || $2=="azahar-launcher" || $2=="zenity"' | grep -i "azahar" | awk '{print $1}'); do kill -9 "$p" 2>/dev/null; done
    sleep 2
    [ -z "$(ps -eo pid,comm,args | awk '$2=="azahar" || (($2=="bwrap" || $2=="azahar-launcher" || $2=="zenity") && tolower($0) ~ /azahar/)')" ] && break
done
```

(`xdotool windowclose` alone isn't enough: Azahar ignores SIGTERM, so the
binaries get `-9`.) No more than one Azahar instance at a time (two
instances on the emulated GPU corrupt each other's rendering: the title's
picture changed between a doubled and a clean run).

**The ground truth in melonDS.** The title's rendering is checked against
melonDS (the flatpak `net.kuribo64.melonDS`) running the matching
`build/pokeblack2_us.nds` with the port's raw save (`black2.sav` copied
beside the ROM). melonDS renders on Wayland, so X11 tools don't see its
window; `spectacle -b -n -f` captures the whole desktop (dual monitors:
the emulator window is on the left), and the DS screens are extracted from
the capture by their known position. The title's phases, as measured in
256x192 pixels (blue = b>r+20 and b>g+20, gold = r>150, g>100, b<100,
white = all >200, black = all <40):

- stable title (the loop's settled frame): blue ~3500, gold ~1500,
  white ~9000, black ~29700;
- the lightning flash (one loop): white ~24800, black ~23600.

The port's CPU-rasterizer title matches these (gold ~3400, black ~45%);
the GPU path's does not yet (see M3's known issues). The emulator can be
slowed down for the brief phases: `TargetFPS = 8.0` in melonDS.toml (kill
the process before editing: melonDS rewrites its config on exit).

### The HOME Menu version (`.cia`)

`makerom` wraps the same program as an installable title. The title ID is
`000400000B2D5000` (unique ID `0xB2D50`, the homebrew range) and the settings
are in `port/game/cia/pokebw2.rsf` (the 64 MB memory mode an Old 3DS has; the
New 3DS's larger mode, 804 MHz and L2 cache as its extension).
`port/tools/build_cia.sh` makes it from the 3DS build, with `makerom` and
`bannertool` on the `PATH` (or named by `MAKEROM` and `BANNERTOOL`):

```sh
make -C port TARGET=3ds -j8
sh port/tools/build_cia.sh            # the flat banner: port/game/cia/banner.png
sh port/tools/build_cia.sh black2.nds # the animated 3D banner, from your ROM
# -> port/build/3ds/game/Black-And-White-2-3DS.cia; install it with FBI
```

The public `.cia`'s icon is libctru's default and its flat banner's sound is
silent; made with your ROM, the icon is the game's own (the DS's cartridge
icon) and the 3D banner plays the title screen's Kyurem cry. The flat banner
is the project's own art (the vortex and the title,
`port/tools/banner3d/dev/make_flat_banner.py`). The 3D banner
([port/tools/banner3d](../port/tools/banner3d/README.md)) is the story
cutscene's Kyurem, read from your ROM when the `.cia` is made (Black Kyurem
from Black 2, White Kyurem from White 2), crouching, lunging and rearing up on
a turntable in front of the vortex. `make_banner.py` makes it with Python alone and can also
put it into an existing `.cia` (the release's), so players don't need a build
environment: `python3 port/tools/banner3d/make_banner.py your.nds
Black-And-White-2-3DS.cia`. Its README lists what the HOME Menu needs, each
learnt from a frozen or crashed HOME Menu on hardware.

The `.cia` contains the port's program (the game's compiled code), not the
ROM's data: it still reads the private pack from `sdmc:/3ds/Black-And-White-2-3DS`.
With the 3D banner it also holds the game's Kyurem model, cry and icon, so that
one is for your own use: do not share it. Like the data pack, `.cia` files are gitignored.

### The debug harness (`PORT_DEBUG=1`)

For the hardware test loop there is a second build that carries an in-game
debug harness (`port/game/app/debug/`), compiled only when `PORT_DEBUG=1`:

```sh
make -C port TARGET=3ds PORT_DEBUG=1 program
```

A release build (`PORT_DEBUG=0`, the default) compiles every hook to nothing,
so the harness costs the game no performance. The harness, documented in
`port/game/app/debug_debug.h`:

- an HTTP console on the 3DS itself (port 8080), so the PC can pull the log,
  captures and snapshots and push scripts, recordings and a new build without
  the user switching to ftpd: `GET /log`, `GET /snapshot.bin` (main memory,
  I/O registers, VRAM, palettes, OAM and the two pictures in one file, with a
  BMP pair), `GET /input.bin`, `PUT /cmd.txt`, `PUT /input-play.bin`,
  `PUT /app.3dsx`, `GET /restart`;
- input recording (`PORT_PAD_RECORD=1`, or the `record` command) and playback
  (`input-play.bin`, or `PORT_PAD_PLAY=1`): one 12-byte record per game frame
  (buttons, touch, frame number), looped when played, written and fetched
  over the console;
- `cmd.txt` scripts run on the running game: `press KEYS [N]`, `tap X Y [N]`,
  `wait N`, `snapshot`, `record`, `play`, `mark TEXT`, `gxtrace [N]` (a GX3D
  command trace to the log), `restart`, `exit`;
- periodic frame captures (`PORT_FRAME_DUMP=1`, default in debug builds):
  a BMP of each screen every 600 frames;
- a self-restart: `PUT /app.3dsx` uploads a new build and `GET /restart`
  relaunches it through Rosalina's `hb:ldr` (the Homebrew Launcher's loader,
  so the debug build is run from hbmenu; without Rosalina it exits to the
  menu instead).

Switches live in `sdmc:/3ds/Black-And-White-2-3DS/env.txt` (`PORT_NET_SERVER`,
`PORT_NET_PORT`, `PORT_FRAME_DUMP`, `PORT_PAD_RECORD`, `PORT_PAD_PLAY`,
`PORT_GX_TRACE`, `PORT_FBTEST_BARS`, `PORT_GPU`, `PORT_GPU_AB`,
`PORT_GPU_FREEZE`, `PORT_GPU_BATCHLOG`, `PORT_GPU_SKIPTEX`), one `NAME=VALUE`
a line, read at launch (before the port's start-up reads: `Debug_EnvLoad`).
On the console's Wi-Fi the PC reaches the console at `http://<3ds-ip>:8080/`.

### The console test loop (2026-11-13)

The debug harness's console ran into three real-console problems, in order:

- **The game's own `exit()` won the link.** MSL's `exit.c` is the DS's exit:
  it neither calls the atexit functions nor stops, because a DS has no process
  to end. The 3DS does: on close, `main`'s `exit(0)` just returned, and the
  main thread fell into the stall counter and looped, logging "closed from the
  HOME menu" hundreds of times until the OS killed the app. `exit.c` is now in
  `MSL_SKIP` (port/libs/Makefile), so newlib's `exit` (`svcExitProcess`)
  serves every caller. The release build keeps the game's Wi-Fi functions;
  only `exit` is the C library's.

- **The game's own `socket()`/`bind()`/`send()`/`recv()` won the link**
  (libdwc's DS socket emulation, from `gsPlatformSocket.c`), so the console
  was calling dead DS stubs instead of the 3DS's soc service — `socket()`
  failed with `ENOENT` forever. Debug builds now link `-lctru` before the
  whole-archive game libraries with `--allow-multiple-definition`, so
  libctru's real sockets win; the release build keeps libdwc's.

- **An app must bring the console's Wi-Fi up itself.** `bind()` succeeds
  without a link, but no packet flows. The console now follows ftpd's proven
  sequence: `acInit`, an ACU default config connected with
  `ACU_ConnectAsync`, `ACU_GetWifiStatus`, then `socInit` with a 1 MB context,
  `aptSetSleepAllowed(false)` and `NDMU_EnterExclusiveState` + `NDMU_LockState`
  to keep the link awake. Every step logs its result code as `[debug] net ...`.

- **The HTTP parser crashed on the first request** (Luma dump: data abort at
  `dfar=0x2`, in `handle()`'s header loop). The for-loop's init
  `line = strstr(req, "\r\n") + 2` dereferenced `NULL+2`: the guard now
  rejects the request first, and the request line is logged on arrival.

With the console up, the loop is: `GET /log`, `GET /snapshot.bin`,
`PUT /cmd.txt` (presses, taps, `snapshot`, `record`, `play`, `mark`,
`gxtrace N`), `PUT /input-play.bin` (looping replay), `PUT /app.cia` +
`GET /install` (self-install and reboot), `GET /crash.bin` (its own Luma
dumps). The hbmenu path stays broken on this console (Luma's own loader
crashes in its LZSS decompressor before the game runs — a console-side
hbmenu/Luma issue), so the game runs as an installed CIA.

### The geometry stream's bare register writes (2026-11-13)

The console's title screen and menus were garbled (matrices saturated at
2^31). The chase, in order:

- **The clip read-back was never served** (fixed): `G3X_GetClipMtx`/
  `G3X_GetVectorMtx` now sync the engine first, and the game thread's
  shadow applies every command (direct writes and partial FIFO packets
  included), so the registers hold what the game asked for.
- **The real bug: bare geometry register writes were lost.** The game sends
  most commands through buffers (`MIi_CpuSend32`, trapped), but ~100 sites
  write the command ports directly (`reg_G3X_GXFIFO = ...`,
  `reg_G3_MTX_MODE = ...` in NODEMIX, the billboards' packed words,
  `G3_Rot*`, the gx.h immediates). Each DS store executes a command; the
  port's I/O region is plain memory, so only the last value survived and
  the orphaned parameters that followed were decoded *as commands* -
  misaligning the whole stream. Timing-dependent, which is why the
  emulator and the console disagreed. Fix: `GX_FIFO_WORD`/`GX_CMD_WRITE`
  macros in gx.h route every bare store through the port engine, in order;
  the MWCC build expands them to the original stores (both ROMs still
  match). The port's MI copy/send functions dispatch geometry-port
  destinations too.
- Result on hardware: triangles 5K -> 300K+ per 120 scenes, degenerate
  500K -> ~500, stack errors -> 0, and the projection matrix is a real
  perspective again.

### The first visible 3D (2026-11-13)

The 3DS had no rasterizer behind `NitroPort_Gx3dAcquireImage`, so the 3D
never reached the 2D picture (top screen black or whatever the layers
showed). The port's reference software rasterizer
(`port_gx3d_raster.c`) now runs on the 3DS too: `render_host()` draws the
latest scene on demand on the game thread. It is the temporary CPU backend;
the PICA GPU renderer takes its place, and the rasterization moves off the
game thread (the weak `NitroPort_Gx3dScenePublished` hook on the geometry
thread is where it goes).

### Azahar showed black while the port's picture was right (2026-11-14)

The window stayed black for three separate reasons, found in order:

- **The blit's stride.** `gfxGetFramebuffer` gives width 240 (the memory
  runs) and height 400/320, not the screen's 400/320. The blit used the
  height as the stride and centred with the width, writing outside the
  buffer (millions of `UnmappedAccess` in Azahar). The stride is 240 and the
  upper screen centres at x = (400-320)/2 = 40.
- **The right eye.** In 3D mode libctru's swap presents the right eye's
  address; Azahar's non-stereo display takes that buffer. With the slider
  at 0 the port only blitted `GFX_LEFT`, and the unwritten right eye stayed
  black. Both eyes are now blitted every frame (the same picture when the
  slider is down).
- **Timing, not presentation.** Once both were fixed, the movie was visible
  in the window; the black screenshots left were the game's own pre-movie
  black phase and the post-stall frozen frame (the stall below).

The debug harness's `PORT_FBTEST_BARS=1..4` framebuffer tests in
main_3ds.c isolate the presentation (colour bars, corner squares, per-eye
colours); `Debug_FrameFb` dumps the presented framebuffer beside the port's
own picture (the BMPs) so the two can be compared.

### The boot stalls at the intro movie's end (2026-11-14)

The movie played, then the game stood still on a black screen with its
sound stream reading on. The stall detector's tell-alls
(`[alarm] 127 replies queued`, the prio-4 thread `[thread] ... state 0`,
`[spin] 0`, `[vcnt] 0`, the walked `[stack]`s) showed the deadlock: the
game arms a sound alarm and waits in a bare loop for its callback, while
its worker sleeps on `OS_SetAlarm`-driven TIMER1; the port only delivered
alarm replies and advanced the timers from the frame hook, which the game's
loop never reaches. `NitroPort_StallPump` (see the frame model above) fixed
it: the title screen now comes up. A stall also resets the game (an
in-process reset), which skips the movie the next time around.

### The rasterizer goes fixed-point (2026-11-14)

The port's reference software rasterizer (port_gx3d_raster.c) spent ~253 ms
a scene on the console: its inner loop was double precision, and the 3DS's
ARM11 has no double hardware (each operation went through the soft-float
library). The hot loop is now all fixed point:

- the screen coordinates stay the vertices' 16.8;
- the barycentrics are edge functions scaled by 2^29/area, stepped by
  additions a pixel;
- the depth and vertex-colour interpolations are incremental planes;
- s/w, t/w and 1/w are 2^18 planes, stepped by additions;
- the two perspective divisions happen every 8 pixels with a linear
  interpolation between (the DS hardware's own rate), one add a pixel.

The geometry thread's rasterization publishes through the weak
NitroPort_Gx3dScenePublished hook, so the game thread never pays for it.
Expected on the console: roughly a third to a fifth of the old time
(the emulator's JIT tells less: its divisions are host-native, so it
prefers the per-pixel divides - 174 ms vs 242-267 ms there).

### The title bottom's "blown out" look (2026-11-14)

The title's Kyurem renders white-on-white: the model's palette is
legitimately near-white (73ff 5bdf...), the scene's four lights are all
white, and the capture blends the 3D with the previous frame at 12:4. The
texture data and palettes are present and correct in VRAM (verified by the
[swtex] dumps); the port's rendering of the title (dark backdrop, shaded
model, blue sub-layer text) matches in the emulator. The console's
all-light snapshots were the title's white flash moments or the later
start-menu/town stages, not the steady state.

### The rasterizer's two real bugs: steps and signs (2026-11-14)

The field's "black screen with a few random polygons" and the title's
"rendering badly" turned out to be the same two defects in
port_gx3d_raster.c, found by replaying the exact integer arithmetic on a
logged triangle (the console's [swdbg] t0):

- **The per-pixel barycentric steps were 256x too small.** `dux =
  (E0x*invScale)>>8` is the step per sub-pixel (px advances 256 sub-pixels
  a pixel), but the loop adds it once a pixel. The inside test therefore
  barely changes across a row: a triangle only drew where the test happened
  to pass at its bounding box's corner, i.e. as depth-tested fragments of
  the box. The title's model drew as those fragments ("badly rendered"),
  and the field's triangles almost never drew at all ("black with random
  polygons").
- **The barycentric signs were inverted.** The edge functions satisfy
  e0+e1+e2 = -area, so inside a triangle u,v,w = -(barycentrics) * 2^29
  for both windings; the derived w = 2^29-u-v compounded the error. (An
  earlier "613 CW / 321 CCW" field analysis was wrong: its scene parser
  read each vertex's s/t floats as its x/y. The winding is not the issue -
  the DS draws both windings when culling is off, and with the signs fixed
  the same code serves both.)

The fix (port_gx3d_raster.c): the true barycentric is b = -e/area, so

    u0 = -((e0*invScale)>>8), v0 = -((e1*invScale)>>8), w0 = 2^29-u0-v0;
    dux = -(E0x*invScale)      (a pixel's step: 256 * 2^29/area = invScale);

and the same for the other steps. This is verified against the logged
triangle before going on the console.

Verified in Azahar (2026-11-14): the title's scenes went from 3.4K to
92K pixels drawn (27x, the model's real coverage), the top screen from
96.4% black to a fully rendered scene (99.9% non-black, 1089 colours),
and the title Pokémon draws as a structured model on both screens. The
field scene, replayed with the fix offline, goes from ~4.5K to 179K
pixels across 917/942 triangles.

### The field loads, then the town's start freezes (2026-11-14)

With V-count held in its 192-200 window during the V-blank interrupt (the
MCSS load gate, nitro_port.h), the game got past the field for the first
time on the console: the field rendered (942..1532 tris, a moving camera),
the town's starting sequence played, and its dialogue file opened
([msg] arc 3 file 169 ... lang 0). The game then froze on the same
89-triangle loading screen as before, with no crash and no further
port-side activity (no new [snd] stream, no more [msg] work) - a second
wait, distinct from the MCSS gate. Suspects, to be told apart by the next
build's logging:

- the game's main loop polling GX_GetVCount() for the 192-200 window
  outside the V-blank interrupt (the pin makes that window unobservable
  outside it - V-count jumps from 192 past 200 once the handler returns);
- an ARM7 mailbox condition the sound stub answers incorrectly for this
  sequence (the town is where its music stream would start);
- another V-blank TCB gate in game code the port's V-blank emulation
  doesn't reach.

The next build logs: the last sound-driver commands (a ring, dumped when
the stall detector fires), the V-count and scene serial at the stall, and
a [vcnt] histogram of the V-count values the game observes between frames.
These say which of the three it is, in one frozen session.

### The title Pokémon's stylized look (done 2026-11-14)

The title's DISP3DCNT is 0x3019: textures on, **toon shading** (bit 1 = 0,
not highlight), alpha blending (bit 3), and **anti-aliasing** (bit 4) on;
edge marking (bit 5) and fog (bit 7) are off. The model's vertices are
pre-lit (the game sends 0x7fff whites and 0x5b1f blues through COLOR
commands - `shade()` never runs for it), so everything about the Pokémon's
stylized look comes from the two per-pixel effects, now done. Both have exact
GBATEK semantics, below.

**Toon table (done).** With DISP3DCNT bit 1 = 0, each polygon's vertex
colour goes through the 32-entry TOON_TABLE (0x4000380-0x40003BF, RGB5
entries; already captured in scene->regs3d at offset 0x60-0x9F). The
vertex colour's **red channel is the index for all three channels**
(GBATEK: Rs=ToonTableRed[Rv], Gs=ToonTableGreen[Rv],
Bs=ToonTableBlue[Rv]); the result then modulates the texel, in 6-bit space
(the DS expands 5-bit values to 6 bits as X>0 -> X*2+1):

    R = ((Rt+1)*(Rs+1)-1)/64, and so on.

`port_gx3d_raster.c` does this for `POLYGON_ATTR`'s polygon mode 2 (toon),
textured and untextured.

**Highlight shading (done, same switch).** DISP3DCNT bit 1 = 1 uses
the same table but adds its entry after the blend (GBATEK):

    R = ((Rt+1)*(Rs+1)-1)/64 + Rs, truncated to 63.

The title uses toon (bit 1 = 0), so highlight is for other scenes; the same
code path does it.

**Anti-aliasing (done).** DISP3DCNT bit 4 makes the **edges of opaque
polygons** translucent - a coverage-based partial alpha along the polygon
edges, not on interiors, not on translucent polygons. At an inside pixel
where the nearest barycentric is < epsU (the sliver the rasterizer's edges
are expanded by), the pixel's alpha becomes 31 * barycentric/epsU instead of
the polygon's alpha, feeding the existing alpha-blend path (bit 3) and the
compositor's blend with the 2D behind it.

Expected result now that both are in: the title's Kyurem gets its
dark-outlined, toon-shaded look (the table maps the lit whites and blues to
the game's stylized shades; the AA softens the silhouette). The model's shape
itself is fixed by the rasterizer repair above (verified in Azahar: 92K
pixels drawn a scene, a structured model on both screens). Everything else
about the title (textures, palettes, the capture blend, the 2D layers) is
already verified correct on the console. The effects are not yet verified on
hardware.

### The 3D pipeline on the console (2026-11-13)

The boot logo rendered nothing (top screen black; `[gx3d]` showed ~92% of
vertices with `w<=0` and 99% degenerate polygons). The chase, in order:

- **The matrix stack's projection entries were wrong.** GBATEK (confirmed by
  melonDS's GPU3D): on the projection (and texture) stacks, STORE/RESTORE
  always run and ignore the offset, and PUSH/POP always run with the pointer
  masking around, setting the error flag only when the level is wrong. The
  port refused those ops on nonzero offsets, so the game's projection (which
  NNS_G3d stores/restores with its slot ids regardless of mode) drifted into
  garbage. `matrix_stack` now mirrors the hardware exactly. Stack errors in a
  boot fell 1230 -> 266.
- **A command trace** (`NitroPort_Gx3dTrace`, armed by `PORT_GX_TRACE=N` or
  the `gxtrace` command) logs matrix ops with their parameters and results,
  vertices with source and clip coordinates, and the raw FIFO words, as
  `[gxtr]`/`[gxraw]` lines. The stream is the game's real FIFO stream
  (NNS_G3d packs up to four commands per word; the decoder unpacks them as
  the hardware does).
- With the matrices right, the remaining garbage was **stale read-backs**:
  the game's skinning (sbc.c's NODEMIX) sends matrix commands and then reads
  the clip matrix back (`G3X_GetClipMtx` -> `NitroPort_Gx3dSyncResults`) to
  cache each joint's transform, per joint. The sync only rebuilt the clip;
  it never waited for the geometry thread, so the game read a stale matrix
  and baked it into its joints, saturating its own position matrix over
  time. `NitroPort_Gx3dSyncResults` now drains the thread first. Result on
  the boot/title scenes: surviving triangles 5k -> 26k per 120 scenes,
  `w<=0` vertices 92% -> ~9% (the remainder are genuinely behind the
  camera), degenerate polygons 99% -> 5%.

- **The clip read-back was never served.** The game's skinning (sbc.c's
  NODEMIX) and billboard paths send matrix commands by *direct register
  writes* and then read the clip/vector matrix back
  (`G3X_GetClipMtx`/`G3X_GetVectorMtx` from registers 0x640/0x680) to cache
  each joint's transform. The port's design expected those calls to sync the
  engine (`NitroPort_Gx3dSyncResults`), but nothing called it, and the game
  thread's shadow of the engine saw only whole FIFO packets, never the
  direct writes nor packets that straddled a FIFO call. The game read stale
  or garbage matrices and baked them into its joint caches, saturating its
  own matrices (`2147483647` everywhere on the console; the title screen's
  logo and menu graphics garbled or missing). Fix: `G3X_GetClipMtx`/
  `G3X_GetVectorMtx` sync first (SDK_PORT_3DS), the shadow now applies
  *every* command (direct writes and partial packets too), and the sync
  drains the geometry thread and adopts its state.

The 3DS-side display path now works end to end, on the CPU:

- **The software rasterizer runs on the 3DS**: `render_host()` in
  port_gx3d_image.c draws the latest scene on demand (the port's reference
  rasterizer), publishing the RGB555+alpha image the 2D compositor blends
  into the picture. It is the temporary CPU backend; it takes ~260 ms a
  frame on the console (946 tris, full screen) - the PICA GPU renderer
  takes its place, and the rasterization moves off the game thread.
- **The display capture works**: `NitroPort_CaptureEngineA` implements
  DISPCAPCNT (mode A/B/AB with the 2D+3D source), the game's dual-3D
  display trick. The title screen's shimmer blend, and the town scenes,
  render through it.
- **Known rough edges**: the 3D's textures don't sample yet on the 3DS
  (the scenes render flat: the title/town look washed out - the 3D clear
  colour fills the screen); the captured image's sub-BG view mirror only
  covers the game's double-buffer scheme, not every use.

### First hardware test (2026-11-13)

The first run, from the `.cia`, stopped with an ARM11 data abort inside
`__fill_mem` (MSL's `memset`), at the first instruction of the function. The
stack dump showed thousands of identical `memset` frames and the stack pointer
at `0x08000008`, one word above the faulting address `0x07fffffc`: a stack
overflow from **infinite recursion**.

The cause was GCC's loop idiom recognition: the byte-fill loop at the end of
`lib/msl/src/mem_funcs.c`'s `__fill_mem` was rewritten by GCC into a call to
`memset`, and `memset` calls `__fill_mem`. MWCC does not do this, so the
decompilation's C is correct for the matching build; the port builds the same
file with GCC. `__fill_mem` now carries
`__attribute__((optimize("no-tree-loop-distribute-patterns")))` under
`SDK_PORT_3DS`, which keeps the bytes written one at a time. The crash dump is
in `/luma/dumps/arm11/crash_dump_00000004.dmp`.

The second run got further, to the program's first `fopen` (the log file), and
stopped in libctru's `_archiveMountDevice` at a write to address 0: `malloc`
had returned NULL. The ELF's `malloc` was MSL's `alloc.c`, which allocates
from the game's OS heap with `OS_CURRENT_HEAP_HANDLE` — a handle libctru's
threads don't have. libctru's SD mount calls `malloc` too, and got NULL. MSL's
`alloc.c` is now left out of `libmsl.a` like its file I/O, so newlib's
`malloc`/`free` serve the program and libctru; the game's own code allocates
from `GFL_HeapAllocate`, not `malloc`. The retest is next.

The game's C is nearly GCC-clean:

- 6 pragmas;
- one `asm` function (`ArchiveMoveImageTop` in `src/gfl/arc_tool.c`);
- one `__attribute__` in `include/types.h`.

The libraries contain MWCC `asm` functions in 34 files (most in
`lib/nitro`, a few in `lib/twl`, none in `lib/nnsys`). The port replaces those
with C versions behind `SDK_PORT_3DS`, as the reference port does.

## BW2-specific differences from Platinum

| | Platinum | Black 2 / White 2 |
| --- | --- | --- |
| Entry point | `NitroMain` | `main()` in `src/system/main.c` |
| Frame wait | `OS_Halt` | `OS_WaitIrq(TRUE, OS_IE_V_BLANK)` |
| Overlays | fewer | 344, 260 with code |
| SDK sources | fetched by bootstrap | in-tree `lib/nitro`, `lib/nnsys`, `lib/twl` |
| ROM | DS | NDSi-enhanced |
| Heap | Platinum's | DS `0x1a3e00`, DSi `0x48ae00` |
| Save | Platinum's | 512 KB, extras from `0x4c000` |
| Graphics | no display capture | display capture, mosaic, dual 3D |
| Wi-Fi | heavier | light, deferrable |
| Overlay IDs | linker symbols | linker symbols, 344 of them |

## Risks and open questions

1. **`ov169` placement.** Its code runs from VRAM at `0x06898020` (the LCDC
   VRAM at `0x06800000` plus `0x98020`). The port links it into the program
   like the others; its label address only has to be distinct and in the main
   region for the collision check. Investigate before finalizing the overlay
   table.
2. **Overlay count and memory.** 344 overlays linked into one program is a lot
   of code (3.27 MB). The 3DS can hold it, but the linker and the overlay table
   must be checked on both a 3DS and a PC build.
3. **64-bit pointers.** The PC test build uses 32-bit pointers to match the
   DS. The 3DS is 32-bit, so this is only a PC concern. The SDK's structures
   still assume 4-byte pointers; the port must not compile them for a 64-bit
   host without the 32-bit target.
4. **Heap size.** The DS arena is about 1.7 MB. BW2's field and battles may
   need more than Platinum's. Measure the game's peak allocation before
   enlarging the arena.
5. **Display capture (resolved).** `NitroPort_CaptureEngineA` draws the 2D+3D
   composite into the LCDC VRAM; the sub engine's bitmap BG shows it.
6. **Mosaic (resolved).** BG mosaic (text and affine) and OBJ mosaic are in
   `port_render2d.c`.
7. **Dual 3D (resolved).** Both engines are drawn; the display capture puts
   engine A's composite on engine B's bitmap.
8. **Wider screen (partly).** The DS picture is scaled 1.25x. The wider
   320-DS-pixel canvas with BW2's window anchors and screen splits is not
   done.
9. **Wi-Fi (resolved as a virtual radio).** `port_wm.c` answers the WM
   requests with nobody around; DWC and infrared are not implemented.
10. **Audio sync (resolved).** The original ARM7 sequencer runs on the
    corrected 5.2095 ms tick (`SND_PROC_INTERVAL`).
11. **Save compatibility.** The raw 512 KB save must match the DS layout
    exactly, including the gifts and keys regions outside the main save.
12. **ROM data licensing.** The pack is built from the player's own ROM and is
    never committed. The repository ships only the port's code.
13. **The Rosalina menu doesn't close (open, small).** Reported by the user on
    the console, 2026-11-28 (build `2026-11-28-flight7-release`): L+Down+Select
    opens Luma's Rosalina menu over the game, but it can't be closed again.
    The HOME menu and closing the lid work (the suspend gate). Rosalina pauses
    the game's threads without APT telling the game, so the gate doesn't run:
    likely suspects are the frames-in-flight swap thread, the GPU queue
    kept running, or a thread spinning at a high priority (the helper's
    0.1 ms spin) while Rosalina waits for the GPU or a core. Not looked into
    yet; the log shows nothing.

## Verification

The port must not change the matching build:

- `python3 configure.py && ninja` still produces both ROMs byte for byte;
- `tools/decomp/check_style.py` passes on any changed C;
- the port build compiles the game and the three SDKs with devkitARM;
- the program boots to the title screen, reads its data pack, saves and
  reloads;
- the frame hook reaches 60 FPS in the field, stereo 3D works, and the screens
  fill the 3DS display.

The matching build and the port build share the same source tree, so a port
change is only safe if it is inside `SDK_PORT_3DS` or in `port/`.

## The title Kyurem's brown body (2026-11-24, fixed)

The title screen's Kyurem rendered brown where the DS draws it navy. The same
held frame through both renderers (`gpu 0`, then `gpu 1`) showed the CPU
rasterizer painting the body correctly, so the DS data was right and the fault
was in the PICA path.

**Two channel-order faults, which had been cancelling each other:**

1. The colour attribute's four bytes are read **red first** (RGBA), but
   `write_color` in `port_gx3d_vertex.c` wrote the RGB555's high five bits
   (blue) into the first byte.
2. The PICA colour buffer is **ABGR**, but `publish()` (and `AbGpuPixel`)
   decoded it as alpha, red, green, blue.

Probing a body pixel (`PORT_GPU_PROBE=240,55`) gave the CPU's triangle, its
white vertex colour, its texel `7f77` (DS RGB555: red 23, green 27, blue 31),
and the PICA's word `BDDEFFFF`. The bytes of `BDDEFFFF` are alpha ff, blue ff,
green de, red bd -- the CPU's colour in ABGR order.

The two faults cancelled for the title's crystals: their saturated vertex
colours were swapped by the first fault and swapped back by the second, so the
screen looked right. Kyurem's vertex colour is white, so the vertex swap did
nothing to it, and the published buffer's red/blue swap alone turned its navy
skin brown. The sky and the purple flecks on the ice were the same story.

**The fix, verified on one held frame with `vswap`:** vertex colours write red
in the third byte (`write_color`), and the published buffer decodes ABGR.
Measured against the reference crop: mean absolute error 0.230 before, 0.214
after, warm (brown) pixels 1257 -> 0, blue pixels 13940 -> 18612. The bottom
screen's logo, drawn by the 2D path, is unchanged.

`NitroPort_Gx3dSetColorSwap` and the `vswap N` debug command remain to
photograph the other order on a held frame; the correct order is the default.
`quad()` in `port_compose_pica.c` still writes red first, but its compose quads
use white or black tints, where a red/blue swap is invisible; a coloured quad
there would need the same change.

**Driver lesson:** the `skiptex` script must wait for `cmd.txt` to be removed
before writing the next snapshot. Writing the snapshot straight away made the
poll loop miss the `skiptex` line, and an earlier "no single texture carries
the brown" result came from exactly that race. `PORT_GPU_PROBE` now aims the
probe at arbitrary pixels and the `[probe]` line names the triangle's texture
and palette base (`NitroPort_Gx3dRasterProbeTexture`). `PORT_GPU_LINDEC=1`
decodes textures through the rasterizer's own sampler instead of the tiled
fast decoder; it produced a pixel-identical frame, so texel extraction was
sound and the fault was not in the decoder.

### Regression and frame correspondence (same day)

The colour fix was checked against the CPU rasterizer on the same held frames,
which is the DS ground truth for the scene data:

| frame | GPU vs CPU (mean absolute error) |
|---|---|
| 800 (early 3D ice) | 5.2% |
| 2345 | 1.7% |
| 5200 | 1.1% |
| 3600 | 8.4% cross-snapshot; **1.4% same-frame A/B** (see below) |

The 1-2% agreement at 2345 and 5200, and 5.2% on an unrelated early 3D frame,
is the regression check for the global vertex/publish reorder: the two channel
orders are right across the title's 3D content, not just at one pose. Frame
3600 is an outlier because the camera is close to the model; `titlecull 1`
helps there (8.4% to 3.4%) but hurts 2345 (1.7% to 2.3%), so the cull flip
stays a diagnostic rather than a default.

A sweep of the **whole** solo-3D range (0-6800, step 100, then 800-1240 by
20) found the lit phase the earlier sweeps had missed by starting at 1700:
frames **~800-1160** and **~5300** draw Kyurem with its navy body, white-blue
ice and pale yellow face, as in the reference. Frames 1700+ are the backlit
ice-cave phase; both renderers draw the model dark there, which is the DS's
own look at those frames, not a fault.

Measured on the lit frames, the colours are close to the reference:

| | face | ice | navy body |
|---|---|---|---|
| reference | (240,230,109) | (167,232,248) | (1,37,134) |
| GPU frame 900 | (247,247,96) | (166,238,254) | (1,29,121) |
| GPU frame 1000 | (239,228,102) | (188,236,254) | (1,27,93) |

The face and ice match; the body is within the animation's own variation
(blue 92-121 across 940-5300 against the reference's 134), and frame 900 is
the closest overall. The same-frame GPU-versus-CPU comparison at 3600 is
**1.4% mean absolute error with `missing 0 extra 0`**, not the 8.4% of the
earlier cross-run snapshots: that figure compared captures taken at different
moments, and the same-frame A/B harness shows full coverage.

Two diagnostics from this round are kept: `PORT_GPU_TEXLOG=<hex>` logs the
palette entries a texture is converted with (it showed the model's 256x256
texture `0ed31000` decoding with the correct blue ramp `0000 0400 0800 0820
0c20 1021 1041 1441`), and the `[probe]` line now also names the triangle's
texture and palette. The lit phase is identified (frames 800-1160, and 5300). What remains is the
exact camera pose against the reference: the lit frames face the camera
front-on, while the reference is a three-quarter view, and the animation
turns into that view around frames 1060-1160 (where the body brightness also
rises toward the reference's). The same-frame A/B harness, not cross-run
snapshots, is the measure to use for renderer differences from here on.

### The synchronized title frame and the reference's camera (2026-11-24)

The debug hold used to set the camera and every actor once and then kept
stepping the actors in `TitleG3D_Draw`, so a "frame N" photograph showed the
camera at N but the model at N plus however long the hold had run. That is why
captures of the same frame drifted between runs and why the earlier frame-3600
figure compared two different moments. `TitleG3D_Draw` now skips the actor step
while `sDebugHold` is set. Two captures of frame 1000 in one run are
byte-identical (mean absolute error 0), and the forced frames match a natural,
unforced capture of the same part of the title (the face trajectory and the
warm/pale counts agree snapshot for snapshot).

With the hold fixed, the lit three-quarter phase is frames ~880-1160 (and
~5300 again). The colour classes at frame 960, the pose nearest the reference:

| | face | ice | navy body |
|---|---|---|---|
| reference | (240,230,109) | (167,232,248) | (1,37,134) |
| title frame 960 | (240,229,104) | (178,236,255) | (1,27,95) |

The face matches to a few units, the ice is slightly redder, and the body
follows the animation's own blue range (92-121 across 940-5300). The head at
frame 960 is still facing the camera, though, where the reference's head is in
profile facing right.

The reference is **not a frame of the Black 2 title's synchronized
animation**. Its face sits at y=0.28 with the head in profile to the right,
while every lit title frame puts the face at y=0.04-0.10 with the head facing
the camera or left; the reference's model is also smaller and its neck longer.
A background registration over the whole curve (0-6800, translation search on
the border regions) puts the reference closest to frame 2900 (mean absolute
error 21.7), where the title shows the same cave but with the model in
close-up silhouette, not the reference's distant lit pose. The title's camera
curve and model animation never combine the reference's background with its
pose, and the White 2 title is a red/orange cave with White Kyurem, so it is
not the reference either. The title's Kyurem now matches the reference's
colours and texture; the reference's exact pose/camera is from a different
scene or capture.

The White 2 check was a useful second scene: a build with GAME_VERSION=w2_us
needs the game objects rebuilt (make does not track the version define in its
timestamps), and the resulting title renders the red cave and White Kyurem
correctly, so the colour pipeline is not tuned to one title's palette. The
field/battle regression was attempted but the available save booted a new
game, so it remains the one gameplay 3D scene not yet checked.

### The LookAt regression and the title's lower screen (2026-11-24)

An experiment the same day inverted `MTX_LookAt` (`dir = target - camPos` in
place of the SDK's `camPos - target`), reading the jump from the opening
close-up to the empty cave as a camera handedness fault. It was the fault
instead: the SDK builds the view matrix's third row from the camera *towards*
the target's opposite, and the inverted matrix looked 180 degrees away. On
the title this left the lower screen showing only the pre-rendered cave: the
3D scene was being drawn behind the camera (the PICA scene dropped to 0
triangles at most held frames), and the display capture had nothing to put
over the background. `MTX_LookAt` is back to the SDK's direction, with the
old inversion kept as the `lookat` command's diagnostic (`lookat 0`).

With the SDK direction, held title frame 960 draws the lit close-up of
Kyurem that melonDS draws at the same animation frame:
`/tmp/kv/g960-pair.png` (left: inverted, cave only; right: SDK direction,
Kyurem), and the console's lower screen shows it (`/tmp/kv/held960-cap.png`).

The title's display capture does carry the 3D image: with `PORT_CAPLOG=1`
the capture logs `[swcap] title cap c033040c img ... nz 4795 full 6144 ...
3d e520 a3 1f dest e520`, i.e. alpha-31 3D pixels are written to VRAM D.
The title's lower screen is therefore the 3D over the pre-rendered
background, as on the DS.

One caution for comparisons: in Azahar the title's animation advances once
per rendered frame, and the debug build renders at 9-10 fps, so the title
reaches a given animation frame about six times later in wall time than a
60 fps emulator. Compare at the same animation frame (the `titleframe` hold,
or melonDS at the same phase), not at the same stopwatch reading; the
standing Kyurem artwork of the reference is the title's pre-rendered lower
screen (`/tmp/kv/now3.png`) and the close-up is the 3D frame 960.

The reference's full-body pose is the title's pre-rendered lower-screen art,
not the 3D curve (the earlier note that it is "not a frame of the
synchronized animation" is right for the 3D, and this is where it comes
from). The port reaches it: `/tmp/kv/now3.png` is the console at that phase,
and `/tmp/kv/ref-compare3.png` puts its lower screen beside the reference's
— same standing Kyurem, raised left wing, profile facing right, navy body,
white ice, yellow face, ice floor and crystal wall. The close-up 3D and the
standing 2D art are both matching; the earlier "no Kyurem" captures were the
inverted LookAt, or a debug hold that kept the capture on the cave frame.

### The title's phase speed (2026-11-24)

The title advances its camera by the V-blank count and its actors once per
draw, so at the console's 9-10 fps its animation runs about six times slower
in wall time than melonDS. A port-only real-time step (system-clock frames,
the title timer advanced with them) was tried and reverted: it changed the
pose sequence in a way the captures could not validate. The verified title,
with the LookAt fix alone, reproduces the reference's frames at the same
animation frame -- the lit close-up at 960 (`/tmp/kv/g960-pair.png`,
`/tmp/kv/held960-cap.png`) and the standing three-quarter pose at 1029-1149
(`/tmp/kv/fix-contact.png`), with the composed screen at `/tmp/kv/now3.png`
and the reference comparison `/tmp/kv/ref-compare3.png`.

Compare title captures at the same animation frame (the `titleframe` hold)
or against a 60 fps emulator at the same frame, not at the same stopwatch
reading. melonDS's own title at the standing pose is `/tmp/kv/mt-1.png`; its
close-ups are the captures 2-6 of that series.

### The deterministic title capture (2026-11-24)

`titlesnap <first> <last> <step>` writes the two engine pictures from inside
the title's update at each animation frame in the range, as
`snap-<frame>-top.bmp` (engine A, the lower screen) and `-bottom.bmp`, with
`[title] snap <frame>` in the log. This avoids both the window crop and the
`titleframe` hold, whose actor frame can differ from the natural one.

The 980-1220 series (`/tmp/kv/tsnap-contact.png`) is the natural standing
Kyurem: frames 980-1060 are the full body facing the camera, 1085-1170 turn
to the side, then it leaves. The best mean absolute error against
`/tmp/kv/ref-bottom.png` is frame 1020 (13600 of 65535, ~21%); the difference
is the pose -- the reference is a three-quarter profile facing right, the
title frames here face the camera -- plus the reference's promotional banner.
The port's own title matches melonDS's close-up and standing frames; the
reference's exact profile frame is not one of the sampled title frames.

### The inverted Y rotation (2026-11-24)

The C replacements for GCC in `lib/nitro/src/fx/fx_mtx33.c` had
`MTX_RotY33_` transposed against the DS assembly: the C wrote
`m[0][2] = +sin, m[2][0] = -sin`, while the Metrowerks half writes
`m[0][2] = -sin, m[2][0] = +sin` (the asm stores `sin` at 0x18 and its
negation at 0x08). X and Z match the asm; only Y was inverted. Every Euler
Y rotation was therefore applied the wrong way -- the title's camera curve
and any model posing through `MAT3_RotationEulerZYX`.

Fixed to the asm's signs. The title's Kyurem then shows the reference's
three-quarter profile: engine-A frames 940-970 (`snap-0940-top.bmp` etc.)
have the head in profile facing right, the raised wing and the angled body,
where the unfixed build had a front-facing model. The best mean absolute
error against `ref-bottom.png` improves from 13600 (frame 1020, front) to
**12722 (frame 940)**, and against melonDS's standing capture (`mtb-1.png`)
from 15840 to **12860**. The residual is the model being slightly larger
and higher than the reference, i.e. the camera distance of the sampled
frame, not the pose.

This is a port-only C path (`SDK_PORT_3DS`); the DS build keeps the asm.

### The reference's frame is 98 (2026-11-25)

The reference's lower screen is title animation frame **98**, and at that
frame the port's picture is a near-exact reproduction. Earlier sweeps
reported frames 940 and 1020 because the capture harness, not the renderer,
was wrong in three ways:

- `titleframe` is dropped when it arrives before the title work exists.
  `sDebugTitleWork` is set in `STATE_INIT`, which runs after the `[game]
  title proc` log line, so a script that waits for that line sends its first
  hold too early and the hold never happens.
- The earlier script wrote `titlesnap` *before* `titleframe`, so each
  photograph showed the pose left by the previous iteration, not the frame
  it was named for.
- A held frame photographed during the title's 16-frame fade-in is darkened.

The harness now waits until `titlewhere` answers (`[title] curve ...`), lets
the fade finish, holds the frame, waits for the BMP to be a whole image, and
only then copies it. With that the 3D scene reproduces exactly: frame 544
re-captured after a full rebuild differs in 0 pixels. Frame 98 carries a
jitter of about 25 MAE (82 pixels of 49152) between captures from a
time-driven OBJ effect that `TitleObj_Update` keeps running while the 3D is
held; the camera and the models do not move.

Measured against `Reference Title Screen Pokemon Black 2.png`'s lower
screen (256x192), at frame 98:

| measure | port | melonDS's own title |
| --- | --- | --- |
| MAE of 65535 | **1548-1572** (2.4%) | 5962 (9.1%) |
| MAE, reference banner rows dropped (y>=170) | **967** (1.5%) | -- |
| mean level (0-255) | 64.99 | 63.96 (reference) |

The port is four times closer to the reference than the emulator baseline.
The residual is not placement or scale: searching a translation of +-2 px
and a scale of 96-104% finds the minimum at **dx=0, dy=0, scale=100%**
(the next best is 1248 at dx=-1). It is the reference's own promotional
overlay ("Complete Unova Pokédex 1.1", an Action Replay banner drawn over
the DS screen) in the bottom 22 rows, worth about 580 of the MAE, plus thin
~1 px outlines around the figure's edges. Local contrast matches too: the
ice region's standard deviation is 66.2 in the port against 63.8 in the
reference, so the picture is not softer, only shaded a little differently.
The band residuals fall off as the frame's top does: 77 in rows 0-31, 719 in
32-63, 1259 in 64-95, 1352 in 96-127, 1248 in 128-159, then 4631 in the
banner's rows.

The pose repeats every ~170 frames while the camera keeps orbiting, so the
same model pose recurs with a worse camera fit: frames 257 and 417 measure
1591 and 1590, and the title's last close view (6495, 6655) 1745 and 1747.
A coarse scan of 500-3400 finds nothing below 10755 (frame 2860). Frame 98
is the global minimum of the sweep.

The camera and the models are in phase. `titleanm <n>` offsets the models'
animation frames from the camera's frame; at frame 98 the sweep gives 1562,
1554, 1552, **1548**, 1556, 1575, 1592 for n = -3..3, so 0 is the minimum
and the title has no one-frame lag between the curve and the pose. A
fractional rotation about the figure is also minimised at 0 degrees (0.3
degrees either way costs 1090 against 959), so the pose is not turned
either. What remains is sub-pixel rasterization: the DS's own edge rules
and shading, worth under 1.5% of full scale, not a wrong frame, offset,
scale or angle.

### PICA against the port's own CPU rasterizer (2026-11-25)

The port has a second, independent renderer: the CPU rasterizer
(`PORT_GPU=0`). Comparing both against the reference at frame 98 settles
which one is wrong:

| renderer | MAE (banner rows dropped) | MAE full frame |
| --- | --- | --- |
| PICA200 | **967** | 1548 |
| CPU rasterizer | 2795 | 3536 |

PICA is the faithful one and the CPU rasterizer is the deviant one, in
every band of the frame (rows 0-31: 77 against 182; 64-95: 1259 against
2675; 96-127: 1352 against 4268; 128-159: 1248 against 4110). The CPU
picture shows blocky depth failures in the ice -- z-fighting patches and a
black wedge at mid-right -- which PICA does not have. So the residual
against the reference is not a PICA defect, and the edge-marking/AA path
(`port/nitro/src/port_gx3d_edge.c`) is not the cause.

How much of the PICA residual is edges: a 1-pixel blur drops it from 967 to
696 and a 2-pixel blur to 578, so about 40% is sub-pixel edge phase and the
rest is the same shading detail. Blurring the difference map leaves the
residual along the figure's silhouette, i.e. contour phase, not a
mis-shaded surface -- the ice region's mean is 131.8 in the port against
131.3 in the reference. Between two different GPUs that is the floor.

A/B runs with `PORT_GPU_AB=1` report the per-scene pixel agreement: the
title's scenes differ on 56-62% of pixels with a mean channel delta of
about 1.3 of 31 (4%), which is the same order as the composed difference
above, and again puts the CPU rasterizer, not PICA, further from the
reference.

### Sub-pixel alignment (2026-11-25)

The camera has no sub-pixel phase to be wrong. `titleframef <frame>` holds a
fractional frame (`Title_DebugSetFrameFx`), and every value from 97.5 to
98.5 gives the identical picture, because the curve is sampled at
`curve->rotations[curve->frame >> FX32_SHIFT]` (src/system/ica_anime.c): the
path quantises to whole frames, as the DS does. A held frame is therefore
the only phase the hardware can produce.

Translation and scale were then measured without resampling bias: both
images are upsampled 10x with Lanczos and compared through crops offset by
whole upsampled pixels (0.1 source px), so neither side is interpolated.

- Whole frame: minimum at **+0.2, +0.2 px** (MAE 1005 against 1064 at 0),
  worth 5.5% -- but it is not a projection term, because it is not uniform.
- Scale: **100%** by a wide margin (967 against 1408 at 99.75%, 1376 at
  100.5%, 1819 at 99.0%), so there is no scale error either.
- Figure (head and neck): minimum at **0.0 px**.
- Background middle (x 95-155) and right (x 195-255): minimum at **0.0 px**,
  the middle patch at MAE 246 (0.4%).
- Background far left (x 0-60): minimum at **+0.6, +0.6 px**, and that patch
  carries the largest residual (1513).

So the offset is content-dependent, not a camera or projection constant: a
projection offset would move every region the same way. The far-left ice
crystals are where the shading contours fall in slightly different places,
which is what overlapping ice surfaces do when depth precision differs --
the same region where the CPU rasterizer breaks up worst. Both pictures
have the same 5-bit colour depth there (32 distinct green levels each), so
it is not a dithering or palette difference.

The 2D BG3 layer contributes nothing at this frame: with `titlelayers 1`
hiding it the frame measures 1547.67 against 1547.6, so the whole residual
is the 3D scene.

### The far-left ice: shading, not depth (2026-11-25)

The far-left patch is the largest residual, and it is not a depth problem.
Four measurements agree:

- **Error thickness.** Pixels differing by more than 32 of 255 are 2.6% of
  the patch, and eroding that mask by one pixel removes 100% of them. A
  swapped surface would leave solid area; these are one-pixel contour lines.
  The mid and right patches behave the same way (100% thin).
- **Edge coincidence.** Overlaying the reference's edges in red and the
  port's in green leaves the structural crystal edges yellow (coincident);
  only interior boundaries show separate red and green.
- **Depth buffer.** `PORT_GPU_AB=1`'s `ab-depth.bin` has 4890 distinct
  depths in the patch's 4900 pixels -- one smoothly sloped surface, not two
  surfaces at nearly equal depth. Only 2.3% of horizontal neighbour pairs
  jump by more than 1/256 of the depth range, against 6.1% in the mid patch
  and 0% on the right.
- **The port's two renderers.** PICA and the CPU rasterizer differ *less*
  in this patch (2961) than in the mid patch (3715), so the patch is not
  where the port's own rasterizers disagree.

So the visible surfaces are the same and only the interpolated colour's
iso-lines fall a fraction of a pixel differently -- the DS's own vertex
colour interpolation against the PICA's. Changing the depth path would not
move it, and the measured floor of 967 (1.5%) stands as the DS-versus-PICA
shading difference rather than a defect in the port.

### The 5-bit colour step (2026-11-25)

The two images do not share their 5-bit-to-8-bit expansion, and part of the
residual is that, not shading. Both have exactly 32 values per channel, but
the port's snapshot reaches 255 at level 31 while the reference's stops at
251, and the two tables differ by up to 4 levels:

```
level  port R G B    ref R G B    diff
   14    115         113         +2
   23    189         186         +3
   29    238         235         +3
   31    255         251         +4
```

At the pixel level, the port's `(90,197,255)` and the reference's
`(97,195,251)` are the same 5-bit levels (R 11 against 12, G 24, B 31); the
8-bit gap is the expansion alone.

Comparing on the recovered 5-bit levels instead of the expanded bytes:

| measure | as captured | on 5-bit levels |
| --- | --- | --- |
| MAE, banner off, of 65535 | 967 (1.48%) | **827 (1.26%)** |
| exact agreement per channel | -- | **84.3%** |
| mean signed difference | -- | **-0.025 levels** |

So about 15% of the reported residual is the expansion mismatch. The rest is
real, but it is not an endpoint error: the mean level difference over the
whole frame is R -0.028, G -0.060, B +0.012 of 31, and by region it stays
within +-0.27 (far-left R -0.158 G -0.115 B +0.212; mid R +0.094 G +0.028
B +0.021; figure R +0.114 G +0.032 B +0.064). The vertex colours and the
lighting are right.

A flat facet shows what does differ. The flattest 12x12 window found in the
far-left ice (x 36, y 130; linear-fit residual 0.35 of 255 in both images)
is constant in the port -- B 238.0, G 164.0, R 74.0, slope 0.000 -- while
the reference ramps (B 235.3 to 235.8, G 162.5 to 163.5, R 73.3 to 74.1).
That is a ramp of a few hundredths of a level per row, and over the wider
window the port sits flat at level 29 where the reference runs 30 down to
29: the iso-lines fall a fraction of a row apart, not at different
endpoints.

Quantising the interpolated colour to 5-bit would therefore change nothing:
the output is already 5-bit, and there is no truncation bias to correct
(mean -0.025 of a level). What remains is where the PICA's interpolator
puts a contour against the DS's, which the fixed-function pipeline cannot
reproduce exactly.

### The quantisation experiment, measured (2026-11-25)

The conversion lives in `publish()` (`port/nitro/src/port_gx3d_image.c`),
where the PICA's 8-bit colour becomes RGB555 by `>>3`. `round5 <0|1>`
(`NitroPort_Gx3dSetRound5`) switches it to rounding to the nearest level,
and frame 98 was captured both ways from the same hold:

| conversion | 8-bit MAE (banner off) | level MAE | exact |
| --- | --- | --- | --- |
| truncate (default, the DS's) | **967** of 65535 | **0.391** of 31 | **84.29%** |
| round to nearest | 1102 | 0.438 | 80.27% |

Rounding is 14% worse and loses four points of exact agreement, so the
truncation the port already does is the right one; there is no quantisation
fix to make. The truncating build reproduces the earlier baseline bit for
bit (0 pixels differ), so the switch leaves the default untouched.

Scored on the far-left facet at the 5-bit level, PICA's iso-lines are much
closer than the CPU rasterizer's:

| renderer | far-left facet level MAE | exact |
| --- | --- | --- |
| PICA200 | **0.556** of 31 | **68.7%** |
| CPU rasterizer | 1.580 of 31 | 39.6% |

so the contour offset is not a defect shared by the port's renderers -- PICA
is nearly three times closer there.

### The vertex-colour expansion, measured (2026-11-25)

The DS's vertex colours are 5-bit; `color8` in
`port/nitro/src/port_gx3d_vertex.c` widens them to the 8 bits the PICA
interpolates. `cexpand <0|1|2>` (`NitroPort_Gx3dSetColorExpand`) selects
`v<<3`, `(v<<3)|(v>>2)` (the default) or `round(v*255/31)`. Frame 98,
captured from the same hold under each, banner rows off:

| expansion | 8-bit MAE | level MAE | exact | pixels changed |
| --- | --- | --- | --- | --- |
| `v<<3` | 13987 | 6.671 | 47.99% | 33914 (69%) |
| `(v<<3)\|(v>>2)` (default) | **967** | **0.391** | **84.29%** | -- |
| `round(v*255/31)` | 966 | 0.391 | 84.31% | 386 (0.79%) |

`v<<3` cannot reach 255 (level 31 gives 248), so it greys every highlight
and is wrong by 69% of the frame. The other two differ in only 0.79% of
pixels and by one MAE unit -- 967 against 966, within the 8-pixel
time-driven jitter the held frame shows between runs -- so the expansion is
not the source of the residual either. The default stays bit replication,
and the default build reproduces the earlier baseline to within those 8
pixels.

### Toon and highlight shading at the title (2026-11-25)

`port_gx3d_vertex.c` says highlight shading (DISP3DCNT bit 1 set, the toon
entry added after the texture) is not modelled. The title does not use it.
`batchlog 1` (`NitroPort_PicaBatchLog`) logs each batch's polygon
attributes from the held frame; at frame 98:

```
[pbat] scene 38, 21 batches, disp3dcnt 00003019 (shading toon, bit1 0)
[pbat] b0 tex 11a32810 pltt 00000028 attr 001f8000 transl 0, 9 verts, ...
```

across all 24 logged scenes and all 506 batches:

| field | values seen |
| --- | --- |
| `disp3dcnt` | `00003019` in every scene -- bit 1 clear, so the toon branch is selected, not highlight |
| polygon mode (attr bits 4-5) | **mode 0, 506 of 506** -- none request mode 2 (toon/highlight) |
| alpha (attr bits 16-20) | 31 in every batch |

Mode 0 is plain modulation, so neither toon (`toon_shade_color`) nor
highlight applies to any polygon the title draws, and the unmodelled
highlight path could not change this frame. The two multiplicands are also
consistent: the texture decoder's `widen()` and the vertex colour's
`color8()` both use `(v<<3)|(v>>2)`.

### The combiner product, and a real fix (2026-11-25)

The DS's own modulation is 5-bit with rounding. The CPU rasterizer, which
is the DS-accurate reference, has:

```c
static uint16_t modulate(uint16_t tex,uint16_t vertex)
{
    int r=((tex&31)*(vertex&31)+15)/31;   /* ... and g, b */
}
```

so the DS computes `round(t5 * v5 / 31)`. The PICA's combiner multiplies
8-bit values, and the port took the result to 5 bits with `v >> 3` -- a
division by 32, not 31. Because the bit-replicated expansion runs about 3%
high (level 29 becomes 239, where `29 * 8` is 232), that difference lands
the product a whole level high on many pixels.

`scale5` (`NitroPort_Gx3dSetScale5`) switches the 8-bit product to
`round(v * 31 / 255)`, which is what the DS's `(t*v+15)/31` becomes once
the expansion's factor is divided out. Measured at frame 98, banner rows
off:

| conversion | 8-bit MAE | level MAE | exact | far-left level MAE | far-left exact |
| --- | --- | --- | --- | --- | --- |
| `v>>3` (old default) | 967 | 0.391 | 84.29% | 0.556 | 68.70% |
| `round(v*31/255)` (new default) | **943** | **0.388** | **84.61%** | **0.537** | **70.45%** |
| 6-bit product (`product6`) | 952 | 0.386 | 84.79% | 0.542 | 69.86% |

Every measure improves, including the worst region, and the new default
reproduces exactly between captures. The 6-bit variant is a little better
on the whole-frame level metric but worse in the far-left facet, and it is
not the DS's arithmetic, so the rounding scale is the default and `scale5 0`
restores the old behaviour.

### The texture half of the product (2026-11-25)

`scale5` divides by 31, which already compensates the *combined* expansion
of both multiplicands, so the texture half should not need changing.
`texexpand <0|1|2>` (`NitroPort_Gx3dSetTexExpand`) tests it anyway: the
decoder's `widen()` is switched to `v<<3`, `(v<<3)|(v>>2)` (default) or
`round(v*255/31)`. A texture is cached by its parameters, so the switch also
calls `NitroPort_PicaFlushTextures` to decode them again -- without that the
first run of this test measured four identical pictures.

Frame 98, banner rows off, with `scale5` on:

| texture widening | 8-bit MAE | level MAE | exact | far-left level MAE | far-left exact |
| --- | --- | --- | --- | --- | --- |
| `v<<3` | 978 | 0.430 | 81.39% | 0.619 | 63.84% |
| `(v<<3)\|(v>>2)` (default) | **943** | **0.388** | **84.61%** | **0.537** | **70.45%** |
| `round(v*255/31)` | 943 | 0.388 | 84.60% | 0.537 | 70.41% |

`v<<3` loses 3.2 points of exact agreement and 6.6 in the far-left facet,
which is the direction the arithmetic predicts: with both halves at `v<<3`
the product runs about 5% low. Bit replication and the exact scaling are
the same picture to within 0.01 points, because the division by 31 in
`scale5` removes the difference. So the texture widening is not a lever, and
the default stays bit replication.

### Vertex-colour interpolation precision (2026-11-25)

The last candidate was the interpolator itself: the PICA interpolates eight
bits, the DS six. `vertex6 <0|1>` (`NitroPort_Gx3dSetVertex6`) quantises
each vertex colour to six bits after the widening, so the ramp the
interpolator works on is coarser. Frame 98, banner rows off:

| vertex colour | 8-bit MAE | level MAE | exact | far-left level MAE | far-left exact |
| --- | --- | --- | --- | --- | --- |
| 8-bit (default) | **943** | 0.388 | 84.61% | 0.537 | 70.45% |
| 6-bit | 944 | 0.388 | **84.67%** | **0.534** | **71.15%** |

The far-left facet gains 0.7 points and exact agreement 0.06, while the
8-bit MAE loses one unit -- a wash, not an improvement. The interpolator's
precision is therefore not the source either; what is left is the DS's own
per-pixel arithmetic, which the fixed-function PICA does not expose. The
default stays 8-bit and `vertex6 1` selects the coarser ramp.

### First run into the field (2026-11-25)

The field regression finally ran. Reaching it needs `PORT_AUTO_START`, which
holds START through the boot and skips the intro movie: without it the title
takes about ten minutes at this machine's 8-11 fps, with it 92 seconds.
`titlerun` is then needed before any press, because `Title_HandleInput` is
skipped while `sDebugHold` is set, so the title otherwise ignores input.

The path taken was NEW GAME (the `black2.sav` on the card is not recognised
-- the menu shows no CONTINUE), then about 240 A presses through the
professor's questions and the opening cutscene, to the player's house and
"I'm home!". Everything up to there renders: the cutscene's outdoor scene
(trees, fence, buildings, lamp post) and the character close-ups are
correct with `scale5` on, so the colour change does not break 3D.

After that dialogue the field renders essentially black -- a mean level of
0.4-1.2 of 255 with 6-11 distinct colours, and one thin vertical sliver of
geometry down the middle (`~/pbw2-work/kv/field-black.bmp`, against
`field-dialogue.bmp` for the frame before). The `[gx3d]` diagnostic at the
same time reports 240 projection stack errors over 360 loads and 61320 of
211200 vertices clipped. Whether that is a port fault or a legitimate dark
state cannot be settled without a melonDS reference at the same point, and
that needs the same long run on the other emulator. It is not a `scale5`
regression: the same build drew the cutscene's 3D correctly.

This is the outstanding item. `scale5` is confirmed safe for the 3D that
does render; the field's own picture is unverified.

### Is 0.388 a floor? melonDS at the same frame (2026-11-25)

melonDS was run on the same ROM to the title, its bottom screen captured at
native aspect (426x320 at +597+230 of the window, a uniform 1.667x, so
`-resize 256x192!` is exact), 260 frames across a full animation cycle, and
every frame scored at the 5-bit level with the banner rows masked. The best
is frame 140, which is the reference's pose (same three-quarter profile and
framing). melonDS renders at higher colour depth, so its bytes are taken to
5-bit levels by `v >> 3` (and by `round(v*31/255)` as a check):

| | whole level MAE | exact | far-left level MAE | far-left exact |
| --- | --- | --- | --- | --- |
| **port (PICA)** | **0.388** | **84.61%** | 0.537 | 70.45% |
| melonDS best, `v>>3` | 0.429 | 79.23% | **0.483** | **71.25%** |
| melonDS best, rounded | 0.422 | 79.82% | 0.505 | 69.30% |

So the port's 0.388 is **better than the best frame melonDS can produce** --
by 8-10% on the whole frame and five points of exact agreement. The residual
is therefore not a port defect that a correct DS implementation avoids; it is
the difference between any re-rendering and this particular reference
capture, which no emulator reproduces exactly.

The one exception is the far-left facet, where melonDS is 0.05 levels better
(0.483 against 0.537) -- about 0.16% of the range. That is the only region
with measurable headroom left, and it is small.

That settles the floor question for the frame as a whole: 0.388 stands as
the measured floor, with the far-left facet as the one place a little
remains.

### The DS ROMs and the port's edits (2026-11-25)

The port's edits do not reach the DS build. `build/b2_us/src/ov162/title.o`
built from the port's `title.c` and from the original differ only in
`.debug_line` (0x9a7 against 0x96b); with debug info stripped both objects
are the same file, sha1 `3a6bf1d2...`. The DS compile of that file is
`-d BLACK2` with no `SDK_PORT_3DS` (`build.ninja`), so the whole debug
harness is compiled out, and the ROM cannot change.

A full `ninja` rebuild at first stopped at ROM finalization with

```
Error: the ARM9 secure area (its first 0x4000 bytes) has changed since
extracting, so the secure area values stored in the DSi config are stale.
Provide the ARM7 BIOS so the Blowfish key can encrypt the secure area ...
```

That message is a symptom, not a toolchain problem: it means some of the
first 0x4000 bytes of ARM9 main (the syscall library, then `_start` and the
early code) no longer match the extraction, so the stored secure-area
digests are stale. The cause was one unguarded hunk in
`lib/nnsys/src/g3d/sbc.c`: `G3dDrawInternal_` had been rewritten to hoist
`NNS_G3dGetMdlInfo(obj->resMdl)->scalingRule` into a local, with only the
`NitroPort_G3dBasicScale` part under `#if`. MWCC allocated the hoisted
local differently, so `NNSi_G3dFuncSbc_*` came out 8 bytes larger and
everything after it in ARM9 main shifted; the shifted code then changed
the BL targets in `_start` and `main`, which is what dsd saw. With the
original two statements restored under `#else` (the port keeps the hoisted
form under `#if`), `ninja` rebuilds both ROMs and `sha1sum -c b2_us.sha1
w2_us.sha1` passes: `e51e6dfb...` and `b5d7490b...`, no ARM7 BIOS needed.
The overlays reproduce too, so a fresh build is a valid byte-exactness
check again; the `GX_FIFO_WORD`/`GX_CMD_WRITE` rewrites elsewhere are
DS-neutral because those macros expand to the original stores under
`#else`.

The lesson: a port edit that changes the DS token stream anywhere in ARM9
main changes codegen, and the secure-area error is how the build reports
it. Keep every restructure inside `#if defined(SDK_PORT_3DS)`.

The title's Kyurem animation is 7781 frames long, longer than the 6780
frames the title displays, so a held frame's model frame equals the curve
frame. `Title_DebugSetFrame` still reduces the model frame modulo each
animation's length, which is a no-op here and keeps the hold right for any
shorter animation.

Capture scripts and frames are under `~/pbw2-work` (`hs2.sh` the sweep,
`rank.sh` the ranking, `resid.sh` the band residuals, `align.sh` the
alignment search, `scan/` the frames).

### The start menu's column every four pixels (2026-11-25)

After the intro movie, the main menu drew a black column every fourth pixel
down the whole upper screen. Skipping the movie (START held at boot, or A
pressed during it) left the menu clean, so the fault was something the
movie left behind.

The screen's layers were dumped one line at a time (`line <y> [x]`, which
logs each pixel's colour, its front layer and the windows' mask; `layers`
writes the 2D picture and the layer in front of the 3D as BMPs; `bgonly`
and `bgoff` draw one BG alone or leave one out). The black columns were
BG 0's: at x % 4 == 3 its tile's nibble was 8, whose palette entry is
black, and the columns covered the panels and the text alike because BG 0
is the window-frame layer, in front of everything.

The tile is the one the frame layer *fills* with (`BmpWin_DrawFrameCore`
puts tile 0 everywhere the frame does not), and the start menu never loads
tile 0 — it loads the frame's characters at tile 1 on. On the DS that is
harmless: `StartMenu_InitVRAM` calls `GFL_BGSysInitVRAM(GX_VRAM_NONE)`,
which maps every VRAM bank to the LCDC view, clears that view and maps the
banks back, and because the views are windows onto the same memory on the
DS, that zeroes all of VRAM. Tile 0 is therefore empty (transparent) and
the panels show BG 2's and BG 3's art.

The port keeps each CPU view of VRAM in its own block (`port_memory.c`), so
that clear reached only `NitroPort_LcdcVram` and left `NitroPort_BgVram`
holding the intro movie's last bitmaps — which `CDemo_InitGraphics` had
loaded over the whole BG view (`GX_LoadBG2Scr`/`GX_LoadBG3Scr`, 0x18000
bytes each at 0x00000 and 0x20000, a 15-bit black bitmap being 0x8000 a
pixel, or `00 80` twice a word: exactly the tile's `00 80 00 80` rows).
BG 0 read that leftover as tile 0.

`NitroPort_ClearVramViews` (`port_memory.c`) now clears the BG and OBJ
views as well, and `GFL_BGSysInitVRAM` calls it under `SDK_PORT_3DS` when
it is asked to clear everything, which is how every caller uses it. The
DS build compiles that block out, so the matching ROMs are untouched. Both
paths into the menu now render the same picture, and it matches the
reference: no column is black down the whole screen, and the panels carry
the horizontal hatching of their own art.

### The title's close-up and the cry's clock (2026-11-25)

The title's close-up (the camera's leave pass, the one A starts) was
reported as drawing Kyurem with polygons missing down its right side, next
to a DS capture of the same shot. The report's picture and a held frame of
the port have the same pixels wherever both are lit — the same triangles,
the same colours — but the report's screen is about half as bright. That
is not a geometry fault: it is the title's fade to the start menu, caught
in its middle. The dark facets of the head and the cave go black first, so
the lit ones look cut out.

The fade began too early *in animation frames*. The title draws at the
port's own pace (6-10 a second in the debug build) while the cry runs on
the sound's clock (Kyurem's wave, 21576 samples at 11025 Hz, about 2
seconds). `Title_StateWaitCry` waited only for the cry, so on the DS the
camera reached about frame 7118 before the fade, while here it had
advanced only to about 7013: the close-up was dimmed at frames the DS
shows lit (the report's frame 7030 is one).

`PokeVoice_GetLengthFrames` now keeps a cry's length in the frames a 60 a
second DS would take for it (the entry's size and rate, cached at the
load, since the release clears them), and the title's wait also holds
until the camera curve has reached `CURVE_LEAVE_FRAME` plus that length.
The close-up is then lit for the whole cry at the same animation frames
as the DS's, however fast the port draws; the pass lasts longer in wall
time at a lower frame rate, which is the title's already noted phase
speed, not a new difference. `PORT_TITLE_SNAP=first,last[,step]`
photographs the natural frames (the fade-in's included) from inside the
title's update, which is how the lit close-up was checked: frames
7031-7096 come out at a mean of about 85 against about 44 before, and the
frame 7031 picture matches the report's DS capture point for point.

### The close-up's chest and the depth's screen affine (2026-11-25)

The title's leave close-up (the camera's dive under the chin) showed
Kyurem's chest as dark patches where the DS draws it lit: the reported
"missing polygons on the right side" next to the lit reference. The
triangles were all there, white, and drawn -- the CPU reference raster
matched the DS -- but the GPU's depth test let the farther body layers
overwrite the nearer chest.

The depth the GPU drew was `z = -w (d - lo) k`, d the clip W. That is
not affine in screen space (W is not; only its reciprocal is), so the
PICA's linear interpolation of z/w drifts on big triangles: the chest's
huge quads came out at the wrong depths and the farther layers passed
the LESS test over them. Small triangles (the standing title) drift
too little to reorder, which is why the picture matched there.

The fix is the vertex build's exact-iz depth, which was already
computed for this purpose: `z = -w (iz - 1/2) 2^-24`, iz the CPU
rasterizer's own per-pixel affine (izi_affine), which is affine in
screen space, so the PICA's interpolation is exact whatever the
triangles' size. `normalize_depth` now keeps those z values for the
non-fogged W-buffer scenes instead of remapping them (the fogged ones
keep the range-spread mapping, the fog reading the buffer). The depth
map is `(1, 1)` for those scenes: the buffer stores `2^24 - iz`, the
DS's own integer cells, and the test is LEQUAL there -- a scene's iz
cells are only a few dozen apart, ties are common, and the DS breaks
them for the front-facing polygon; the game draws front to back, so
LEQUAL (the later, nearer polygon wins the tie) is the same break.

With this the held close-up's chest measures 611 against the DS
capture's 633 (it was a patchy 203), the standing title is unchanged
(98.4% of its pixels the same as before), and the natural leave pass
(photographed from the title's update) shows the close-up lit through
its whole length, with the title still fading to the start menu.

The per-vertex z for those scenes was first computed in double
arithmetic (three sums a vertex); the 3DS's VFP makes doubles slow
enough that the title's scene preparation spent most of its time in
them, so 2026-11-25 it became the CPU's own integers (the affine at
2^-10 of a pixel, folded into `0x1p-40f`/`0x1p-24f` floats, the same
precision the vertex positions already carry). The chest still means
611, and the scene's preparation went from ~21.7 ms to ~7.4 ms on
Azahar (`[pprep2]`, see PERFORMANCE.MD).

### The standing title's ice plates and the depth's precision (2026-11-26)

The standing title showed Kyurem with its ice plates (the head's crest,
the shoulders, the legs) black or ragged next to the reference capture.
The exact-iz depth of the close-up fix above was the cause: the iz it
kept is `1/W x 2^18` truncated, and at the standing title's W of about
20000 that leaves about a dozen depth levels for the whole model, so a
plate and the body behind it fell into the same cell and the later one
(the body) won under LEQUAL.

The depth of those scenes is now `-1/W`, evaluated as a plane over each
triangle's screen position (`invw_plane`, port_gx3d_vertex.c; the
expanded and clamped vertices take the plane's value where they are):
1/W is affine in screen space, so the PICA interpolates it exactly, as
the close-up needed, and in float precision, as the plates need. It goes
through the Z-buffer mapping with LESS (the first polygon drawn keeps a
tie, as on the DS). The standing title matches the reference and the
close-up's chest still measures 611.

### 60 frames a second on Azahar (2026-11-26)

Azahar (Speed 100%) charges guest time by instructions: about one
ARM instruction a cycle at 268 MHz whatever the instruction (a VFP
divide costs 1, a byte loop 4 a byte), the New 3DS speedup giving
nothing; cores 0, 2 and 3 run fully in parallel, core 1 at the
`APT_SetAppCpuTimeLimit` share (80% measured); GPU work (command lists,
display transfers, read-backs) runs in host time, nearly free to the
guest. `PORT_CLOCKTEST=8` measures the cores again. The title went from
5.4 to about 56 frames a second on average (58 in its first 30 seconds,
60 after), with the 3D drawn on about 58 of 60 frames. What did it:

- The threads: the geometry engine's threaded path on core 2
  (`StartGeometryThread`, `PORT_GX3D_THREAD=0` to keep it on the game's
  thread), the PICA drawing on core 0 below the game's priority
  (`StartGpuThread`, `NitroPort_Gx3dSetSceneHook`), the pictures on a
  display thread on core 3 (`StartDisplayThread`: the game's thread takes
  the 2D state, `NitroPort_Render2DTakeState`, and the capture,
  `NitroPort_CaptureTake`, then goes on), and on core 1 the sound, a
  helper for engine B's 2D, compose and blit, and a share of the 3D
  image's conversion (`NitroPort_Gx3dSetConvertSplit`).
- MSL's `memcpy`/`memmove` were byte loops linked into everything; they
  have `SDK_PORT_3DS` fast paths (lib/msl/src/msl_mem.c), and the port's
  own C builds with `-fbuiltin` (common.mk `PORT_OWN_CFLAGS`): the texture
  cache's change check had been a call for every 4 bytes of every
  texture each frame.
- The engine (12.2M to 7.5M instructions a title scene): a direct FIFO
  decode path, the clip matrix cached per restored stack slot (NNS's
  joints restore and scale by 8), hidden lists predicted by their place
  in the scene, culling before the screen positions, clipping through
  pointers, colour tables, and the skip threshold at 3 scenes behind
  (`PORT_GX3D_BEHIND`).
- The 2D: engine B (the logo screen) draws only the lines its scrolled
  BG shows on (`ScrollOnlyLines`), engine A's VRAM display is a word copy,
  and the title's display capture (a blend of the 3D with the bank it
  shows, every frame) is done by the 3D image's conversion as it goes
  (`NitroPort_Gx3dSetCaptureBlend`), in packed lanes; on a frame without
  a new 3D image it is left as it was (`PORT_CAPTURE_EVERY_FRAME=1`
  blends it again, as the DS does).
- A second stage for the geometry thread (`NitroPort_Gx3dStartStageB`,
  on core 3 below the display thread): each polygon's clipping, screen
  positions, culling and storing, handed over through a ring of jobs
  with the vertices in a ring of their own, and each SWAP_BUFFERS too
  (`stageb_queue_swap`: the second stage publishes the scene in its
  place), so the geometry thread never waits for it at a scene's end; its
  rings hold more than a title scene, so it may run a scene behind. A
  first version drained it at every SWAP_BUFFERS and lost frames. With
  it the title's 3D is drawn on about 58 of 60 frames (from 43);
  `PORT_GX3D_STAGEB=0` turns it off. The in-between scenes and the sun
  shadows still drain it (they read the scene as it's finished).

The tools: `gxrec N` (cmd.txt) records the geometry engine's input to
gxrec.bin; `port/tools/gx3d_replay` replays it on the PC (`--dump`, a
checksum of every scene, the check every engine change was held to) and,
built for ARM, under `arm_profile.py` (Unicorn) counts each function's
and block's instructions, which is Azahar's cost; `port/tools/
render2d_replay` does the same for the 2D renderer from a `snapshot`.
The `[probe]` lines (main_3ds.c) time each part of the frame.

### The GPU thread's frames, VRAM textures and citro3d's queue (2026-11-28)

Measured on the console with the city replay, the slider up and the in-between scenes forced on
(`PORT_INTERP=2`): 38.6 → 46.4 frames a second on the screen; with the slider down (the in-between
scenes on by default) 56.7 → 59.2. The default stereo (no in-between scenes) stays at 59.5, and the
title benchmark is unchanged (it is composed by the CPU). All in `port/game/app/port_gx3d_pica.c`:

- **Both eyes in one citro3d frame** (`merge` in `NitroPort_PicaDrawScene`; debug command
  `eyemerge 0/1`): the second eye's frame no longer waits ~5 ms for the first eye's draw. Only when
  neither eye is read back.
- **The DS's textures in VRAM** (`tex_copy_in`, `texvram 0/1`, `PORT_TEX_VRAM=0` to turn off): a
  texture is converted into a 2 MB linear staging area and copied into VRAM by `GX_TextureCopy`.
  A stereo scene's GPU time drops from 11.8 to 8.3 ms. The `gpuexp 1-4` experiments showed that
  texture changes were half the scene's GPU time, while the combiner state cost almost nothing.
  The opaque batches barely share states (49 batches, 42 states), so reordering them would gain little.
- **The first eye recorded before its frame begins** (`prerec 0/1`): into `sPreBuf` while the GPU
  still draws the present, then copied into the frame after `C3D_FrameBegin`, as the second
  eye's commands are. The recording starts with what citro3d puts out for the scene's state, which
  is the difference from the present's state.

citro3d facts, read from `libcitro3d.a`'s disassembly:

- `C3D_SyncTextureCopy` and `C3D_SyncDisplayTransfer` inside a frame split the command list and hand
  it over with flags 0, so it is **not flushed** from the CPU's cache. The GPU can then read a stale
  command list. This is the likely cause of the console-only hangs at transfers queued after a
  frame's draws; Azahar has no caches. Split with `C3Di_SplitFrame` and
  `GX_ProcessCommandList(..., GX_CMDLIST_FLUSH)` instead, as `tex_copy_in` does.
- citro3d's GX queue has 32 entries, and `gxCmdQueueAdd` on a full queue calls `svcBreak`, which stops
  the program. In-frame copies are capped at `TEX_FRAME_COPIES`.
- The queue runs only from `C3D_FrameEnd`; `C3D_FrameBegin` waits for it, stops it and clears it.

What still limits stereo with in-between scenes (the `[gpuprep]` and `[gpueye]` lines): the GPU
thread prepares every in-between scene in full, about 12 ms a scene (vertex build ~5 ms, depths
~1, setup ~1.2, commands ~3.5, frame end ~1.1). A true 60 needs in-between frames that reuse the
scene's vertex buffer and commands, with the earlier positions as a second attribute blended in the
vertex shader.

### Frames in flight and the stereo in-between frames (2026-11-28, evening)

All in `port/game/app/port_gx3d_pica.c` unless named; each with a debug command to compare on the console.

- **Frames in flight** (`flight 0/1`, `PORT_FLIGHT=0` to turn off; on by default):
  - The GPU's thread builds up to three frames ahead of the GPU instead of waiting in `C3D_FrameBegin`.
  - It records into three command lists of its own and appends them to citro3d's GX queue, which keeps
    running. While the mode is on, the queue has 1024 entries and a finish callback of our own: citro3d's
    stops and clears the queue whenever it runs dry outside a citro3d frame, which would drop entries
    added just then.
  - Each command-list split is flushed from the CPU's cache.
  - Targets are bound with `flight_draw_on`, because `C3D_FrameDrawOn` needs citro3d's private
    "in frame" flag.
  - Presents copy into framebuffers of our own: three sets a screen, in linear memory. A swap thread puts
    each set on the screen with `gspPresentBuffer`, with the mode the format | 32 (the upper screen's 3D) |
    0x100, once the GPU has copied into it.
  - A set is written once the present two before is on the LCD (`gspIsPresentPending`).
  - citro3d's frames and `C3D_Sync*` still work in this mode as barriers: they wait for the whole queue.
- **The real scene prepared during the in-between scene** (`prepare 0/1`): its vertex build runs between
  drawing the in-between scene and the present after it.
- **The upper screen's copy limited to the picture's rows** (`fbband`): rows 40 to 360. The sides of our
  framebuffers are cleared once.
- **A second vertex-build helper on core 1** (`help1`, `PORT_GPU_HELP1=0`): made at the first scene,
  because core 1 is the program's only after `APT_SetAppCpuTimeLimit`.
- **Helper wait and right-eye flush:** the wait for the helper's last piece spins 0.1 ms instead of
  sleeping. The right eye doesn't flush the vertices again.
- **Depth range from the pieces** (`drange`).
- **Direct draws** (`rawdraw`): `C3D_DrawArrays`'s own 11 register writes, without
  `C3Di_UpdateContext`, when citro3d's context flags show nothing dirty. The frame's last batch still
  goes through citro3d: frames of replayed draws alone hung the console's GPU on 2026-11-27.
- **`-O3` for `nitro/src/port_gx3d_vertex.c`**: the same results (the ARMv6 VFP has no fused
  multiply-add). The geometry engine is checksum-for-checksum the same at `-O3` in `gx3d_replay`, but
  it gained nothing there, so only the vertex file uses it.
- **In-between scenes with the slider up** (`main_3ds.c` `InterpAuto`, `PORT_INTERP=3`, the default):
  they're on while presents keep up. Over each half second, more than 3% of presents replaced turns them
  off for 10 s, then twice as long after each failed retry, up to 5 minutes. Dropped presents were the
  user's "flicker" in 3D: a scene or an in-between frame left out at random, the 3D stepping unevenly.

Measured on the console, city replay from the user's 2026-11-28 save (1,740 triangles), with the slider up
and in-between scenes forced on: 42.6 → 50.2 frames a second on the screen. From the earlier save
(1,517 triangles), frames in flight took it from 44 to 54. Mono and default stereo stay at 59–60.

What limits it now: the GPU's thread, ~11 ms of CPU a scene. Per scene that is:

- vertex build ~6 ms: on the console, single-threaded, edges 2.2, vertices 2.0, draw order 0.8, states
  0.25, sprites 0.2
- depths 1.2 ms
- commands 2.5 ms

The GPU has ~13.8 ms of work a frame in stereo:

- the scene: ~8.3 ms. Half of it is a fixed cost per draw (`gpuexp 1`).
- the present: ~5.5 ms. The two eyes' quads take 1.9, the copies ~2.1, the composes ~1.45.

Tools added: `gx3d_replay` builds again with `GX3D_EXTRA_SRCS=port/nitro/src/port_gx3d_edge.c`;
`build/hwlogs/titlerun.sh`; `azab3.sh` for Azahar A/B shots. New log lines: `[flight]`, `[gputhread]`,
`[gpuprep]`, `[interp]`, `[batches]`.

#### Later the same night: 60 in stereo with the in-between scenes

- **Preparing ahead off** (`prepare 0` is now the default): with frames in flight, preparing the real
  scene before the in-between scene's present only delayed that present. Off: 49.9 → 53.6.
- **Four framebuffer sets a screen**: a set is written once the present three before has been shown.
  With three, presents waited ~8% of the time: 53.3 → 55.3.
- **Presents run in the middle of a scene's preparing** (`present_poll`, `prespoll 0/1`): between the
  vertex pieces, after the build, and before the scene's own frame begins. A present asked for as a
  scene began used to wait the whole ~11 ms. 56.3 → 58.9 on screen, with 59.8 of 60 presents drawn
  and ~28 in-between frames a second for the game's 30 steps.
- **Mono** 59.4. **Title benchmark** 59.0, presented 99.6%, frames of 33 ms or more 0.4 per 60.
- **Tried and kept off**: preparing the scene on core 1 (`prepare 2`). That core's share of time took
  ~19 ms a scene there, against ~6.5 on the 3D's thread with the helpers. `normalize_depth` now writes
  into a `DepthOut` for it.
- With so few presents dropped, the automatic switch (`PORT_INTERP=3`) keeps in-between scenes on with
  the slider up. Build: `port/saved-builds/2026-11-28-flight5`.
- **The automatic switch judges 2 seconds** (4 dropped presents at least, and over 3%). Over half
  seconds, a single dropped present put the in-between scenes off at 59.8 presents a second. Now they
  stay on in the city with the slider up: 58.8 frames a second on the screen, 5,544 in-between frames
  in the run. Build: `port/saved-builds/2026-11-28-flight6`, on the console.
- **A brightness effect at strength 0 no longer sends the screen to the CPU** (2026-11-28, from the
  user's play log). In much of the field the game leaves BLDCNT 0081 (brighten the 3D) with BLDY 0,
  which changes nothing, but `tint3d` was set, so the GPU wouldn't compose (the `[present] not
  composed by the GPU: ... tint` count): the CPU composed every frame (8-15 ms with the slider up),
  in-between scenes stopped and stereo fell to 38-49 frames a second with up to 24 of 30 scenes
  skipped. `port_render2d.c` now leaves `tint3d` at 0 when a brighten or darken has EVY 0 (exact:
  either is the identity there). The city replay never reaches that state, so watch the `tint` count
  in play logs. Build: `port/saved-builds/2026-11-28-flight7`.

### The wider screen's glitches and their causes (2026-11-29)

The upper screen shows 320 DS pixels (the 3D drawn 336 wide, `NitroPort_Gx3dRequestWideView`; the 2D on a
320-wide canvas, `main_3ds.c` `WIDE_CANVAS_W`). Each entry: what the user saw, the cause, the fix, and how to
check it if it comes back. Builds `port/saved-builds/2026-11-29-wide4` to `wide13` (wide13 is the good one).

- **A shop's prices or a text box's right end on the screen's far left.** The wide canvas left `clip[]` at 0,
  so each BG's map wrapped into the side columns. Then clipping every BG made the field's mountains and the
  battle's sides flicker (their edges plain on some lines only). Now `clip` is 2 (`port_render2d.c`): only
  BGs in front of the 3D (the UI) are cut at the DS's edges; BGs behind it go on as their maps do.
- **The screen narrows at a building's door.** BW2 captures the screen and zooms into the still (mode 5,
  BG2) while the map loads: a 256-wide picture. `src/ov036/field_transition.c` now cuts to black and fades
  in instead (`NitroPort_PlainBuildingEntrance`; `PORT_DOOR_EFFECT=1` for the game's own).
- **The 3D layer's H-blank scroll.** BG0HOFS, constant or per line, is drawn on the GPU as strips
  (`compose_3d_quads`, `compose_strip`), the sides too, instead of sending the frame to the CPU. Test with
  `PORT_TEST_SCROLL3D=12` (debug builds).
- **Stereo flicker "like the old aspect ratio", then "a quick camera movement", the mountains flickering
  black with the slider up.** The ring of 2x textures (`SCENE2X_MAX` 4: two scenes in stereo) is looked up by
  an image buffer pointer, and the buffers are few and reused (the first free one each time), so several
  slots carry the same tag, and a buffer is one eye's tag in one scene and the other eye's in the next.
  Lookups found older scenes and the other eye's pictures. Now:
  - `scene2x_find_eye`: the newest slot with the tag for that eye. `scene2x_pair`: eye 1 is the slot made
    right after eye 0's.
  - `scene2x_next_slot` doesn't draw over the slot a waiting present needs (`NitroPort_PresentNeeds3d`).
  - A present whose texture is gone gets the newest wide pair (`scene2x_newest`). Not "the upper screen
    left as it was": with four framebuffers in turn, that showed one four presents old.
  - In `pica_present`: never a scene older than the one shown before, and the eyes always of one scene
    (eye 0's texture for both if eye 1's is gone).
  - Check the `[order]` and `[wide]` lines: back to an older scene, eyes of two scenes, presents given the
    newest scene. In a stereo city replay on the console all should be 0 or near it.
- **Battles: black diagonal stripes on the ground, or the whole background black for a second, when the
  camera moves (any slider, any width).** The battle's sky and ground are one big 3D model (the 2D behind is
  the black backdrop: the compose's "one colour folded" count climbs in battles). The in-between scenes'
  polygon pairing (`make_mid_scene`, made for the field's slides) paired its polygons wrong as the camera
  swung. `interp_mid` (`port_gx3d.c`) makes no in-between scenes while overlay `ov168` (the battle view) is
  loaded: battles at the game's 30 scenes a second. `PORT_INTERP_BATTLE=1` turns them back on. Tuning the
  pairing would need a battle `gxrec.bin` to replay. The user confirmed with `interp 0` on the console.
- **Related, kept:** `opaque3d` ("the 3D covers everything", so the 2D behind isn't drawn) is worked out on
  the DS-size read-back, so it's ignored when the compose draws a 2x texture.
- **Tools used:** the `[black]` detector in `main_3ds.c` (debug builds: the 2D behind turning dark, with its
  registers); `gpushot.py` captures only the left eye, about one every 4 seconds; live A/B with the
  `wide 0`, `widecanvas 0`, `widehold 0` and `interp 0` commands while the user watches.

### Old 3DS: the sound on the DSP, and what else was measured (2026-12-16)

**Kept: the DS's channels on the DSP's voices** (`port/game/app/port_sound_dsp.c`; on as an Old 3DS,
`PORT_SND_DSP=0/1` in debug builds turns it off, or on as a New 3DS). Each DS channel is its own ndsp voice
(ndsp channels 1-16):
- Rate from the timer (16756991 / (0x10000 - timer)), left/right mix from volume, shift, pan and the
  master volume, as `port_sound_chip.c` works them out.
- Samples come from a cache in linear memory (the DSP reads only that). PCM8 and PCM16 are copied, and
  ADPCM is decoded once as the DS decodes it. Each entry is checked against the game's bytes at every
  key-on (a cry's buffer is reused for the next cry).
- A looping sound is queued as two buffers, the part before the loop and the looping part. The PSG's
  squares and noise play from tables.
- At a one-shot sound's end the channel's bit 31 is cleared, as on the DS.
- Streams stay on the CPU mixer and go to ndsp channel 0 as before. A stream here is a looping channel in
  the driver's locked mask (`NitroPort_SoundLockedChannels`: `NNS_SndStrm`, the title's music). So does
  anything the DSP can't take: no linear memory, a sample too long.
- The driver's clock is the DSP's frames (`ndspSetCallback`). A DS sound tick (2728 x 64 bus cycles) is
  exactly 170.5 DSP samples (16756991 / 512 a second), so `NitroPort_SoundStep` runs one tick per 341
  half-samples, with no drift. The CPU's channels are mixed tick by tick into a ring, and channel 0 is fed
  from it three buffers behind.
- The cache keeps 2 MB of linear memory free for the 3D (`LINEAR_RESERVE`). Without that, a low-memory
  launch had 12 KB left and the 3D's thread ran twice as slow.
- Log: `[snddsp]` beside `[sndparts]` (voices, cache hits/fills/refills, KB checked, sync us a tick,
  `linear memory low`).

Measured on the console (New 3DS XL as an Old 3DS):
- The sound's CPU time on core 1 went from 7.6-8.6 ms a frame (the mix) to ~0.5 ms: the sync is ~50-250 us
  a tick, plus the empty channel 0.
- The user heard no difference in the field or in battles.
- Frame rates didn't move: battles 27.3 fps before (56 windows) and 27.6 after (94). Core 1's vertex helper
  still takes ~36% of the pieces at ~300 us each. Nothing uses the freed core-1 time yet, so it only pays
  off once more work moves there.

**Open: a freeze on the title screen with the DSP voices on.** Seen twice, each after about a minute on
the title. Each time:
- The game was frozen 3 s and the stream's thread (game priority 15) was in a file read
  (`FSi_*` -> `read_cached` -> `archive_read`).
- The game had stopped taking the driver's replies: `[nitro] PXI: receive FIFO full, answer on tag 7
  dropped`, hundreds of times.
- The stall watch logged `the watch woke 2 s late (core 0 held above priority 0x18)`.

Not seen with `PORT_SND_DSP=0`, but that run had only ~15 s on the title, so the old mixer isn't cleared.
Logs: `~/pokebw2-backups/logs-2026-12-16/` (d1: field and battles fine, then the low-memory launch's
freeze; d2: the freeze in a normal launch; d3: the old mixer on the title). Next steps:
- A long old-mixer run on the title.
- If that doesn't freeze: what differs for a stream on the CPU path in DSP mode (the ring and channel 0,
  the sound lock taken every tick), and who holds core 0 above 0x18 (the ndsp thread's priority and core?).

**Not new, found on the way:**
- **The title screen as an Old 3DS:** ~15 fps (game 38 ms a frame, the 3D's thread ~15 ms). Its music
  stream is refilled from the game's replies, taken once a frame, so they come too late: noise and
  distortion in the music, with the old mixer too. It went unnoticed because the user's fast boot skips the
  title. Last on the user's list: not gameplay.
- **Starting the game again without restarting the console** gives it a smaller memory split (22.9 MB heap
  + 22.9 MB linear instead of 53.6 + 32 MB): leftovers in RAM. The user says it has always been so. With
  that, linear memory runs out and the 3D slows down. Fixed on 2026-12-22 (below).

**Measured and dropped:**
- **The geometry engine** (`arm_profile.py` on the console's battle recordings): 3.26 M instructions a
  scene, no function over 12%. Keeping the normals' colours over matrix commands that don't change the
  vector matrix: checksum-identical on all 14 recordings, but no gain. Battles set their matrices in
  mode 2, so the vector matrix really changes ~1,000 times a scene, and comparing it cost more than it
  saved.
- **Thumb code for the game:** not possible. ARMv6K has only Thumb-1, which GCC won't combine with the
  hard-float ABI.
- **Memory (`PORT_MEM_BENCH=1`, debug builds: cycles a 32-byte line at 268 MHz without the L2):**
  - Hot/cold whole-line writes: 11/21. One word per cold line: 55.
  - Hot/cold reads: 5.5/50 (one word a line), 64 for a whole cold line.
  - Writes don't allocate: a line read right after its write is still a full miss.
  - So the cache model's 141K write misses a battle scene are 28.6K lines (`arm_profile.py --cache` now
    counts them), about 0.3-1.4 M cycles. The 18K read misses (~3.4 ms a scene) are spread thinly. Little
    to gain from rearranging the geometry's buffers.

**Kept, the same day: the geometry thread on core 1 as an Old 3DS** (`StartGeometryThread`;
`PORT_GX3D_CORE=0`, debug builds: core 0 as before). This is what the DSP voices freed core 1 for. On
2026-12-10 the geometry on core 1 dropped scenes and the walk ran at 16 fps, because the sound's 8 ms a
frame was still there. Now, on the console with the same build and DSP voices:
- The field went from 37.6 to 52-54 fps (frames over 33 ms: 45% -> 15-17%; windows under 40 fps: 46 of 81
  -> 7-16 of 83-107).
- Battles went from 27.4 to 31 fps.
- In Azahar the Aspertia replay holds a steady 60, where the old layout dropped to 45-49 while walking.

Stage B stays on core 1 with it (stage B on core 0 measured the same in Azahar). Still open: small frame
pacing hitches while walking (the remaining ~15% of long frames; the user thinks they were always there).

Testing notes:
- Rosalina's menu stalls the game in this mode (`the watch woke ... late (core 0 held above priority
  0x18)` in the log, in older logs too), and restarting from it crashed the console once. Close the game
  from the HOME menu instead.
- The towns' snow comes with winter (December, and every month with `(month - 1) % 4 == 3`). The
  `cheat_invert_seasons` option turns winter into summer, and the game changes season only on some map
  changes, so the saved season holds until then.

**Testing the snowy town (2026-12-16).** Falling snow is weather, not the season: each snowy zone's weather
comes from a per-zone, per-day calendar in the ROM (archive 96, `src/ov012/calender.c`). Read from the US
Black 2 ROM:
- December 16 has no snow anywhere. December 10-14 snow everywhere snowy (the earlier "snowy town" runs
  were on Dec 11 and 14).
- Floccesy Town, Virbank City, Route 20 and Pledge Grove snow in December on the 3rd, 5th, 9th, 11th,
  14th, 18th, 21st, 25th, 28th, 30th and 31st.
- Icirrus City, Dragonspiral Tower and Route 8 snow on most December days. Driftveil, Mistralton, Routes 6
  and 7, Twist Mountain and Chargestone Cave snow on the 4th, the 10th-14th and from the 19th.

Two debug options (env.txt):
- `PORT_SEASON=0-3` (spring, summer, autumn, winter) holds that season from the moment the game loads.
- `PORT_CALENDAR_DATE=MMDD` gives the weather of that date.

`PORT_SEASON=3` with `PORT_CALENDAR_DATE=1214` gives a snowing Floccesy Town. Don't save with
`PORT_SEASON` set: the save keeps its own season.

Measured there on the console (DSP voices, geometry on core 1): ~34 fps in the town (23-50), ~41 on the
route next to it. In its slow windows, engine A's 2D drawing takes 7-13 ms a frame of core 0: the
drifting snowflakes are sprites, and their movement forces big redraws. Core 1 fills up too (the geometry
11-21 ms, engine B 5-19 ms in a window). Next for the town: engine A's 2D with many moving sprites (the
user: later).

**The leftovers in RAM, and the public servers (2026-12-22).**
- **What was leaking:** the game's online code (`net_3ds.c`) started the socket service with a 1 MB buffer
  and never closed it. The service keeps a buffer mapped past the program's end, so the memory stayed taken
  until the console restarted. The user saw it mostly after pushing builds over ftpd: the display fell back
  to DS-sized pixels (`port_compose_pica.c`'s low-memory fallback) and the game slowed down.
- **The fix:** `NitroPort_NetShutdown` now calls `socExit`. `[memory]` lines in log.txt give the memory
  regions at start and on closing. On the console: five launches in a row without a restart, with ftpd
  between them, each got the full 55.8 MB heap + 32 MB linear.
- **Wiimmfi:** its own DNS (95.217.77.181) now refuses the DS's SSL (RC4: a handshake failure alert
  after the client hello), so the game shows error 20100. Kaeru WFC (178.62.43.212, the default) takes it
  and passes it on to Wiimmfi.
- **Error 60000** (`dwc_login.c`): the save's profile ID didn't match the server's. The user's save had
  profile 1 from `port/tools/wfc_local`. Clearing `WifiList.myUserData`'s authenticated login and profile
  ID, and fixing its CRC-32, the block's CRC-16 and the CRC table in both copies (block 30 at 0x1aa00),
  made the game register again. After that, the GTS's requests to pkmn-classic all went through.
- **The GameSpy log:** the profile server's plain-text exchange (port 29900) is logged as `[net] GameSpy`
  lines, with the tokens, proofs and challenges masked.

**The walk's hitches as an Old 3DS, and the debug build's leftovers (2026-12-28).**
- **What the hitches are:** the game itself runs at 43-47 fps while walking, but the 3D shows only 14-15
  new pictures a second, unevenly (`[cadence]`: a third of them 5 V-blanks or more after the one before).
  The geometry thread on core 1 makes ~15 scenes a second where the field asks for 30; the others are left
  out for being behind (`[perf]`'s "skipped"). The bottom screen's thread on core 1 isn't it: it draws in
  the background at the lowest priority and the game never waits for it. Standing still: a steady 60, no
  long frames.
- **Measured on the console (walking, ~90 s each):** `PORT_GX3D_KEEP=1` (no scene left out): the 3D the
  same 13.5 a second and the game 26 fps, way slower to the user. `PORT_GX3D_STAGEB_CORE=0`: new pictures
  14.1 -> 17.4 a second, gaps of 5+ V-blanks 31% -> 14%, the game 44.5 -> 46.8 fps. Now the default as an
  Old 3DS (the geometry's second stage on core 0, below the game's thread). The user couldn't tell the two
  apart by feel. Next: what the geometry thread spends its time on, to halve it.
- **New debug lines:** `[cadence]` (each 60 frames: the new 3D pictures by the V-blanks since the one
  before), and with no display thread a `[slow] 3D thread us` line for each long frame: the 3D's drawing
  thread's share of the hook and of the game's time before it (its wait for the GPU counts as busy), the
  game's waits for the geometry, file reads, and engine A's VRAM check by part. In whole microseconds:
  doubles passed to the log in that function come out garbled (its stack is 4 off 8).
- **The leftovers after closing, again, and their cause:** three times in one evening a launch had 23.9 +
  23.9 MB instead of 54.6 + 32, the graphics (once the sound too) garbled, until the console restarted. No
  network used. The missing 39,564 KB was the program's own image (code, data and the 32 MB of statics,
  39,549 KB): the previous process never finished ending. Rosalina's process list showed it as a zombie
  `3dsx_app`. Bisected by closing the game and looking at that list (the console restarted before each):
  a zombie after every close of the debug build, with the DSP voices on or off, as an Old or a New 3DS,
  without the stall watch, the debug harness (`PORT_DBG_HARNESS=0`) or the full log (`PORT_LOG_PLAYER=1`);
  none after ftpd, none with the release build, and none with the debug build's thread census off. The
  census (every 30 s: `svcGetThreadList`, `svcGetResourceLimit`, then `svcOpenThread`,
  `svcGetThreadPriority`, `svcGetThreadIdealProcessor` and `svcCloseHandle` for each thread) is now only
  on with `PORT_CENSUS=1`. Which of its calls keeps the process isn't known. Release builds never had it.
- **Also kept:** the close stops the worker threads before the services (the geometry and its second
  stage, the lower screen's thread, the 3D's helpers), joined or logged as `STILL RUNNING`. It wasn't the
  fix, but nothing is left running into `exit()` now.

**The draw groups' cache (2026-12-28, same day).** The geometry thread on core 1 was the field's limit as
an Old 3DS. `arm_profile.py` on the field recordings (`~/pokebw2-backups/recordings/o3ds-2026-12-11/`,
`--threaded --stage-b`, the GPU path on): 2.5-4.0 M instructions a scene, 73% of it the geometry thread.
`submit_vertex` (each vertex's transform, ~68 instructions of it the clip matrix) and `work_packets` (the
commands' reading) were most of it. The replay's list census (`GX3D_CFLAGS=-DGX3D_LISTCENSUS`, `--look-all`)
found:
- 92-93% of a field scene's draw groups (the vertices after a `BEGIN_VTXS`) the same as the scene before's;
- most vertices in groups wholly out of view (a town: 5,701 hidden, 2,568 in view);
- the look that finds a hidden group (`skip_hidden_vertices`: its box worked out from all its commands)
  cost about what it saved, so `skip_hidden_worth` looked only where the list in that place had been
  hidden the scene before, or once in 16 scenes: on a walk most hidden groups were drawn.

Built (`port_gx3d.c`, "the draw groups' cache"):
- **The game's thread** hashes each block of packets as it copies it into the ring (two 32-bit lanes, the
  copy and the hash in one pass), into a small table by the block's place in the ring.
- **The geometry thread** keeps, for each group of a block it has seen (by the block's hash, the group's
  place in it and where its first vertex starts from), the group's box, where it ends and what it leaves.
  A known group is tested every scene by its box alone and, when hidden, passed over without reading a word;
  when in view, drawn without the look. A box is kept only when the command that ends the group is in its
  block (the next entry, past the hash, may go on with more vertices).
- **The box test** (`hidden_test`) now takes each plane's largest and smallest value over the box from the
  low corner and the edges' parts (exact, the same answers as the eight corners): 1,500 instructions a group
  that way, run for every group every scene.
- **Off where it saves nothing:** after 30 scenes with fewer than 256 vertices a scene in skipped groups
  (a battle's models are all in view) the game's thread stops hashing; it tries 2 scenes in every 64.
- `[groups]` line every 60 frames; `PORT_GX3D_GROUPS=0` (debug builds) turns it off.

Checked with the replay (`--dump`) on all 14 recordings (field and battle), in three modes (plain,
threaded with the second stage, the GPU path): every scene the same as before, but the GPU path's field
scenes, which are the same as before's with `--look-all` (more hidden groups passed over changes which
plain runs the GPU path takes; the same picture). ARM instructions a scene on the geometry thread: the
field 12-15% fewer, a town 29%, battles the same; the game's thread +0.1-0.26 M in the field.

On the console (Old 3DS mode, one session, the same route, a battle each): with it the field showed **17.9
new 3D pictures a second (14.2 without)**, gaps of 5+ V-blanks 14% (29%), scenes left out 3.8 a second
(6.9), the game 44.5 fps (43.1); battles about the same. The user: smoother. Now the game itself (~44 fps,
a scene every other frame: ~22 scenes a second) is most of the limit: core 0 next.

**Core 0 as an Old 3DS, profiled (2026-12-29).** `make PORT_PROF=1` (debug) with `PORT_PROF=1` in env.txt:
the sampler on core 0 now decides by core 0's priorities who runs (the 3D's drawing thread above the game's,
then the game's, then the geometry's second stage; the geometry thread counted only on core 0) and splits
the frame hook by its places (new `NITRO_WHERE` markers for the display's steps). It used to count the
geometry first, so with it on core 1 every busy moment of it was core 0's, and the 3D's drawing never.
Walking in the field, with the draw groups' cache: the 3D's drawing thread 25.9% of core 0, the game's code
30.6% (a quarter of it under `GFL_G3DSysDispatchDraw`: the port's GX side), the frame hook 24.1% (the 2D
13.2%, the blit 5.3%, the top screen's compose 3.4%), the second stage 10.4%, idle 6.8%.

**START+SELECT held a second closes the game** (debug builds; not with L, R, ZL or ZR held): the same close as
the HOME menu's (`sGameTerminated`), for testing.

**Frame times, and a lean debug build (2026-12-29).** A frame rate averages away the stutters: a walk the
user felt as worse showed more 3D pictures a second. `[frametime]` (every 60 frames, debug builds): the new
3D pictures by V-blanks apart (0-11, 12+) and the game's frames by 4 ms steps; `port/tools/stutter.py log.txt`
gives a walk's field: the median, 95% and 99% of each and the stutters, 3D pictures 4+ V-blanks (67 ms+) apart
(the field's even pace is 2). It matched the user each time (the second stage on core 1: 7.4 stutters a
second against 4.9; the groups' cache off: 6.2 against 4.6).

`PORT_LEAN=1` (debug builds): the per-frame diagnostics off (the debug harness, whose cmd.txt read every
240 frames on the game's thread froze a frame, the stall watch, the top screen's darkness check each frame,
the [slow] and [gfgap] lines, the 2D renderer's step timers), the once-a-second lines kept. Every Old 3DS
number comes from a debug build (only it reads `PORT_O3DS`). The same session and route: lean 4.2 stutters a
second (21.5% of the 3D pictures), the game 49.1 fps, 19.6 new 3D pictures a second; without it 6.0 (38.2%),
46.5 fps, 15.6. The console's env.txt for Old 3DS tests has it now.

Engine A's 2D in the field (`render2d_rec` on a console recording, `PORT_2D_RECORD=LR`, L+R): its state taken
0.78 ms and checked 0.80 ms every other frame, nothing drawn; the profile's 13% for the 2D step was mostly
the debug build's own (the darkness check) and the 3D's thread among it.

**START+SELECT can launch ftpd (2026-12-29).** `PORT_QUIT_LAUNCH=/3ds/ftpd.3dsx` (debug builds): after
START+SELECT's close, that 3dsx is handed to Rosalina's loader (hb:ldr, `HbLoaderTarget`: the same as
`Port_RelaunchSelf`, which now uses it) and runs as the game exits. The HOME menu's close is as before.
Checked on the console: ftpd up by itself after the close.

**The 3D's drawing thread as an Old 3DS (`PORT_GPU_PROFILE=1`'s [pprep] lines, 2026-12-29).** A field scene
(50-200 triangles on the CPU path, the map's on the GPU path): the depths ("normalize") 1.7-2.1 ms, nearly
the same for 53 triangles as for 195; the setup 1.2-3 ms; the batches' draws 1-3 ms; the CPU path's vertex
build 4-6 us a triangle (the VFP's: libctru's threads run with FPSCR 0x03000000, flush-to-zero, so not
denormals).

**The depths' part of a field scene (2026-12-29).** The `[gpuprep]` line now splits its "depths": the GPU
path's map vertices (`NitroPort_Gx3dGpuPathVertices`) 1.3-2.3 ms for ~400-570 vertices, the spread 0.5-0.7,
the flush ~0.1, the taller view's fog cap 0 in the field. The vertices are the VFP's: three divisions each and
the conversions, to the bit the CPU path's `to_screen_into` (so the decals on the map don't fight it); the
replay counts ~70,000 instructions a scene for them. `color_tables` returns at once when its three modes
haven't changed (it was made again for each of the GPU path's draws; the same tables, the replay's 42 runs
the same). Next: those vertices on core 1's helper.

**The GPU path's vertices on core 1's helper too (2026-12-29).** `gpu_path_prepare` lays out the draws and
their indices, then the vertices go in chunks of 32 to this thread and a helper on core 1 (`gpv_main`, beside
the build's helper, at its priority), one counter between them (the job's number in its high bits: a chunk
taken by a helper woken late isn't the next job's); each chunk keeps its own depth range, put together after.
The same function for each vertex (`NitroPort_Gx3dGpuPathVerticesRange`, the colour tables made first), so the
same vertices. The console, lean, one session: the GPU path's vertices 1,034 us a scene with it, 1,806 without;
the depths 2.0 ms, 2.5; the helper took ~42% of the chunks, waited for ~70 times a second at ~0.1 ms; the map
right. Stutters 3.9 a second against 4.1, the game 49.4 fps against 48.6: within a walk's noise.
`PORT_GPV_HELP=0` (debug builds): this thread alone.

**The drawing thread's setup, timed (2026-12-29).** A second `[gpuprep]` line splits the setup and adds the
batches: a field scene's texture pass 1.8-2.6 ms (each texture's DS bytes hashed again each scene, to see it
unchanged), the batches and edges 1.6-3.4, the frame's begin ~10 us (no wait for the GPU), its building to
the flush ~0.4. `NitroPort_Gx3dTextureHash` now hashes the texels in four FNV lanes (`mix_words4`: the
multiplies overlap) and the palettes and the 4x4 format's descriptors straight from their bank, not a call a
byte: the pass 2,236 -> 1,790 us a scene on the console, nothing out of date (the user). A first version
started the four lanes from the hash coming in: a texel's change, going on into the palette's lanes, cancelled
out one time in ~256 (`port/tools/texhash_test.c` found it: every texel and palette byte flipped, the hash must
change; it does now, as the old one did). The rest of the pass is reading the textures (cold); not hashing
them needs knowing what the game wrote, and some of it writes VRAM straight (`fld3d_ci.c`, the map change's
clears), past the SDK's GX_LoadTex: not done.

**The batches' draws on the raw path (2026-12-29).** A `[gpuprep] draws` line counts each draw: the raw path
(citro3d's draw commands alone) took 0-114 of 5,000-8,500, the rest refused for citro3d's dirty flags, bit 4
(the effect: stencil, blend, alpha and depth tests, ~75% of draws) and 23 (texture unit 0, ~60%; bit 26, the
combiner's stage 0, ~2%). Timed: citro3d's draw ~22 us, the raw ~4; 0.9-1.8 ms a scene of the 2-4 ms batch
loop. The batch loop's setters (`fx_*`, `bind_tex`) still call citro3d's, so its context stays as it would be,
then put out only the registers changed (the tests' four words and the gas mode's depth copy, or the blend and
colour operation; for the texture, `C3Di_SetTex` and the unit config with the cache cleared, as citro3d's
update does) and clear the bit. The context's offsets are the SDK libcitro3d's (`effect` at 0xd8, `texConfig`
0x110, `tex[]` 0x118), checked once at the first use (`[gpuprep] the batches' state written directly: yes`;
off if not as expected). The console, lean, one session: raw draws ~92%, citro3d's draws 60-95 us a scene
against 0.8-1.6 ms, the batches and edges 1.4-3.1 ms against 1.9-3.8; stutters 3.6 a second against 4.5, game
frames over 50 ms 2.4% against 4.4%; no visual bugs (the user). `PORT_DIRECT_STATE=0` (debug builds):
citro3d's.

### The scripted test loop (2026-12-29)

Console tests now run without anyone at the console, on one recorded walk:

- **The walk**: recorded once from launch (`PORT_PAD_RECORD=1`, closed with START+SELECT: `input.bin`, a
  record per game frame, with fixed random seeds and a clock on game frames), its start save kept beside it.
  Played with `PORT_PAD_PLAY=1 PORT_PAD_PLAY_ONCE=1`: once, not looped, ending at the recording's first
  START+SELECT with `[debug] pad playback done` in the log (`stutter.py` stops counting there).
  `PORT_PAD_PLAY_QUIT=1` then closes the game as START+SELECT does (into `PORT_QUIT_LAUNCH`), once the PC has
  fetched `GET /log` (`/log-keep` doesn't count), or after 60 s with no request.
- **The game's network console** is a build option: `make PORT_DEBUG=1 PORT_NET=1`. `PORT_LEAN=1` leaves the
  whole harness out unless `PORT_DBG_HARNESS=1`, which the playback needs. `GET /` now shows the playback's
  state; `GET /sum/NAME` a file's size and FNV-1a, to check an upload.
- **bw2-host** (`port/tools/bw2_host`, `make` -> `/3ds/bw2-host.3dsx`): our own small app in ftpd's place,
  HTTP on port 8081. It gets, puts (to `.part`, renamed when whole), checksums, lists, deletes files and makes
  folders anywhere on the SD card, launches any 3dsx (Rosalina's `hb:ldr`, as the game's own relaunch) or
  installed title (`/title/ID`), and reboots. The test settings close the game into it.
- **`port/tools/scripted_run.sh OUT.log app=... env=... save=... input=...`**: through the game's console
  (8080) or bw2-host (8081), whichever answers: the files up and checked, the game (re)launched, the playback
  waited on, the log fetched and summarized.

The recorded walk is followed exactly: its 613 archive opens in the same order in every playback. The same
build in four playbacks: 4.1, 4.1, 3.8, 3.8 stutters a second (hand walks varied ~15%).

**The 2D's change checks, by part, and the BGs' hash kept (2026-12-29).** `[2dsplit]` lines now time both
engines' checks by part, and engine A's shown-VRAM hash by part. A field frame on the Old 3DS: engine A's check
~0.75 ms of core 0, of it ~0.38 ms the shown VRAM's hash, ~0.35 of that the BGs' (`BgKeyT`: every entry of
each shown map, then the tiles they use); engine B's ~0.9 ms of core 1's. From a taken state, `BgKeyT` reads
the take's shadow (`sMapShadowA/B`), which counts the takes that changed it (`sTakeGen`, with
`NitroPort_Render2DFast`): with the same count, registers and BG palette, the BGs' part is kept (not with
extended palettes, VRAM the take doesn't copy). The scripted walk: the BGs' part 345 -> 22 us a frame (kept 812
times, worked out 106), engine A's check 720 -> 396 us, B's 882 -> 337; the frame hook's 2D 2.56 -> 2.27 ms; the
replay's pictures as the console's (the older recordings' one differing each, as before); nothing stale on
either screen (the user, watching a playback).

**Engine A's take, halved (2026-12-29).** The take timed by part (`[2dsplit] engine A's takes`): ~1.04 ms each
on the Old 3DS (one every other field frame): copies 165 us, the maps' compare 285, their tiles 581 (the walk
of 2,312 map entries for the same ~100 tiles each time). Now: each BG's taken tiles are kept as a list, taken
again from it while its map came out of the take the same (`sTakeGen` unchanged; the BGs before it from their
lists too, so the walk's de-duplication is the same; not with an H-blank effect); the 32-byte blocks are
compared word by word inline, not by a `memcmp` call each; each engine's take copies only what its picture
reads (the registers to 0x400 and engine B's block, its own half of the palettes and OAM: 3-4 KB, not 12).
The scripted walk: copies 44 us, maps 141, tiles ~200-240; the take ~0.44 ms; the frame hook's 2D ~1.9 ms a
field frame (2.56 before the BGs' hash was kept). The replay's pictures and redraws as before; nothing wrong on
either screen (the user, watching a playback).

**The game thread's GX intake (2026-12-29).** With the SDK's 3D sources instrumented in profiling builds too
(`port/nnsys/Makefile`, `PORT_PROF=1`), over half of the game thread's samples in the field were its GX
intake: `NNS_G3dGeBufferOP_N` 29%, `NNS_G3dGeSendDL` 24% (the port's FIFO code under them). The replay's
threaded profile of a field scene: the game thread's side ~630 K instructions (`fifo_words` with the packets'
scan, the ring's copy and the draw groups' hash ~330 K; single commands' decode and ring entries ~130 K; the
shadow's matrices and box tests ~120 K). The port's `NNS_G3dGeBufferOP_N` now sends a command and its parameters
in one FIFO call (it sent the command word alone, then the parameters: the word-by-word decoder and a ring
entry a command), and the hash's loop takes four words a turn (the same hash): ~547 K, the same scenes in all 42
replays (`GX3D_REPLAY_MERGE1` merges a word alone with the FIFO record after it, as the port now sends them).
On the console (four scripted walks, alternating): within the walks' noise.

**The draw groups' hash on the geometry thread: tried, taken back (2026-12-29).** The geometry thread worked the
blocks' hash out from the ring itself instead of the game's thread as it copied them (the same scenes in all
replays, the game's side's GX 547 K -> 380 K instructions a field scene). Five alternating scripted walks: the
game's thread 8.32 -> 8.01 ms a field frame, but the geometry thread behind more often (scenes left out 210 ->
249 a walk) and the stutters 3.65 -> 4.0 a second: core 1's geometry sets the field's pace, as with the second
stage on core 1. `scripted_run.sh` now waits for a game whose walk is done to close before a run.

**The texture pass's look-ups (2026-12-29).** A `[gpuprep]` line now counts a scene's texture hashes, their
time and bytes: a field scene hashes ~34 textures, ~47 KB of texels and ~1 KB of palettes (no 4x4 ones on the
walk), ~1.1 ms of the pass's ~1.6, near what reading those cold bytes costs (a read-ahead, PLD a line, made the
pass 18-26% slower in a same-session A/B: taken back). Each batch's texture was found by searching the 256 cache
entries (~100 bytes each, ~25 KB: past the data cache) for each of ~70 batches; a small index by texture and
palette goes first now, checked against the entry's own fields (a stale slot is only a search): the pass ~1,590
-> ~1,320 us a field scene. Textures stay hashed every scene (exact: the user's choice; checking unchanged ones
less often would have saved ~0.7 ms, a change up to ~130 ms late).

**The batches and edges, by part; the GPU path's draws on the raw path; the raw draws and the port's uniforms
(2026-12-29).** `[gpuprep]` lines split a scene's batches and edges: in the field the GPU path's draws ~0.8 ms
(~19 a scene through `C3D_DrawElements`, ~40 us each), the batches ~1.7, no ID pass nor outlines; and the
batches' tails: 29 of 36 batches translucent, ~1 ms of their two draws and the state between (putting that state
out once before each draw saved ~7%: not kept). `draw_elements` writes the SDK libcitro3d's
`C3D_DrawElements` commands itself under the raw path's conditions: ~95% of them, the GPU path's draws ~560 us.
And the raw draws (`draw_arrays`, `draw_elements`) now go through citro3d while a uniform the port sets between
draws (the stereo strength, the texture coordinates' shift, the view's matrix) waits to be uploaded:
`batch_stereo`'s flat batches drawn raw took the batch before's stereo strength with the 3D slider up (since
the raw path took most draws). No visual bugs (the user, watching two playbacks). `scripted_run.sh`: a log cut
short as the game closed is taken from the card through bw2-host.

**The fades' compose (2026-12-29).** Frames without the 3D layer (fades, doors, map changes) are composed by
the CPU (the GPU's compose needs the 3D): the top screen's compose 7.4 ms a frame in those stretches of the
scripted walk, the present's hand-off ~3.6. `NitroPort_ComposeScreen` now fills a whole fade (the master
brightness at 16: white or black whatever is under it, as `Brighten`/`Darken` give) and does a fade over the 2D
alone through two tables made for the frame's factor (red and green together, then blue: every 15-bit colour,
both modes and all factors the same as the per-pixel math, checked). The walk's CPU composes: 1,788 the 2D as it
is (a copy), 382 fills, 363 table fades, 98 with the 3D or the front 2D; the top screen's compose 7.44 -> 3.16 ms
a frame there. No visual bugs (the user, watching two playbacks). The present's hand-off is as it was: the
picture changes each frame of a fade, and its one-colour shortcut is the GPU compose's alone.

**The CPU-composed pictures' tags from their compose (2026-12-29).** The present hashed each upper picture the CPU
composed (96 KB) to see whether its slot had it already. Now the compose's kind says it: the 2D as it is, the
2D's tag (kept while engine A isn't drawn: `sUnderHash`); a whole fade's fill, its colour's; a fade over the 2D,
the 2D's tag with the fade's mode and factor; else hashed as before. The same content always the same tag. The
walk: 919 pictures tagged so, the present's hand-off in the CPU-composed stretches 3.60 -> 3.01 ms a frame; no
visual bugs (the user, watching a playback).

**The 3D pictures as shown, and frame caps tried (2026-12-29).** The `[frametime]` line counts the 3D pictures as
the drawing thread finishes them; a `[shown]` line now counts them as the display takes them for the screens,
by the screen's own V-blanks apart (citro3d's frame counter, through `NitroPort_ScreenVBlanks`), and
`stutter.py` sums those up too ("3D pictures shown": median, spread, stutters among them). On the scripted walk
the shown ones: ~16 a second, ~2.4 stutters (4+ V-blanks) a second, ~15% of them, against ~3.7 a second
counted as drawn. Frame caps were tried and dropped (two scripted walks each): at most 30 a second, the
1-V-blank catch-ups gone but the stutters the same (2.4-2.7 a second); at most 20 (each picture held to 3
V-blanks), worse whatever was done with the scenes: each third left out, 4.2-4.5 stutters a second (34%), left out
only while a picture waited, 4.5-5.0, none left out, 3.9-4.1, with 12 pictures a second shown: the field's new
pictures come ~3.7 V-blanks apart on average with a fifth 4+ apart (the geometry thread behind), and a cap only
holds back the early ones.

**The follower's party look-up kept (2026-12-30).** `FollowerObjCode` read the party each frame (egg, HP, then the
first healthy one's species, form and sex), and each read decrypts the Pokemon's data and encrypts it back: the
game's thread's encryption functions 3.1% of its samples in the field. Its answer is now kept while the party's
stored bytes hash the same (a read leaves them as they were; a change of HP, a Pokemon or the order changes
them), the hash a word at a time: the encryption 1.2% (the game's own reads). The follower as before, changing with
the lead and after a faint (the user).

**Compiled draw groups, tried and taken out (2026-12-30).** The replay's group census
(`GX3D_CFLAGS="-DGX3D_REPLAY_MERGE1 -DGX3D_GROUPCENSUS"`, printed at exit) sorts the drawn vertices by their
draw group: the big field maps (recordings 2788, 2977, 801) 73-77% in repeat groups with a box, in view; the
other recordings (few groups, all in view, lit animated models: battles, probably) 31-36%, and 52-61% in
skinned groups (a matrix restore every ~1.4 vertices). It also counts `shade()`'s misses that the same
transformed normal and lights gave before: 98% of them in those recordings, in the same scene
(`GC_PER_SCENE=1`), as the light cache forgets at each restore: ~13% of core 1 there, ~2% on the big maps.
Compiled groups (a repeat group in view decoded once, its absolute vertices and coordinates run through
`submit_vertex`): every scene the same in all 42 replay runs, but only 2.92 to 2.89 M ARM instructions a
scene (core 1 ~2%): the commands' reading was ~50 instructions a vertex, the compiled run ~35, and
`work_packets`' time is mostly the scene's state commands. `submit_vertex` (~200 a vertex: the transform's
rows with their saturation, the ring's stores) is the cost; a loop of its own for such groups ~9% at best.
Not kept.

**The Pokemon Center (2026-12-30).** The user's recording there (`center-input.bin`, its geometry `gxrec-1886`)
found three things. *Matrix read-backs:* the game read the clip matrix back ~8 times a frame, and each read drained
the geometry thread on core 1 first, ~17 ms of waiting a frame. `NitroPort_Gx3dSyncResults` now answers from the
shadow's matrices (`sShadow.clipDirty`), not the drained engine; the sync check (`-DGX3D_SYNCCHECK`) compared both
in ~1,500 read-backs over all 14 recordings: none differed. `PORT_GX3D_RBDRAIN=1` (debug builds) drains again.
*Box tests:* a draw group found in view skips its box test for the next `PORT_GX3D_SEEN` (4) times it's seen: the
geometry thread 12.8 to 11.4 ms busy a frame, the stutters the same (core 0 was the limit). *W-buffered scenes:*
the GPU path took no W-buffered scene (940 refused in the replay), so the Center's 2,579 triangles a scene went
through the CPU's pipeline; it now takes them, the depth written as the CPU's `-1/W` (`port_gx3d_vertex.c`, `exact`):
446 left to the CPU. Console A/B on the recording: stutters 6.4 to 1.4 a second, pictures shown 12.2 to 15
a second; the user: "the pokemon center feels awesome". `PORT_GPU_WBUFFER=0` (debug builds) leaves them out again.

**A route's edge: the card, the bottom screen, the sign (2026-12-30).** Walking back and forth between a route and
a town (the user's recording, `recordings/cross-2026-12-30`) stuttered at each crossing. *The card:* each place's
music read the same two 4.8 KB pieces of the sound archive from the SD card at every crossing, 20-30 ms each; the
read log had them, but last in its order and without memory left for them by then. The pack now keeps the last 32
small reads that went to the card (`rep_read`, up to 16 KB each; `PORT_REPEATS=0` off): 3 card reads left in the
walk, every crossing after the first copied; the stutters the same in the A/B. `PORT_PAK_MISSLOG=1` logs each read
that goes to the card (`[cardread]`). Leaving the read log's pieces of resident files out at its load was worse:
those pieces serve the reads before the resident set is filled. *The bottom screen:* its `2dB(core1)` probe said
8-9 ms a frame on the route, but it's drawn twice a second there, below the geometry thread on core 1: the time is
preemption. Not drawn again at all (a test), the stutters were the same. *The sign:* the place name sign is BG3
shown only inside the OBJ window, its window's sprites sliding with the name's sprites; each of its frames had engine
A drawn again on ~70 lines (12-17 ms), and with it not drawn again at all (a test) the crossings' stutters halved
and the scenes left out went from ~140 to 10. A faster window sprite (a tile's row read once, `DrawObjs`) saved 11%
of a slide's frame, too little to measure. A state taken with the sign (`ObjSignOf`) is now drawn without it (BG3,
the sprites and the OBJ window off in the copy, `ObjSignTake`; a recording keeps the state as it was), and the GPU
draws the sign over the 2D in front (`NitroPort_Render2DObjSignGpu`, `sign_pass`): one texture, BG3's lines and the
name's sprites in rows 64-159, made again only when what it shows changes (5-7 times a sign, as its sprites come on
and go); the window's runs line by line as quads (its sprites aren't rectangles), kept while they don't move, and
the sprites' quads back to front. Where the GPU doesn't compose, it's pasted over the picture after the draw instead
(`NitroPort_Render2DObjSignPaste`, taken off before the next; on the wider canvas only the lines drawn over are
pasted again). Pasting alone gained nothing: the picture changed each frame the sign moved, and its conversion for
the GPU (~1 ms) and the paste (~0.85 ms) cost what the drawing had. The 2D replay checks all three ways against the
console's pictures (`REC_OBJSIGN=1` pasted, `2` the wider canvas's, `3` the GPU's quads drawn as it samples them):
every frame of the 7 recordings the same. Console A/B on the walk (`PORT_OBJSIGN=0` the old way): the crossings'
stutters 1.79-2.25 to 1.44-1.62 a second, scenes left out ~138 to 33-42, pictures shown 24 to 26 a second; the
user's own play there 0.7 stutters a second shown. `PORT_OBJSIGN_GPU=0` pastes it always.

**Snow (2026-12-30).** `PORT_WEATHER=<n>` (`include/system/zone_weather.h`'s numbers: 1 snow, 2 rain, 4 a blizzard)
sets a weather in every zone where the bicycle can be ridden (`GetWeatherAll`, `NitroPort_ForcedWeather`), to test the
field with one. The snow's flakes are engine A's sprites (the weather's own `ClActUnit`), so with them moving
engine A was drawn again 30 times a second (5-7 ms each) and its picture converted for the GPU each time (6-7 ms):
5.6-5.8 3D pictures a second on the walk. The weather now tells the port whether its particles are up
(`FieldWeather_Update`, `NitroPort_SetWeatherSprites`), and while they are the renderer leaves the sprites out of
the picture (NitroRender2DSplit.gpuObjs 2, the other port's machinery: `GpuObjsOf`, the atlas, the places from OAM
each frame, `NitroPort_Render2DObjPlaces`) and the GPU draws them as quads from the atlas's texture (rows made again
as they change), on the DS's columns after the 2D in front (before it when they're behind its layer,
`gpuObjsUnder`) and on the wider screen's sides (`wide_sides`, the DS's x -32 to -1 and 256 to 287, at 1.25).
With the sign up, its OBJ window kept the sprites in the picture, and the flakes (priority 3, behind BG3) broke
the sign's own rules: the sign now takes only its own sprites (the window's and those in front of BG3), the others
left in the picture's state for the weather's way, drawn before the sign. The 2D replay (`REC_GPUOBJS=1`, with
`REC_OBJSIGN=3`) has every frame of the 16 recordings as the console had it; engine A drawn 17 to 1 times in the
town's snow, 95 to 2 at a crossing in it. Console, the walk in snow (`PORT_OBJS_GPU=0` the old way): 5.6-5.8 to
14.8 pictures a second, then with the sign's fix 19-20 (the crossings 15.6 to 23); the user's own play in the snow
26.1 a second, 0.6 stutters.

**The season's screen over the snow (2026-12-30).** What looked like a building's door being slow in the snow was
the season's screen ("Winter", shown on going outside the first time after the season changed: the test save is
autumn's): the 3D off, BG3 (priority 0) black all over, the flakes (priority 3) still falling behind it. Each
move marked their lines, and engine A was drawn whole on the CPU about 30 times a second, ~15 ms each, for a picture
that didn't change. `ObjCoverLines` finds each line's text BG opaque all across it (every pixel of the tiles it
shows there not 0, a word at a time), now and in the registers drawn last, with no windows and no alpha blend with
the sprites under it; `OamChangedLines` then leaves out a changed sprite behind it on those lines
(`MarkObjLinesCovered`). `PORT_OBJ_COVER=0` marks them all again. The 2D replay: no picture of the 16 recordings
differs; the season's screen drawn 17 to 2 times; the check ~0.36 ms a frame there (ARM profile), next to nothing in
the town. Console A B B A on the walk: engine A's 2D in seconds 27-30 ~11.5 to ~7 ms a frame, second 30 at full
speed. Not yet: the screen's text fading in and out (BLDY's steps, with the hidden flakes moved too: BLDY's own
way needs OAM unchanged) and the fade back to the town (an alpha blend on BG3 over the 3D, which keeps the flakes
from the GPU) are still drawn whole.

**The Pokemon Center with the slider up, both cores full (2026-12-31).** After the Center's fixes it shows ~20 3D
pictures a second in its busiest views (the counter), 2 and 3 V-blanks apart by turns and 1-3 a second 6-7 apart: the
geometry thread (core 1) made ~23 of the 30 scenes a second, and core 0 had the game (~6.9 ms a frame), the display
(~3.6 ms) and the 3D's drawing (~11.6 ms a scene for both eyes: the GPU path's vertices' screen positions and depths
2.7-3.4 ms, their depths spread 1.1, the setup 1.3-1.8, the CPU path's triangles 1.0, eye 0's list 2-3, the second eye
~1.8). Tried, console A B B A on the recorded walk, none kept:
- Each picture held till a set time after its scene (the pace): the 3-V-blank gaps 26% to 11-15%, but gaps of 7+
  doubled and 50-100 ms of lag; the user's play no better. `~/pokebw2-backups/console-2026-12-30/pace2.patch`.
- The audio thread on core 0: 1.5 more pictures a second, slightly more long gaps and slow game frames.
- Draw groups whose box is inside the view taken whole by the GPU path (their vertices through the matrix, their
  polygons made and their sides tested by the second stage on core 0; bit for bit the same scenes in the replay):
  the geometry thread 15.2 to 13.1 ms a frame, scenes left out 3.7-4.9 to 1.9-2.7 a second, game frames over 33 ms
  5.5-7.2% to 4.5%, but the pictures shown the same: core 0 is the limit then. The user saw no change.
  `~/pokebw2-backups/console-2026-12-30/gpu-groups.patch` (with `PORT_GX3D_DEFER=0`).
A steady 30 there needs ~20% off core 0 as well, and what's left there is the game's own work and math that must
match the CPU path's to the bit. Kept from it: the GPU path lights every vertex of a polygon (`gpu_emit`: a quad
across the view's side whose first triangle was all outside it left a vertex unlit, its colour the one before), and
the replay's dump hashes the GPU path's draws, vertices and indices (`GX3D_DUMPV=n` lists scene n's,
`GX3D_SAMEDRAWS=1` counts the draws the same as the scene before's) and works out the GPU path's vertices as the
drawing thread does, for the profile.
