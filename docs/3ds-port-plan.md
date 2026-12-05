# Nintendo 3DS port plan

This is the milestone plan for the native 3DS port described in
[3DS port](3ds-port.md). Each milestone has a deliverable, an exit criterion
and the work it depends on. The order is chosen so the game reaches its title
screen early and every later feature can be tested against a running game.

## Ground rules

- The matching build stays byte-for-byte. Port code is behind
  `SDK_PORT_3DS` or lives in `port/`.
- The game's own C is not rewritten. The port supplies the hardware and the
  platform, not the game.
- Every milestone ends with both ROMs still matching and the port build
  compiling without warnings.
- The data pack is built from the player's own ROM and is never committed.
- The port is tested on a real 3DS, not in an emulator: this machine has no
  RAM to spare for one. The ROM is a plain `.nds` dump of Black 2 or White 2,
  USA, matching `b2_us.sha1` / `w2_us.sha1`.

## Status

| Milestone | State |
| --- | --- |
| M0 scaffolding | done: all game and SDK sources compile for `TARGET=3ds`, the libraries and the ELF link, `pokebw2.3dsx` is built |
| M1 boot to the title screen | done: the program boots in Azahar, plays the intro movie, and reaches the title screen (the movie-end stall is fixed by the stall pump; see the frame model in 3ds-port.md) |
| M2 2D renderer | done: both DS pictures, two layers (behind and in front of the 3D), BG/OBJ mosaic, display capture |
| M3 3D renderer | done: command capture, CPU rasterizer, compositor, toon/highlight and anti-aliasing, dual 3D and display capture; the PICA200 classic path is ported and draws the scenes on the GPU, with the title's known issues below; fog, the sun-shadow stencil and the GPU compositor are not ported |
| M4 audio | done: the original ARM7 sequencer runs on the 5.2095 ms tick, mixed through NDSP |
| M5 overlays and save | overlays are linked and reset by their own data sections; the raw 512 KB save is wired |
| M6 60 FPS | done: the in-between scene is rasterized with each scene and shown on the V-blank after it |
| M7 stereo 3D | done: the 3D slider shifts each eye around the scene's convergence, both blitted to the upper screen |
| M8 full resolution | partly: the DS's 256x192 is drawn at 1.25x (320x240); the wider 320-DS-pixel canvas and `smooth3d` are not done |
| M9 Wi-Fi | done as a virtual radio: WM requests answered with no one around, scans find no parent; DWC/infrared are not implemented |
| M10 polish and release | the `.3dsx` builds; the builder, `.cia` forwarder and player README are not done |

The current program's `NitroPort_OnFrame` draws the two screens in two layers
with `NitroPort_Render2DSplitIfChanged`, composites the 3D between them
(`port_compose.c`), applies the display capture, reads the buttons and touch
screen, and blits the pictures at 1.25x. That is the loop the hardware test
exercises.

## M0 — Scaffolding

**Deliverable**

- `port/` tree with `nitro/`, `nnsys/`, `twl/`, `game/`, `pak/`, `builder/`,
  `tools/`, `patches/`.
- A `port/Makefile` (or `port/build.py`) that compiles the game's C and the
  three SDKs with devkitARM.
- `SDK_PORT_3DS` defines and the port's include paths.
- A PC target (`host32`) so the game can be run without a screen for quick
  checks.

**Exit criterion**

- `make -C port TARGET=3ds` produces `libnitro.a`, `libnnsys.a`, `libtwl.a`
  and the game objects.
- `make -C port TARGET=host32` produces a PC program that links.
- `python3 configure.py && ninja` still matches both ROMs.

**Work**

- Copy the reference port's `common.mk` flags and adapt the source lists to
  BW2's in-tree libraries.
- Add the GCC compatibility patches for the libraries' MWCC `asm` functions.
- Add the `SDK_PORT_3DS` guards to `include/types.h` and the few game files
  that need them.

## M1 — Boot to the title screen

**Deliverable**

- The 3DS program starts the game's `main()` on a 3DS thread.
- `SystemInit`, `GFLAppInit`, `GFL_ArcSysInit`, `GFL_OvlManagerInit` and
  `GameInit` run.
- The data pack is read through `FS_*`.
- The game reaches the title screen and its first frame.

**Exit criterion**

- The program boots on a 3DS (or Azahar) and shows the title screen.
- The log says the pack opened, the overlays loaded and the first frame ran.
- No crash, no infinite wait.

**Work**

- Memory map (`port_memory.c`), I/O registers (`port_ioreg.c`), DMA
  (`port_dma.c`).
- Threads and interrupts (`port_thread.c`, `port_os.c`).
- ARM7 services (`port_arm7.c`): card, RTC, PM, touch, sound, wireless.
- FS backed by the pack (`port_fs.c`, `port/pak`).
- Overlay table and loader (`port_overlay.c`, `port/tools/game_overlays.py`).
- TwlSDK stubs for `PM_*`, `SCFG_*`, `SNDEX_*`, `CAMERA_*`.
- The V-blank frame hook for `OS_WaitIrq`.

**Risks**

- `ov169` placement.
- The DS arena size.
- The game's first frame may wait on a service the port does not answer yet.

## M2 — 2D renderer

**State: done (2026-11-14).** The renderer draws both DS pictures in two
layers, with BG/OBJ mosaic and display capture. The wide canvas's parts exist
but BW2's window anchors are not made.

**Deliverable**

- The DS's 2D picture is drawn in software: BG modes 0–5, OBJs, windows,
  blending, master brightness, H-blank register changes.
- The title screen, menus and text boxes render correctly.

**Exit criterion**

- The title screen and the first menu look like the DS's.
- The renderer's PC tests pass.
- No 3D is needed yet.

**Work**

- Port `port_render2d.c` from the reference port.
- Add BW2's BG modes and features.
- Add mosaic (`G2_BG*Mosaic`, `NNS_G2dSetRendererOverwriteMosaicFlag`).
- Add display capture (`GX_SetCapture`).

**Risks**

- Display capture and mosaic are new renderer work.
- BW2's UI may use BG configurations Platinum does not.

## M3 — 3D renderer

**State: the PICA200 classic path is ported (2026-11-14), with the title's
known issues below.** The geometry engine is captured, the CPU rasterizer
draws it (toon/highlight, anti-aliasing, edge marking), the compositor puts
it between the 2D layers, and the dual-3D display capture is wired. The
title screen renders end to end in Azahar. `PORT_GPU=1` (the default) draws
each scene with the PICA200 (`port_gx3d_pica.c`, the reference port's
classic path stripped of its compose/shadow/xBRZ passes) into a 256x192
RGBA8 target with a D24S8 depth/stencil buffer, reads it back and publishes
it through the same image ring the CPU rasterizer uses; `PORT_GPU=0` keeps
the CPU rasterizer, for comparing. Known issues at the title: the W-buffer
depth map was inverted and the Kyurem's body (texture `0c937050`) washed
the screen white — fixed 2026-11-14 (the depth is the W, normalized
linearly; see 3ds-port.md). What remains: the glow's overlapping quads at
nearly the same depth resolve to different winners on the GPU than the CPU
(the GPU's exact float map vs the CPU's fixed-point quantization, so each
samples a different glow layer's texels; the title still reads correctly),
and the GPU image has only fully opaque or fully transparent pixels (the
translucent pass isn't there yet). Not done: fog,
the sun-shadow stencil, the GPU compositor (`port_compose_pica.c`), and the
in-between scene on the GPU (the interpolation is off while the GPU draws,
so the title runs at 30 fps).

**Deliverable**

- The DS geometry engine is emulated and the scene is drawn by the PICA200.
- The field, battles and encounter effects show their 3D.

**Exit criterion**

- The field's overworld renders at the DS's resolution.
- A battle scene renders.
- The 3D registers (fog, edge marking, alpha test, toon table) are honoured.

**Work**

- Port `port_gx3d.c` (command capture, matrices, lighting, clipping).
- Port `port_gx3d_pica.c` and `port_compose_pica.c` (Citro3D drawing).
- Port the vertex shaders.
- Add BW2's dual 3D and display capture paths.

**Risks**

- BW2's 3D is heavier than Platinum's; the geometry thread must keep up.
- Display capture interacts with the 3D layer.

## M4 — Audio

**State: done (2026-11-14).** The original ARM7 sequencer (`port/nitro/arm7/`)
runs on the 5.2095 ms tick, the sound chip is emulated, alarms are queued for
the game thread, and NDSP plays 32768 Hz stereo from an audio thread. Not
verified on hardware.

**Deliverable**

- The real ARM7 sequencer runs on an audio clock.
- BGM, sound effects and streams play.

**Exit criterion**

- The title screen's music plays.
- A battle's sound effects play.
- The sound thread keeps up with the speaker.

**Work**

- Port `port_snd.c`, `port_sound_chip.c` and the ARM7 sound command queue.
- Use the corrected 5.2095 ms tick.
- Keep the game's sound thread sleep/wake around the V-blank.

**Risks**

- Audio sync is sensitive to the clock; the reference port documents a 1.9x
  speed bug.
- BW2's five players and 16 tracks must fit the port's queue.

## M5 — Overlays and save

**Deliverable**

- All 344 overlays load, reset and run their static initializers.
- The save is read and written as a raw 512 KB file.

**Exit criterion**

- The game can enter a menu that loads an overlay, leave it, and re-enter.
- A save is written, reloaded and shows the same trainer data.
- The gifts and keys regions survive a save.

**Work**

- Finish the overlay table and loader.
- Resolve `ov169`'s placement.
- Port the backup SPI service to the save file.
- Check the save layout against `src/system/save_table.c`.

**Risks**

- `ov169` runs from VRAM at `0x06898020`.
- The overlay manager's 20/4/4 limits must match the DS.

## M6 — 60 FPS

**State: done (2026-11-14).** The geometry thread rasterizes the scene and its
in-between scene; the frame hook shows the in-between one on the V-blank after
a new scene, then the scene. No speed option exists to turn it off.

**Deliverable**

- The field runs at 60 FPS by interpolating the 3D between game frames.
- 2D is published once per game frame.

**Exit criterion**

- The field shows 60 FPS with smooth motion.
- Turning the option off returns 30 FPS.
- The speed option turns interpolation off when not 1x.

**Work**

- Port `NitroPort_Gx3dMidOf` and the in-between scene.
- Drive the compositor from the V-blank between game frames.
- Add the `NITRO_OPT_FPS60` option.

**Risks**

- Interpolation must not break scenes with changing geometry.
- The game's 30 Hz logic must not see the extra frames.

## M7 — Stereoscopic 3D

**State: done (2026-11-14).** The 3D slider's strength shifts each projected
vertex per eye around the followed convergence distance; both eyes are
rasterized and blitted to the upper screen's left/right framebuffers. Flat
vertices stay at screen depth. Not verified on hardware.

**Deliverable**

- The 3D is drawn twice, once per eye, with a per-scene convergence distance.
- 2D stays at screen depth.

**Exit criterion**

- The field and battles show stereo 3D on a 3DS.
- The strength option changes the effect.
- Flat orthographic 3D is handled.

**Work**

- Port the stereo vertex shader.
- Compute the scene convergence from the 5th/95th percentile of `w`.
- Add the stereo option.

**Risks**

- Convergence must follow scene changes without popping.
- Stereo doubles the 3D cost; the geometry thread must keep up.

## M8 — Full resolution

**State: partly done (2026-11-14).** The DS's 256x192 is drawn at 1.25x: the
lower screen fills 320x240, the upper screen's 320x240 sits in 400x240, with a
nearest-neighbour blit. Not done: the wider 320-DS-pixel canvas with BW2's
window anchors, and `smooth3d` (2x and downsample).

**Deliverable**

- The DS's pictures fill the 3DS's screens.
- 3D is drawn at the screen's resolution.
- 2D is drawn on a 320-wide canvas.

**Exit criterion**

- The lower screen's 256x192 fills 320x240.
- The upper screen is 320 DS pixels wide (400x240).
- The 3D is sharp, not enlarged.
- `smooth3d` renders at 2x and downsamples.

**Work**

- Port `port_upscale.c` and the compositor.
- Add the wider-screen layout for BW2's UI, or start with the DS layout in the
  middle.
- Add the `smooth3d` option.

**Risks**

- BW2's UI needs its own window anchors and screen splits.
- The wider screen may break text boxes and menus.

## M9 — Wi-Fi (optional)

**State: done as a virtual radio (2026-11-14).** `port_wm.c` answers the WM
requests (initialize, enable, power, parent, scan, measure) with nobody around
and keeps the status fields the game's library reads; WVR starts and stops.
Scans find no parent, connections fail, channels are empty. DWC, VCT and real
infrared are not implemented.

**Deliverable**

- `GFL_NetBoot` and `NetSystem_*` answer correctly.
- Wi-Fi and infrared are either stubbed or implemented.

**Exit criterion**

- The game's main loop and memory-priority logic work with Wi-Fi off.
- If implemented, a connection can be made.

**Work**

- Stub `GFL_NetBoot`, `NetSystem_CountConnected`, `GFL_NetIsWifi`,
  `GFL_NetIsInfrared`.
- Answer the wireless ARM7 service as a radio with nobody around.
- Optionally port `port_wm.c` and the DWC/VCT layers.

**Risks**

- BW2's Wi-Fi is light, but the stubs must not change the game's behaviour.

## M10 — Polish and release

**State: not done (2026-11-14).** The `.3dsx` builds; the builder (ROM
verification, NitroFS pack), the `.cia` forwarder, the player README and the
full verification checklist are not made.

**Deliverable**

- A `.3dsx` and optionally a `.cia` forwarder.
- A builder that verifies the ROM, extracts NitroFS and packs it.
- Documentation for players: where to put the pack, the save and the log.

**Exit criterion**

- A clean build from a fresh clone produces the program.
- The builder produces a pack from a verified ROM.
- The program boots, saves and reloads on a 3DS.
- Both ROMs still match.

**Work**

- Port the builder (`extract_rom.py`, `pack.py`, `verify_rom.py`).
- Add the `.cia` forwarder and icon.
- Write the player README.
- Run the full verification checklist.

**Risks**

- The pack format must stay compatible with the reader.
- The `.cia` forwarder depends on Luma3DS's homebrew loader.

## Dependency graph

```text
M0 scaffolding
  |
  v
M1 boot ──► M2 2D ──► M3 3D ──► M4 audio
  |            |          |
  |            +----------+──► M6 60 FPS ──► M7 stereo ──► M8 full resolution
  |
  +──► M5 overlays and save
  |
  +──► M9 Wi-Fi (optional)
  |
  +──► M10 polish and release
```

M1 is the critical path. M2 and M3 can be developed in parallel once the
frame hook works. M5 can start as soon as the overlay table is ready. M6–M8
need M3. M9 and M10 can run late.

## Verification checklist

For every milestone:

1. `python3 configure.py && ninja` matches both ROMs.
2. `tools/decomp/check_style.py` passes on changed C.
3. The port build compiles without warnings.
4. The program boots and reaches the milestone's screen.
5. The log has no unexpected waits or crashes.
6. The save survives a reload.
7. The frame rate and stereo options behave as documented.

## Open decisions

- **Wider screen first or later.** Start with the DS layout in the middle of
  the 3DS screens, then add the wider layout. This keeps M2 and M3 simple.
- **Wi-Fi now or later.** Stub it in M1 and defer real Wi-Fi to M9.
- **Heap size.** Keep the DS arena until measurements show a need to enlarge
  it.
- **`ov169`.** It runs from VRAM at `0x06898020`; its label address only has to
  be distinct and in the main region for the collision check.
