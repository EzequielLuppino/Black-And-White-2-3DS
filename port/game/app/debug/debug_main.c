/*
 * The debug harness' start and per-frame work (debug_main.c): reads env.txt,
 * starts the pieces its switches ask for, and runs the frame work (scripts,
 * recording, snapshots, restarts). Only PORT_DEBUG=1 builds have this;
 * docs/3ds-port.md documents the switches.
 *
 * env.txt switches (NAME=VALUE lines, read at launch, default 1):
 *   PORT_NET_SERVER  the HTTP console (debug_net.c)
 *   PORT_NET_PORT    its port (default 8080)
 *   PORT_FRAME_DUMP  the periodic BMP captures (debug_frame.c)
 *   PORT_PAD_RECORD  record the input from launch (written at exit)
 *   PORT_PAD_PLAY    play input-play.bin from launch, looping
 *   PORT_GPU         0 keeps the CPU rasterizer (main_3ds.c; default 1)
 *   PORT_GPU_AB      1 compares each 8th GPU scene with the CPU rasterizer
 *                    (main_3ds.c: [ab] lines, ab-*-top.bmp)
 *   PORT_GPU_FREEZE  1 freezes the first scene with 2150-2250 triangles
 *                    (the title), redrawn for the A/B harness
 *   PORT_GPU_BATCHLOG 1 logs every batch ([pbat] lines), or a hex texture
 *                    param for one texture's batches, each new scene once
 *   PORT_GPU_SKIPTEX hex texture param: that texture's batches are left
 *                    out of the GPU's draw (what's left without them)
 *   PORT_FBTEST_BARS 1-4 framebuffer test patterns instead of the game's
 *                    picture (main_3ds.c)
 *
 * Not read here but by debug_remote.c on its first poll:
 *   PORT_POLL_EVERY N how many frames between checks for cmd.txt (default
 *                    240); a sweep script wants a few.
 */
#include <3ds.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

#include "../debug_debug.h"
#include "debug_internal.h"

static int sNetPort = 8080;
static int sNetServer = 1;

int Debug_EnvInt(const char *name, int fallback)
{
    const char *value = getenv(name);

    if (value == NULL || *value == '\0') {
        return fallback;
    }
    return atoi(value);
}

static void load_env(void)
{
    FILE *file = fopen(DEBUG_ENV_PATH, "r");
    char line[128];

    if (file == NULL) {
        return;
    }
    while (fgets(line, sizeof(line), file) != NULL) {
        char *name = line;
        char *value;
        char *end = strchr(line, '\n');

        if (end != NULL) {
            *end = '\0';
        }
        while (*name == ' ' || *name == '\t') {
            name++;
        }
        value = strchr(name, '=');
        if (value == NULL) {
            continue;
        }
        *value++ = '\0';
        setenv(name, value, 1);
        NitroPort_Log("[env] %s=%s", name, value);
    }
    fclose(file);
}

/* env.txt's switches into the process environment: called by Debug_Init,
 * and again by main_3ds.c first thing, so the parts of the port that read
 * their switches at start-up (PORT_GPU, PORT_GPU_AB) see them too. */
void Debug_EnvLoad(void)
{
    load_env();
}

void Debug_Init(void)
{
    load_env();
    sNetServer = Debug_EnvInt("PORT_NET_SERVER", 1);
    sNetPort = Debug_EnvInt("PORT_NET_PORT", 8080);
    Frame_SetDump(Debug_EnvInt("PORT_FRAME_DUMP", 1));
    if (Debug_EnvInt("PORT_PAD_RECORD", 0)) {
        Pad_Record();
    }
    if (Debug_EnvInt("PORT_PAD_PLAY", 0)) {
        Pad_Play(INPUT_PLAY_PATH);
    }
    /* (a recording made, or a game-frame one played, from launch: the same
     * random seeds and time of day each run; PORT_DETERMINISTIC=0/1 says
     * otherwise) */
    Pad_SetDeterministic(Debug_EnvInt("PORT_DETERMINISTIC", Debug_EnvInt("PORT_PAD_RECORD", 0) || Pad_PlayingGameFrames()));
    if (Debug_EnvInt("PORT_GX_TRACE", 0) != 0) {
        NitroPort_Gx3dTrace((unsigned)Debug_EnvInt("PORT_GX_TRACE", 200));
    }
    if (sNetServer) {
        Net_Start(sNetPort);
    }
    NitroPort_Log("[debug] net server %d port %d, frame dump %d, pad record %d play %d", sNetServer, sNetPort,
                  Debug_EnvInt("PORT_FRAME_DUMP", 1), Debug_EnvInt("PORT_PAD_RECORD", 0),
                  Debug_EnvInt("PORT_PAD_PLAY", 0));
}

void Debug_SnapshotNow(void)
{
    if (Snap_Write(SNAPSHOT_PATH)) {
        NitroPort_Log("[debug] snapshot written (frame %lu)", Debug_Frame());
    }
}

void Debug_SaveRecording(void)
{
    if (Pad_Recording()) {
        Pad_WriteRecord(INPUT_REC_PATH);
    }
}

void Debug_Shutdown(void)
{
    /* The recording is written here, not when it stops: the console is
     * fetched over the network while the game runs. */
    if (Pad_Recording()) {
        Pad_WriteRecord(INPUT_REC_PATH);
    }
    Net_Shutdown();
}

void Debug_OnFrame(u16 held, int touchDown, u16 tx, u16 ty)
{
    Pad_OnFrame(held, touchDown, tx, ty);
    Remote_Poll();
    /* (a restart is the main thread's: main_3ds.c's loop, then its safe
     * exit) */
    Frame_OnFrame();
}

int Debug_GameFrameInput(u16 *held, int *touchDown, u16 *tx, u16 *ty)
{
    return Pad_GameFrame(held, touchDown, tx, ty);
}

int Debug_GameFrameInputOwned(void)
{
    return Pad_PlayingGameFrames();
}

/* The game's random seeds (src/gfl/gf_standard.c's buildSeed: at boot and
 * for each battle), fixed in turn while deterministic */
void NitroPort_ReplaySeed(u64 *seed)
{
    if (Pad_Deterministic()) {
        *seed = Pad_NextSeed();
    }
}

/* The clock chip while deterministic: 2026-12-03 12:00:00, then a second a
 * 60 of the game's frames (a winter noon: the season and time of day the
 * recordings were made in) */
int NitroPort_ReplayClock(long long *seconds)
{
    static long long base = -1;

    if (!Pad_Deterministic()) {
        return 0;
    }
    if (base < 0) {
        struct tm start;

        memset(&start, 0, sizeof(start));
        start.tm_year = 2026 - 1900;
        start.tm_mon = 11;
        start.tm_mday = 3;
        start.tm_hour = 12;
        start.tm_isdst = -1;
        base = (long long)mktime(&start);
    }
    *seconds = base + (long long)(Pad_GameFrames() / 60u);
    return 1;
}

void Debug_OverrideInput(u16 *held, int *touchDown, u16 *tx, u16 *ty)
{
    Pad_Input(held, touchDown, tx, ty);
    Remote_Input(held, touchDown, tx, ty);
}

/* (PORT_PAD_PLAY_QUIT=1, once a PORT_PAD_PLAY_ONCE playback is done: the
 * game closed as by START+SELECT, so PORT_QUIT_LAUNCH's ftpd follows; with
 * the network console, once the PC has fetched the log after the end, or
 * after 60 s of no requests -- an upload and a restart for the next run
 * keep it -- and at once without it) */
int Debug_PlayQuitDue(void)
{
    static int on = -1;
    static u64 done;
    const u64 sec = SYSCLOCK_ARM11;
    u64 now;

    if (on < 0) {
        on = Debug_EnvInt("PORT_PAD_PLAY_QUIT", 0) != 0;
    }
    if (!on || !Pad_PlayDone()) {
        return 0;
    }
    now = svcGetSystemTick();
    if (done == 0) {
        done = now;
    }
    if (!Net_On()) {
        return 1;
    }
    if (Net_LogFetchTick() > done) {
        return 1;
    }
    {
        u64 last = Net_LastRequestTick() > done ? Net_LastRequestTick() : done;

        return now - last > 60 * sec;
    }
}

int Debug_RestartRequested(void)
{
    return Net_RestartRequested();
}
