#ifndef POKEBW2_DEBUG_DEBUG_H
#define POKEBW2_DEBUG_DEBUG_H

/*
 * The port's debug harness for testing on the console, compiled only into
 * PORT_DEBUG=1 builds (port/game/Makefile): an HTTP console on the 3DS
 * itself, scripted and recorded input, frame and state snapshots, and a
 * self-restart that runs a build uploaded over the network. All of it is
 * for the test loop in docs/3ds-port.md; a release build compiles every
 * hook to nothing.
 *
 * The HTTP console (default port 8080, off with PORT_NET_SERVER=0 in
 * sdmc:/3ds/Black-And-White-2-3DS/env.txt):
 *
 *   GET  /                status text
 *   GET  /log             log.txt (flushed first)
 *   GET  /log.prev        the previous boot's log
 *   GET  /snapshot.bin    a full state snapshot (main memory, I/O, VRAM, the
 *                         two screen pictures) written to the SD card
 *   GET  /input.bin       the input recording written out
 *   GET  /frame00-top.bmp (and the other frame captures) one captured BMP
 *   GET  /restart         relaunch the app (Rosalina's hb:ldr target is the
 *                         /app.3dsx build; a plain exit when there is none)
 *   PUT  /cmd.txt         a script of remote commands (see debug_remote.c)
 *   PUT  /env.txt         new switches, read by the next launch
 *   PUT  /input-play.bin  an input recording to play back, looping
 *   PUT  /app.3dsx        a new build for /restart to run
 *
 * The DS's button bits, active high, as DsButtons makes them.
 */
#define DS_A 0x0001
#define DS_B 0x0002
#define DS_SELECT 0x0004
#define DS_START 0x0008
#define DS_RIGHT 0x0010
#define DS_LEFT 0x0020
#define DS_UP 0x0040
#define DS_DOWN 0x0080
#define DS_R 0x0100
#define DS_L 0x0200
#define DS_X 0x0400
#define DS_Y 0x0800

/* Sets the app to run again when it exits (Rosalina's hb:ldr), main_3ds.c. */
void Port_RelaunchSelf(void);

#if PORT_DEBUG

void Debug_Init(void);
void Debug_Shutdown(void);
/* env.txt's switches into the process environment, before the port's
 * start-up reads (PORT_GPU, PORT_GPU_AB); Debug_Init does it too. */
void Debug_EnvLoad(void);

/* Once a frame, from NitroPort_OnFrame, with the frame's effective input:
 * records it, runs the remote scripts, takes snapshots and answers the
 * console's restart. */
void Debug_OnFrame(u16 held, int touchDown, u16 tx, u16 ty);

/* Once a frame, after the swap: the framebuffers this frame was blitted
 * into (the ones now on the screen). Dumps them beside the BMPs so the
 * port's framebuffer bytes and the emulator's picture can be compared. */
void Debug_FrameFb(const void *fbTop, const void *fbBottom, const void *fbTopRight);

/* Replaces the frame's real input with the recording or script, before the
 * buttons reach the game. */
void Debug_OverrideInput(u16 *held, int *touchDown, u16 *tx, u16 *ty);

/* The game reads its keys, once a game frame (NitroPort_GameFrameInput):
 * the recording takes the input then, and a game-frame playback gives it
 * (1, with the input to set). */
int Debug_GameFrameInput(u16 *held, int *touchDown, u16 *tx, u16 *ty);
/* A game-frame playback owns the input: the real touch screen is left out. */
int Debug_GameFrameInputOwned(void);

/* The console asked for a restart (a new build was uploaded). */
int Debug_RestartRequested(void);
/* A finished scripted walk wants the game closed (PORT_PAD_PLAY_QUIT). */
int Debug_PlayQuitDue(void);

/* Relaunches the app through Rosalina's hb:ldr (the new 3dsx), or exits. */
void Debug_RelaunchApp(void);

/* "slider N" (debug_remote.c): N the 3D slider's value 0-1000 for the
 * port's stereo strength, or -1 the real slider again. PERFORMANCE.MD's
 * P0, so stereo runs on an emulator without a slider. */
void Debug_SliderOverride(int value);
/* gxrec N: record the geometry engine's input for N frames (gxrec.bin). */
void Debug_GxRecordStart(long frames);
/* The input recording written as it is so far (input.bin): from the game's
 * thread, which grows it (main_3ds.c, every 30 seconds), so a crash or a
 * power-off keeps the session. */
void Debug_SaveRecording(void);
/* The 2D state and both screens' pictures as they are now (snapshot.bin,
 * which port/tools/render2d_replay draws again): L+R with
 * PORT_GX3D_RECORD=LR (main_3ds.c), for a scene too short to fetch it
 * over the network. */
void Debug_SnapshotNow(void);

#else

static inline void Debug_Init(void) {}
static inline void Debug_Shutdown(void) {}
static inline void Debug_EnvLoad(void) {}
static inline void Debug_OnFrame(u16 held, int touchDown, u16 tx, u16 ty)
{
    (void)held; (void)touchDown; (void)tx; (void)ty;
}
static inline void Debug_OverrideInput(u16 *held, int *touchDown, u16 *tx, u16 *ty)
{
    (void)held; (void)touchDown; (void)tx; (void)ty;
}
static inline int Debug_GameFrameInput(u16 *held, int *touchDown, u16 *tx, u16 *ty)
{
    (void)held; (void)touchDown; (void)tx; (void)ty;
    return 0;
}
static inline int Debug_GameFrameInputOwned(void)
{
    return 0;
}
static inline void Debug_FrameFb(const void *fbTop, const void *fbBottom, const void *fbTopRight)
{
    (void)fbTop; (void)fbBottom; (void)fbTopRight;
}
static inline int Debug_RestartRequested(void) { return 0; }
static inline int Debug_PlayQuitDue(void) { return 0; }
static inline void Debug_RelaunchApp(void) {}
static inline void Debug_SaveRecording(void) {}
static inline void Debug_SnapshotNow(void) {}

#endif

#endif /* POKEBW2_DEBUG_DEBUG_H */
