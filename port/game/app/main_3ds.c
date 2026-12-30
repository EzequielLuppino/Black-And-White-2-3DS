/*
 * The 3DS program: Pokémon Black 2 / White 2's own code, run on the 3DS.
 *
 * Needs the player's data pack on the SD card (see docs/3ds-port.md):
 *   sdmc:/3ds/Black-And-White-2-3DS/black2-nitrofs-1.pak
 *   sdmc:/3ds/Black-And-White-2-3DS/manifest.json
 * keeps the game's save in sdmc:/3ds/Black-And-White-2-3DS/black2.sav (a raw 512 KB save,
 * as emulators keep them: one can be copied in or out), and writes what the
 * port logs to sdmc:/3ds/Black-And-White-2-3DS/log.txt.
 *
 * Screens: the DS's two screens, drawn by the port's 2D renderer
 * (port/nitro/src/port_render2d.c) in two layers, and its 3D between them
 * by the compositor (port_compose.c). Each DS picture is drawn 1.25 times
 * its size, so the lower screen's 256x192 fills its 320x240 and the upper
 * screen's fills 320x240 in the middle of its 400x240.
 *
 * The game runs on a thread of its own, the way it did on the DS: the
 * SDK's idle thread calls OS_Halt once a frame, and NitroPort_OnFrame (at
 * the bottom of this file) draws that frame and reads the buttons. The
 * main thread watches for the HOME menu and for a game that stops making
 * frames.
 */
#include <signal.h>
#include <3ds.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bw2.h"
#include "debug_debug.h"
#include "nitro_port_gx3d.h"
#include "nitro_port_gx3d_texture.h"
#include "nitro_port_wide.h"
#include <nitro_port_sound_chip.h>
#include "port_compose.h"
#include "port_sound_dsp.h"
#include "port_pica.h"
#include "port_osd.h"
#include "port_lowermenu.h"
#include "port_rompick.h"
#include <nitro_port_options.h>

#define DATA_DIR "sdmc:/3ds/Black-And-White-2-3DS"
#define PAK_PATH DATA_DIR "/black2-nitrofs-1.pak"
#define MANIFEST_PATH DATA_DIR "/manifest.json"
#define SAVE_PATH DATA_DIR "/black2.sav"
#define LOG_PATH DATA_DIR "/log.txt"

#define SCREEN_W 256
#define SCREEN_H 192

/* The game's side of the port (start.c), and the parts of it main_3ds.c
 * uses that its own plain-C headers don't carry. */
void NitroPort_CardFlush(void);
void NitroPort_SetButtons(uint16_t held, int lidClosed);
void NitroPort_SetTouch(int down, uint16_t x, uint16_t y);
void NitroPort_NoteAdoptedStack(uintptr_t top, uintptr_t bottom);
/* The sound driver (port_snd.c): mixed by the audio thread, its alarm
 * replies delivered by the frame hook. */
void NitroPort_SoundRender(int16_t *stereo, size_t frames);
void NitroPort_SoundPumpReplies(void);
/* The stall detector's tell-alls (port_snd.c, port_timer.c). */
void NitroPort_SoundRingDump(void);
void NitroPort_VCountReadDump(void);
void NitroPort_SpinCountFrame(void);
void NitroPort_SpinDump(void);
void NitroPort_SoundAlarmDump(void);
void NitroPort_ThreadDump(void);
void NitroPort_NoteFrame(void);

static FILE *sLog;
static LightLock sLogLock, sLogFlushLock;
/* (PORT_LOG_SYNC: the stall watcher's lines when another thread holds the
 * log's lock, in log-stall.txt, opened with the log: a thread stopped while it
 * held the lock silenced the watcher, whose report of a crashed random
 * matchup ended after its first line, 2026-12-06. The line the holder was
 * writing is said there too) */
static FILE *sLogStall;
static const char *volatile sLogHolder;
static Thread sStallWatch;
/* (the [present] line: upper screens composed by the GPU and by the CPU) */
static uint32_t sGpuComposedFrames, sCpuComposedFrames;
/* (why a frame wasn't: off, capture plan, screens not the GPU's, engine A
 * below, no 3D layer, line scroll, 3D tint, capture armed, no textures,
 * outlined image; and the GPU thread's presents: their time and wakes) */
static uint32_t sComposeWhy[10];
static u64 sPresentTicks;
extern u64 NitroPort_PresentParts[5];
extern u64 NitroPort_PresentOps[4], NitroPort_PresentOpsMax[4];
extern u32 NitroPort_PresentOpsN[4];
extern u64 NitroPort_SceneBeginTicks, NitroPort_SceneBeginMax;
extern u32 NitroPort_SceneBegins;
extern u32 NitroPort_PicaPieces[2], NitroPort_PicaHelpWaits, NitroPort_PicaHereTris, NitroPort_PicaPiecesTaken;
extern u64 NitroPort_PicaHelpWaitTicks, NitroPort_PicaHereTicks;
static uint32_t sGpuWakes;
static u64 sGpuIdleTicks;   /* (the GPU thread waiting to be woken: the [mid] line) */
/* (the 3D's drawing thread's time awake so far, for the [slow] lines: on an
 * Old 3DS it's above the game's thread on core 0, so its work lands inside
 * whatever the game's frame was doing; sGpuBusyStart is its wake's tick
 * while it's awake, 0 while it waits to be woken. Its waits for the GPU
 * and for a framebuffer count as awake: small, the [gputhread] lines) */
static volatile u64 sGpuBusyAcc, sGpuBusyStart;
/* (new 3D pictures by the V-blanks since the one before: 0-4, 5 or more) */
static volatile unsigned sCadence[6] __attribute__((unused));
/* (the same by V-blanks 0-11, 12 or more, and the game's frames by their
 * time in 4 ms steps, 0-4 .. 96-100, 100 or more: the [frametime] line,
 * for the stutters a frame rate averages away) */
static volatile unsigned sCadenceFine[13] __attribute__((unused));
static unsigned sGameFrameHist[26] __attribute__((unused));
/* (GpuBusyNow at the frame hook's start, for the [slow] lines) */
static u64 sGpuBusyAtHook __attribute__((unused));

static __attribute__((unused)) u64 GpuBusyNow(void)
{
    u64 acc, start, again;

    do {
        acc = __atomic_load_n(&sGpuBusyAcc, __ATOMIC_ACQUIRE);
        start = __atomic_load_n(&sGpuBusyStart, __ATOMIC_ACQUIRE);
        again = __atomic_load_n(&sGpuBusyAcc, __ATOMIC_ACQUIRE);
    } while (acc != again);
    return start != 0 ? acc + (svcGetSystemTick() - start) : acc;
}
/* (the read-ahead's reads so far, for the [pak] line) */
static volatile uint32_t sPrefetchDone;
/* (the game's waits for the pack's lock, and the resident set's fill
 * backing off for the game: the [pak] line) */
static volatile u64 sPakGameWaitTicks, sPakGameWaitMax, sPakGameWanted;
static volatile uint32_t sPakBackoffs;
void NitroPort_FsReadStats(uint32_t *reads, uint64_t *bytes, uint64_t *micros);
extern uint32_t NitroPort_PakKeepHits;
extern uint64_t NitroPort_SpendVBlankTicks;
extern uint32_t NitroPort_SpendVBlanks;
void NitroPort_ThreadTurnMax(uint64_t *ticks, uint32_t *id, uint32_t *prio, uintptr_t *entry);
extern uint64_t NitroPort_SoundPumpLockWaitMax, NitroPort_SoundPumpReplyMax, NitroPort_SoundHoldMax;
/* (port_snd.c: the sound's output rate, before it starts) */
void NitroPort_SetSoundRate(uint32_t rate);
static char sLogBuf[2][128 * 1024];   /* (NitroPort_Log's lines, LogFlush's to write) */
static u32 sLogDropped;   /* (lines that didn't fit, since the last flush) */
static size_t sLogUsed;
static int sLogCur;
static u32 sPresentsQueued, sPresentsDone, sPresentsDropped;   /* (the GPU present: [present] line) */
static int sPresentSkip = 1;               /* (PresentRun: screens left out when unchanged) */
static u32 sPresentScreensSkipped[2];      /* (the upper, the lower) */
static u32 sPresentReused[6];
static u32 sPresentTagged;   /* (upper pictures tagged by their CPU compose, sPixTagKind: the [present] line) */
static u32 sMidFramesShown;               /* (frames composed from an in-between scene) */              /* (PresentQueue's pictures already in their slot, by TAG_) */
/* (the [audio] line) Times the DSP had played every buffer queued: it ran
 * dry and the sound broke up. */
static volatile unsigned sAudioUnderruns, sAudioBuffers;

/* ------------------------------------------------------ the wider screen
 * The upper screen's 400 pixels filled by the 3D (the geometry engine's
 * wider view, 320 DS pixels: NitroPort_Gx3dRequestWideView) while the GPU
 * composes the DS's picture from the 3D's own texture, the screen's sides
 * drawn from it (port_gx3d_pica.c wide_sides). Asked for after
 * WIDE_SETTLE frames of that in a row, given up at the first frame that
 * isn't (the CPU's paths compose the DS's 256 columns). PORT_WIDE=0 or
 * "wide 0": off. */
#define WIDE_SETTLE 10
static volatile int sWideOn = 1;
static int sWideGood;
static unsigned long sWideFrames, sWideOffFrames;
/* (src/ov036/field_transition.c) A building's entrance as a cut to black and
 * a fade back in, not the game's zoom into a captured still (the DS's 256
 * pixels on the wider screen, and slower). PORT_DOOR_EFFECT=1: the game's. */
int NitroPort_PlainBuildingEntrance(void)
{
    static int plain = -1;

    if (plain < 0) {
        plain = !(getenv("PORT_DOOR_EFFECT") != NULL && atoi(getenv("PORT_DOOR_EFFECT")) != 0);
    }
    return plain;
}
/* (src/system/zone_weather.c) A weather for every zone outdoors, to test
 * the field's speed with one: PORT_WEATHER=<its number> (1 snow, 2 rain,
 * 4 a blizzard: include/system/zone_weather.h); -1, none: the zone's own. */
int NitroPort_ForcedWeather(void)
{
    static int weather = -2;

    if (weather == -2) {
        const char *v = getenv("PORT_WEATHER");

        weather = v != NULL && v[0] >= '0' && v[0] <= '9' ? atoi(v) : -1;
        if (weather >= 0) {
            extern void NitroPort_Log(const char *fmt, ...);

            NitroPort_Log("[weather] weather %d in every zone outdoors (PORT_WEATHER)", weather);
        }
    }
    return weather;
}
void NitroPort_SetWide(int on)
{
    sWideOn = on != 0;
}
void NitroPort_Log(const char *fmt, ...);
static int sCaptureStretchFrame;   /* (this frame a capture of the wider view: shown stretched) */
static void WideDecide(int ok)
{
    static int armedBefore, captureWide, effectBefore;
    int armed = NitroPort_CaptureArmed(), effect = NitroPort_FieldEffect();

    /* (a display capture's first frame: whether what it takes is the wider
     * view, for an encounter effect drawn from it, NitroPort_SetCaptureWide) */
    if (armed && !armedBefore) {
        captureWide = sWideGood >= WIDE_SETTLE;
        NitroPort_SetCaptureWide(captureWide);
        if (captureWide) {
            NitroPort_PicaCaptureSnap();   /* (the capture drawn from the screen as shown) */
        }
    }
    armedBefore = armed;
    /* (the capture's frames, composed by the CPU from the wider view's image
     * (its 336 DS pixels in the DS's 256 columns): shown stretched, and the
     * wider view kept, so the capture is of it) */
    sCaptureStretchFrame = armed && captureWide && !effect;
    if (sCaptureStretchFrame) {
        ok = 1;
    }
    /* (an encounter effect drawing its capture: the 3D's view the DS's, the
     * picture stretched, NitroPort_FieldEffectStretched) */
    if (effect) {
        ok = 0;
    }
    if (effect != effectBefore) {
        NitroPort_Log("[wide] an encounter effect %s%s", effect ? "on" : "off",
                      effect && NitroPort_FieldEffectStretched() ? ", stretched" : "");
        /* (the effect over: the wider view back at once, not after
         * WIDE_SETTLE frames of the DS's narrower picture as the battle
         * starts) */
        if (effectBefore && !effect) {
            sWideGood = WIDE_SETTLE;
            ok = 1;
        }
        effectBefore = effect;
    }
    if (sWideOn && ok) {
        if (sWideGood < WIDE_SETTLE) {
            sWideGood++;
        }
    } else {
        sWideGood = 0;
    }
    /* (336: the screen's 320 and 8 more each side, past its edges, where the
     * eyes' shifts with the slider up would leave a strip undrawn) */
    /* (the effect read again: it may have just turned on, asking for the
     * DS's view itself, NitroPort_SetFieldEffect) */
    NitroPort_Gx3dRequestWideView(sWideGood >= WIDE_SETTLE && !NitroPort_FieldEffect() ? 336 : 256);
    if (sWideGood >= WIDE_SETTLE) {
        sWideFrames++;
    } else {
        sWideOffFrames++;
    }
}

/* ---------------------------------------------------------------- logging */

/* port_log.c's is weak: this one writes the file. Buffered: on the console
 * each write to the SD card takes milliseconds, and flushing every line let
 * the music stream's per-read lines (prio 4, the game's highest) take all
 * the game's time at the title's Kyurem, so it made no more frames. The
 * main thread flushes once a second (LogFlush), and before a freeze's report
 * and on closing, so a crash loses at most the last second. */
void NitroPort_Log(const char *fmt, ...)
{
    va_list args;

    /* (the music stream's line for each 512 bytes it reads: thousands a
     * minute, its formatting on the stream's thread, the game's highest) */
    if (strncmp(fmt, "[snd] stream read", 17) == 0) {
        return;
    }
    /* (a player's build: a small log. The once-a-second statistics and the
     * per-file, per-scene lines are left out, and the file stops at 1 MB.
     * PORT_LOG_PLAYER=1, debug builds: the same, a bisection of the debug
     * build's process staying behind after closing, 2026-12-28) */
#if PORT_DEBUG
    static int sLogPlayer;

    if (!sLogPlayer) {
        sLogPlayer = getenv("PORT_LOG_PLAYER") != NULL && atoi(getenv("PORT_LOG_PLAYER")) != 0;
    }
    if (sLogPlayer)
#endif
    {
        static const char *const kNoisy[] = {
            "[present]", "[probe]", "[pak]", "[pica]", "[audio]", "[perf]", "[mid]", "[gx3dwait]",
            "[gpuflow]", "[2dfx]", "[gx3d]", "[flight]", "[swimg]", "[2d]", "[pprep", "[batches]",
            "[arc]", "[gxlite]", "[gputime]", "[gputhread]", "[gpuprep]", "[gpueye]", "[slow]",
            "[cmdwords]", "[title]", "[msg]",
        };
        static size_t sLogTotal;
        size_t k;

        for (k = 0; k < sizeof(kNoisy) / sizeof(kNoisy[0]); k++) {
            if (strncmp(fmt, kNoisy[k], strlen(kNoisy[k])) == 0) {
                return;
            }
        }
        /* (the memory lines kept past the cap: the closing one says what
         * the next launch will find) */
        if (sLogTotal > (1u << 20) && strncmp(fmt, "[memory]", 8) != 0) {
            return;
        }
        sLogTotal += strlen(fmt) + 16;
    }
    {
        /* (PORT_LOG_SYNC=1 in env.txt: each line on the SD card at once, the
         * statistics left out, for a crash that takes the whole console) */
        static int sSync;

        if (!sSync) {
            /* (asked again until env.txt is read: the first lines come before it) */
            sSync = getenv("PORT_LOG_SYNC") != NULL && atoi(getenv("PORT_LOG_SYNC")) != 0;
        }
        if (sSync) {
            static const char *const kStats[] = {
                "[present]", "[probe]", "[pak]", "[audio]", "[perf]", "[mid]", "[gx3dwait]", "[gpuflow]",
                "[2dfx]", "[gx3d]", "[flight]", "[swimg]", "[2dregs]", "[2dstage]", "[batches]", "[arc]",
                "[gputime]", "[gputhread]", "[slow]", "[gf]", "[gfgap]", "[wide]", "[order]", "[gxshade]", "[pprep", "[pica] drawn", "[pica] scene", "[pica] vramcnt",
                "[gxlite]",
            };
            size_t k;

            for (k = 0; k < sizeof(kStats) / sizeof(kStats[0]); k++) {
                if (strncmp(fmt, kStats[k], strlen(kStats[k])) == 0) {
                    return;
                }
            }
            if (sLogStall != NULL && sStallWatch != NULL && threadGetCurrent() == sStallWatch &&
                LightLock_TryLock(&sLogLock) != 0) {
                static const char *toldHolder;
                const char *holder = sLogHolder;

                if (holder != toldHolder) {
                    toldHolder = holder;
                    fprintf(sLogStall, "[stall] the log's lock held, writing \"%.60s\"\n",
                            holder != NULL ? holder : "?");
                }
                va_start(args, fmt);
                vfprintf(sLogStall, fmt, args);
                va_end(args);
                fputc('\n', sLogStall);
                fflush(sLogStall);
                fsync(fileno(sLogStall));
                return;
            }
            if (sStallWatch == NULL || threadGetCurrent() != sStallWatch || sLogStall == NULL) {
                LightLock_Lock(&sLogLock);
            }
            sLogHolder = fmt;
            va_start(args, fmt);
            if (sLog != NULL) {
                vfprintf(sLog, fmt, args);
                fputc('\n', sLog);
                fflush(sLog);
                fsync(fileno(sLog));
            }
            va_end(args);
            sLogHolder = NULL;
            LightLock_Unlock(&sLogLock);
            return;
        }
    }
    LightLock_Lock(&sLogLock);
    va_start(args, fmt);
    if (sLog != NULL) {
        /* Into memory: the SD card is written by LogFlush, outside the
         * lock (a line logged while it wrote waited for the card, and the
         * display thread's once a second made a late frame each second). */
        size_t space = sizeof(sLogBuf[0]) - sLogUsed;
        int n = vsnprintf(sLogBuf[sLogCur] + sLogUsed, space, fmt, args);

        if (n >= 0 && (size_t)n + 1 < space) {
            sLogUsed += (size_t)n;
            sLogBuf[sLogCur][sLogUsed++] = '\n';
        } else {
            /* (a burst the buffer can't hold: the line dropped, counted. It
             * was written to the SD card here, under the lock, by the thread
             * logging: a write the card took most of a second over held the
             * display thread (its [slow] lines) and everything else logging,
             * the 0.9 s freezes of the replays, 2026-12-03) */
            sLogBuf[sLogCur][sLogUsed] = '\0';
            sLogDropped++;
        }
    }
    va_end(args);
    LightLock_Unlock(&sLogLock);
}

static void LogFlush(void)
{
    const char *full;
    size_t used;
    u32 dropped;

    /* (one flush at a time, sLogFlushLock: a buffer being written isn't
     * filled again until the flush after it swaps back) */
    LightLock_Lock(&sLogFlushLock);
    LightLock_Lock(&sLogLock);
    full = sLogBuf[sLogCur];
    used = sLogUsed;
    dropped = sLogDropped;
    sLogCur ^= 1;
    sLogUsed = 0;
    sLogDropped = 0;
    LightLock_Unlock(&sLogLock);
    if (sLog != NULL && used != 0) {
        fwrite(full, 1, used, sLog);
    }
    if (sLog != NULL && dropped != 0) {
        fprintf(sLog, "[log] %lu lines dropped: the log's buffer was full\n", (unsigned long)dropped);
    }
    if (sLog != NULL && (used != 0 || dropped != 0)) {
        fflush(sLog);
    }
    LightLock_Unlock(&sLogFlushLock);
}

static void OnAbort(int sig)
{
    (void)sig;
    NitroPort_Log("[pokebw2] abort(): the program stops");
    LogFlush();
}

/* (each of the port's threads and the game's) A CPU exception's place and
 * registers to crash.txt, with the log's last lines still in memory (a
 * crash loses the second since the last flush), then the system's own
 * report. A replay that went back to the Homebrew Launcher at second 22
 * left neither, 2026-12-03. Only where the kernel hands exceptions to the
 * program (Luma's, mostly). */
static volatile unsigned long sFrame;   /* (defined below; for the report) */
static u8 sCrashStack[16 * 1024] __attribute__((aligned(8)));
static volatile int sCrashing;

static void OnCrash(ERRF_ExceptionInfo *ex, CpuRegisters *r)
{
    if (!__atomic_exchange_n(&sCrashing, 1, __ATOMIC_ACQ_REL)) {
        FILE *f = fopen("sdmc:/3ds/Black-And-White-2-3DS/crash.txt", "w");

        if (f != NULL) {
            int i;

            fprintf(f, "exception %d (0 prefetch, 1 data, 2 undefined, 3 VFP): fsr %08lx far %08lx\n", (int)ex->type,
                    (unsigned long)ex->fsr, (unsigned long)ex->far);
            fprintf(f, "pc %08lx lr %08lx sp %08lx cpsr %08lx frame %lu\n", (unsigned long)r->pc,
                    (unsigned long)r->lr, (unsigned long)r->sp, (unsigned long)r->cpsr, (unsigned long)sFrame);
            for (i = 0; i < 13; i++) {
                fprintf(f, "r%d %08lx\n", i, (unsigned long)r->r[i]);
            }
            for (i = 0; i < 8; i++) {
                if (NitroPort_Where[i] != NULL) {
                    fprintf(f, "where %d: %s\n", i, NitroPort_Where[i]);
                }
            }
            /* (the stack's words, for the calls above: addr2line) */
            if (r->sp >= 0x08000000u && r->sp < 0x10000000u) {
                const u32 *sp = (const u32 *)r->sp;

                for (i = 0; i < 64; i++) {
                    fprintf(f, "sp+%03x %08lx\n", i * 4, (unsigned long)sp[i]);
                }
            }
            fputs("--- the log's lines not yet written:\n", f);
            fwrite(sLogBuf[sLogCur], 1, sLogUsed < sizeof(sLogBuf[0]) ? sLogUsed : 0, f);
            fclose(f);
        }
    }
    ERRF_ExceptionHandler(ex, r);
}

void NitroPort_CrashHandlerHere(void)
{
    threadOnException(OnCrash, sCrashStack + sizeof(sCrashStack), WRITE_DATA_TO_HANDLER_STACK);
}

/* ------------------------------------------------- the HOME menu and sleep
 * While the system has the game suspended (the HOME menu, sleep), the GPU
 * isn't the game's: a frame drawn or a framebuffer swapped then crashed the
 * console. The GPU's thread and the display's park before their next frame
 * (SuspendGate_Enter) until the game resumes; the hook waits for the frame
 * each is in to end (at most a second). */
enum { GATE_GPU, GATE_DISPLAY, GATES };
static int sSuspended;
/* (fast-forward, ZL: the frames of each four not drawn) */
#define FAST_FORWARD_SKIP 3u
static int sExiting, sGameParked;   /* (closing: the game's thread parks in its frame hook) */
static int sGateBusy[GATES];
static LightEvent sResumed;   /* (sticky: signalled while running) */
static aptHookCookie sAptCookie;

static void SuspendGate_Enter(int who)
{
    for (;;) {
        __atomic_store_n(&sGateBusy[who], 1, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&sSuspended, __ATOMIC_SEQ_CST)) {
            return;
        }
        __atomic_store_n(&sGateBusy[who], 0, __ATOMIC_SEQ_CST);
        LightEvent_Wait(&sResumed);
    }
}

static void SuspendGate_Leave(int who)
{
    __atomic_store_n(&sGateBusy[who], 0, __ATOMIC_SEQ_CST);
}

static void SuspendHook(APT_HookType hook, void *param)
{
    int i, waited;

    (void)param;
    switch (hook) {
    case APTHOOK_ONSUSPEND:
    case APTHOOK_ONSLEEP:
    case APTHOOK_ONEXIT:
        LightEvent_Clear(&sResumed);
        __atomic_store_n(&sSuspended, 1, __ATOMIC_SEQ_CST);
        for (waited = 0; waited < 1000; waited++) {
            int busy = 0;

            for (i = 0; i < GATES; i++) {
                busy |= __atomic_load_n(&sGateBusy[i], __ATOMIC_SEQ_CST);
            }
            if (!busy) {
                break;
            }
            svcSleepThread(1000000LL);
        }
        NitroPort_Log("[apt] suspended (%d): the GPU's and the display's threads parked after %d ms", (int)hook, waited);
        break;
    case APTHOOK_ONRESTORE:
    case APTHOOK_ONWAKEUP:
        __atomic_store_n(&sSuspended, 0, __ATOMIC_SEQ_CST);
        LightEvent_Signal(&sResumed);
        NitroPort_Log("[apt] resumed (%d)", (int)hook);
        break;
    default:
        break;
    }
}

static void SuspendGate_Init(void)
{
    LightEvent_Init(&sResumed, RESET_STICKY);
    LightEvent_Signal(&sResumed);
    /* (after C3D_Init: the newest hook runs first, so the threads are
     * parked before citro3d's own hook waits for the GPU) */
    aptHook(&sAptCookie, SuspendHook, NULL);
}

/* --------------------------------------------------------------- the frame */

static uint16_t sPixels[2][SCREEN_W * SCREEN_H] __attribute__((aligned(8)));
static uint16_t sPixelsRight[2][SCREEN_W * SCREEN_H] __attribute__((aligned(8)));
static uint16_t sUnder[2][SCREEN_W * SCREEN_H] __attribute__((aligned(8)));
static uint16_t sOver[2][SCREEN_W * SCREEN_H];
static uint8_t sOverAlpha[2][SCREEN_W * SCREEN_H];
/* (the wider screen: engine A's 2D on a canvas 320 DS pixels wide, the
 * DS's x 0 at 32 (port_render2d.c's wider canvas: plain edges go on, a BG
 * with nothing at its edge leaves the sides alone); its middle copied into
 * sUnder[0], sOver[0] and sOverAlpha[0] for everything else, its two 32
 * columns' bands made into the present's side texture (PresentSides).
 * "widecanvas 0": the sides without the 2D) */
#define WIDE_CANVAS_W 320
#define WIDE_CANVAS_X 32
static uint16_t sUnderWide[WIDE_CANVAS_W * SCREEN_H] __attribute__((aligned(8)));
static uint16_t sOverWide[WIDE_CANVAS_W * SCREEN_H];
static uint8_t sOverAlphaWide[WIDE_CANVAS_W * SCREEN_H];
static volatile int sWideCanvasOn = 1;
static int sWideCanvasNow;   /* (this frame's engine A drawn on the wider canvas) */
void NitroPort_SetWideCanvas(int on)
{
    sWideCanvasOn = on != 0;
}
static NitroRender2DSplit sSplit[2];
static volatile unsigned long sFrame;
static uint32_t sLastImageCount;
static int sShowMid;
static int sStereo;
static int sGpuOn;
/* (the in-between scenes' option: 0 off; 1 with the slider down; 2 with
 * it up too; 3, the default, with it up while they keep up: InterpAuto) */
static volatile int sInterpOption = 3;

void Display_SetInterpOption(int on)
{
    sInterpOption = on;
}

/* With the slider up the in-between scenes are drawn only while the GPU's
 * thread keeps up with them: when it doesn't, presents are replaced before
 * they're drawn, a scene or an in-between frame at random, and the 3D steps
 * by half a game step, a whole one, half... (2026-11-28: ~6 a second at 54
 * frames a second, which looked like flicker in 3D; none with them off).
 * Over each 2 seconds with them on: more than 3% of the presents replaced,
 * 4 at least, and they're off (over half seconds, a single one put them off
 * at 59.8 presents a second, 2026-11-28), tried again after 10 s, twice as long after each try
 * that doesn't hold (to 5 minutes); one that holds for a minute resets it.
 * The [interp] lines say each change. */
static int sInterpAutoOn = 1;
static u64 sInterpAutoNext, sInterpAutoSince, sInterpAutoWindow;
static u32 sInterpAutoQueued, sInterpAutoDropped;
static u32 sInterpAutoBackoff = 10;
static int InterpAuto(int stereo)
{
    u64 now = svcGetSystemTick();

    if (!stereo) {
        sInterpAutoWindow = 0;
        return 1;
    }
    if (!sInterpAutoOn) {
        if (now < sInterpAutoNext) {
            return 0;
        }
        sInterpAutoOn = 1;
        sInterpAutoSince = now;
        sInterpAutoWindow = 0;
        NitroPort_Log("[interp] in-between scenes with the slider up: tried again");
    }
    if (sInterpAutoWindow == 0) {
        sInterpAutoWindow = now;
        sInterpAutoQueued = sPresentsQueued;
        sInterpAutoDropped = sPresentsDropped;
    } else if (now - sInterpAutoWindow >= 2 * SYSCLOCK_ARM11) {
        u32 queued = sPresentsQueued - sInterpAutoQueued, dropped = sPresentsDropped - sInterpAutoDropped;

        sInterpAutoWindow = 0;
        if (queued >= 40 && dropped >= 4 && dropped * 100u > queued * 3u) {
            sInterpAutoOn = 0;
            sInterpAutoNext = now + (u64)sInterpAutoBackoff * SYSCLOCK_ARM11;
            NitroPort_Log("[interp] in-between scenes with the slider up: off for %lu s (%lu of %lu presents replaced)",
                          (unsigned long)sInterpAutoBackoff, (unsigned long)dropped, (unsigned long)queued);
            sInterpAutoBackoff = sInterpAutoBackoff * 2u > 300u ? 300u : sInterpAutoBackoff * 2u;
            return 0;
        }
        if (now - sInterpAutoSince >= 60ull * SYSCLOCK_ARM11) {
            sInterpAutoBackoff = 10;
        }
    }
    return 1;
}
#if PORT_DEBUG
static int sFbBars;
static int sGpuAb;
/* The 3D slider's value for the stereo strength: -2 unread, -1 the real
 * slider, 0-1000 a fixed one (PORT_SLIDER, or the "slider" debug command:
 * PERFORMANCE.MD's P0). */
static int sSliderOverride = -2;
#endif

/* DS colour (bits 0-4 red, 5-9 green, 10-14 blue) to the 3DS's RGB565. */
static uint16_t sToRgb565[32768];

static void MakeColorTable(void)
{
    int c;

    for (c = 0; c < 32768; c++) {
        int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;

        sToRgb565[c] = (uint16_t)((r << 11) | (((g << 1) | (g >> 4)) << 5) | b);
    }
}

/* A 256x192 picture at 1.25 times its size: the DS's screen's 320x240
 * (the lower one fills it, the upper one sits in the middle of 400x240).
 * The 3DS's framebuffers are stored rotated: each column of the screen,
 * bottom to top, is a run of 240 pixels. centerX: the picture's left
 * screen column ((400-320)/2 = 40 on the upper screen, 0 on the lower). */
static u16 *Blit(gfxScreen_t screen, gfx3dSide_t side, const uint16_t *ds, int centerX)
{
    u16 width, height;
    u16 *fb = (u16 *)gfxGetFramebuffer(screen, side, &width, &height);

    NitroPort_ComposeBlit(fb, width, ds, sToRgb565, centerX, 0, 320, 240);
    return fb;
}

static void ClearScreens(void)
{
    int i;

    for (i = 0; i < 2; i++) {
        u16 width, height;

        memset(gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &width, &height), 0, (size_t)width * height * 2);
        memset(gfxGetFramebuffer(GFX_TOP, GFX_RIGHT, &width, &height), 0, (size_t)width * height * 2);
        memset(gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &width, &height), 0, (size_t)width * height * 2);
        gfxFlushBuffers();
        gfxSwapBuffers();
    }
}

static uint16_t DsButtons(u32 held)
{
    uint16_t ds = 0;

    if (held & KEY_A) ds |= DS_A;
    if (held & KEY_B) ds |= DS_B;
    if (held & KEY_SELECT) ds |= DS_SELECT;
    if (held & KEY_START) ds |= DS_START;
    if (held & KEY_RIGHT) ds |= DS_RIGHT;
    if (held & KEY_LEFT) ds |= DS_LEFT;
    if (held & KEY_UP) ds |= DS_UP;
    if (held & KEY_DOWN) ds |= DS_DOWN;
    if (held & KEY_R) ds |= DS_R;
    if (held & KEY_L) ds |= DS_L;
    if (held & KEY_X) ds |= DS_X;
    if (held & KEY_Y) ds |= DS_Y;
    return ds;
}

/* The port's frame hook, called from the SDK's idle thread at each
 * OS_Halt (the DS's V-blank wait). Reads the input that the next frame
 * uses and draws this one. */

/* (PORT_DBG_HARNESS=0, debug builds: the debug harness left out, its
 * start, its every-frame work and its close: Debug_Init, Debug_OnFrame,
 * Debug_OverrideInput, GxRecordFrame, Debug_Shutdown. A bisection: the
 * debug build's process stayed behind after closing, the release's didn't,
 * 2026-12-28) */
/* PORT_LEAN=1 (debug builds): as near a player's build as a debug build
 * gets, for measuring one: the per-frame diagnostics off (the debug
 * harness and its cmd.txt read every 240 frames on the game's thread, the
 * stall watch, the darkness check of the top screen each frame, the [slow]
 * and [gfgap] lines of each long frame, the 2D renderer's step timers),
 * the once-a-second lines kept ([perf], [frametime], [cadence], [groups]).
 * The Old 3DS's numbers all come from debug builds (only they read
 * PORT_O3DS); with those on, the game's thread did work a player's never
 * does (2026-12-29). */
static int Lean(void)
{
    static int on = -1;

    if (on < 0) {
        const char *v = getenv("PORT_LEAN");

        on = v != NULL && atoi(v) != 0;
    }
    return on;
}

static int DbgHarness(void)
{
    static int on = -1;

    if (on < 0) {
        const char *v = getenv("PORT_DBG_HARNESS");

        on = v != NULL ? atoi(v) != 0 : !Lean();
    }
    return on;
}

#if PORT_DEBUG
/* -------------------------------------------------- [perf] (PERFORMANCE.MD P0)
 * One line every 60 frames says where the frame's time goes, so every
 * performance change after this is a measured one: the game's own time
 * between V-blanks, the engine's per-scene swap work, the hook's preamble
 * and phases (the 2D render, the image conversion, the compose, the blit,
 * the swap and V-blank wait), the geometry worker's busy time (idle on
 * this build: the geometry runs on the game thread) and the GPU's
 * per-scene times. The histogram buckets the frame period in ms. */

#define PERF_WINDOW 60

static u64 sPerfPrevStart;      /* the tick the frame before began at */
static u64 sPerfEnd;            /* the tick the frame before ended at */
static u64 sPerfPeriodSum;
static u64 sPerfGameSum, sPerfGameMax;
static u64 sPerf2dSum, sPerf2dMax;
static u64 sPerf2dDrawSum, sPerf2dDrawMax;
static u64 sPerf2dObjSum, sPerf2dObjMax;
/* (each engine's change checks and drawings, for the [2dsplit] line) */
static u64 sPerf2dCheckE[2], sPerf2dDrawE[2];
/* (engine A's shown-VRAM hash by part, summed over the [2dsplit] window:
 * an H-blank effect's whole, the BGs' keys, the OBJs', a bitmap's) */
static u64 sVramPartSum[4];
static u64 sPerfConvSum, sPerfConvMax;
static u64 sPerfComposeTopSum, sPerfComposeTopMax;
static u64 sPerfComposeBotSum, sPerfComposeBotMax;
static u64 sPerfCaptureSum, sPerfCaptureMax;
static u64 sPerfComposeSum, sPerfComposeMax;
static u64 sPerfBlitSum, sPerfBlitMax;
static u64 sPerfWaitSum, sPerfWaitMax;
static u64 sPerfWorkerSum, sPerfWorkerMax;
static u64 sPerfGpuBuildSum, sPerfGpuBuildMax;
static u64 sPerfGpuWaitSum, sPerfGpuWaitMax;
static u64 sPerfGpuPublishSum, sPerfGpuPublishMax;
static double sPerfSceneSum, sPerfSceneMax, sPerfLastScene;
static unsigned sPerfLate;
static unsigned sPerfHist[5];   /* <8, 8-16, 16-24, 24-33, 33+ ms */
static u32 sPerfCount;
static u64 sPerfLastWorker, sPerfLastBuild, sPerfLastWait, sPerfLastPublish;
static u32 sPerfScenesBase, sPerfSkippedBase;
static u64 sPerfVertsBase, sPerfPolysBase, sPerfTexBase;
static int sPerfInit;

/* The hook's preamble before the 2D render, in two spans (single tick
 * pairs, unlike the per-command geometry sum: the emulator's coarse
 * tick only hurts sums of many small intervals). start: the frame's
 * first call. */
static u64 sPerfPreLast, sPerfPreSum[3], sPerfPreMax[3];
static int sPerfPreNext;

/* PORT_GX3D_RECORD=<frame>,<frames> (debug builds): the geometry engine's
 * input (NitroPort_Gx3dSetRecorder: the FIFO words, the direct writes, the
 * resets and result reads) from that frame for that many frames, then
 * written to gxrec.bin for the host replay (port/tools/gx3d_replay.c),
 * which runs the same engine under a profiler. Each record: type, word
 * count, the words; the I/O registers the engine reads (0x320-0x3BF and
 * DISP3DCNT) lead the file, as they were when the recording started. */
#if PORT_DEBUG
static u32 *sGxRec;
static size_t sGxRecUsed, sGxRecCap;
static long sGxRecFrom = -2, sGxRecFrames;
static int sGxRecState;   /* 0 waiting, 1 recording, 2 written */

static void GxRecord(int type, const uint32_t *words, size_t count)
{
    if (sGxRecUsed + 2 + count > sGxRecCap) {
        return;
    }
    sGxRec[sGxRecUsed++] = (u32)type;
    sGxRec[sGxRecUsed++] = (u32)count;
    if (count) {
        memcpy(&sGxRec[sGxRecUsed], words, count * 4);
        sGxRecUsed += count;
    }
}

/* (the buffer: 24 MB, or 8 or 4 when that isn't there: as an Old 3DS the
 * heap had about 19 MB free in the field, and 30 frames of it take ~4) */
static void GxRecAlloc(void)
{
    static const size_t kWords[] = {6u * 1024u * 1024u, 2u * 1024u * 1024u, 1024u * 1024u};
    unsigned i;

    for (i = 0; i < sizeof(kWords) / sizeof(kWords[0]) && sGxRec == NULL; i++) {
        sGxRecCap = kWords[i];
        sGxRec = malloc(sGxRecCap * 4);
    }
    if (sGxRec == NULL) {
        NitroPort_Log("[gxrec] no memory for a recording");
    }
}

static void GxRecordFrame(void)
{
    extern unsigned char NitroPort_IoReg[];

    if (sGxRecFrom == -2) {
        const char *v = getenv("PORT_GX3D_RECORD");

        sGxRecFrom = -1;
        if (v != NULL && (v[0] == 'L' || v[0] == 'l')) {
            /* PORT_GX3D_RECORD=LR: on demand, L and R pressed together
             * (NitroPort_OnFrame) start 30 frames of it */
            NitroPort_Log("[gxrec] L+R records 30 frames of the geometry's input (gxrec.bin)");
        } else if (v != NULL) {
            sGxRecFrom = atol(v);
            sGxRecFrames = strchr(v, ',') != NULL ? atol(strchr(v, ',') + 1) : 60;
            GxRecAlloc();
            if (sGxRec == NULL) {
                sGxRecFrom = -1;
            }
            NitroPort_Log("[gxrec] recording from frame %ld for %ld frames", sGxRecFrom, sGxRecFrames);
        }
    }
    if (sGxRecFrom < 0) {
        return;
    }
    if (sGxRecState == 0 && (long)sFrame >= sGxRecFrom) {
        /* the registers first, then the stream */
        sGxRec[0] = 0x58524758u;   /* "XGRX" */
        memcpy(&sGxRec[1], NitroPort_IoReg + 0x320, 0xA0);
        memcpy(&sGxRec[1 + 0xA0 / 4], NitroPort_IoReg + 0x60, 4);
        sGxRecUsed = 2 + 0xA0 / 4;
        NitroPort_Gx3dSetRecorder(GxRecord);
        sGxRecState = 1;
    } else if (sGxRecState == 1 && (long)sFrame >= sGxRecFrom + sGxRecFrames) {
        FILE *f;

        NitroPort_Gx3dSetRecorder(NULL);
        sGxRecState = 2;
        {
            /* (named by its first frame: each L+R its own file) */
            char path[96];

            snprintf(path, sizeof(path), DATA_DIR "/gxrec-%ld.bin", sGxRecFrom);
            f = fopen(path, "wb");
            if (f != NULL) {
                fwrite(sGxRec, 4, sGxRecUsed, f);
                fclose(f);
            }
            NitroPort_Log("[gxrec] wrote %lu words to %s (%s)", (unsigned long)sGxRecUsed, path,
                          sGxRecUsed + 1024 > sGxRecCap ? "full" : "complete");
        }
        free(sGxRec);
        sGxRec = NULL;
    }
}

void Debug_GxRecordStart(long frames)
{
    if (sGxRecFrom == -2) {
        GxRecordFrame();   /* (reads the switch) */
    }
    if (sGxRec == NULL) {
        GxRecAlloc();
    }
    if (sGxRec == NULL || sGxRecState == 1) {
        return;
    }
    sGxRecFrom = (long)sFrame + 1;
    sGxRecFrames = frames > 0 ? frames : 60;
    sGxRecState = 0;
    NitroPort_Log("[gxrec] recording from frame %ld for %ld frames", sGxRecFrom, sGxRecFrames);
}
#endif

/* Named spans, for finding where a phase's time goes (PORT_DEBUG builds):
 * PROBE_BEGIN(k) ... PROBE_END(k) adds the span to probe k, and each
 * [perf] window logs the means of those used as a [probe] line. */
#define PROBES 20
static unsigned sGpuDraws;
static u64 sProbeSum[PROBES], sProbeStart[PROBES];
static u64 sProbeFrame[PROBES];   /* (this frame's, for the [slow] lines; cleared each frame) */
static const char *sProbeName[PROBES];
#define PROBE_BEGIN(k) (sProbeStart[k] = svcGetSystemTick())
#define PROBE_END(k, name)                                                                              \
    (sProbeFrame[k] += svcGetSystemTick() - sProbeStart[k], sProbeSum[k] += svcGetSystemTick() - sProbeStart[k], \
     sProbeName[k] = (name))

/* PORT_IDLE_METER=1 (debug builds): a spinner at the lowest priority on
 * each core counts what the port's threads leave of it; each [idle] line
 * gives that as ms a frame (the loop's instructions, one a cycle). */
static volatile u32 sIdleCount[4];
static u32 sIdleBase[4];
static u64 sIdleT0;
static int sIdleOn;

static void IdleSpin(void *arg)
{
    volatile u32 *count = &sIdleCount[(uintptr_t)arg];

    for (;;) {
        *count += 1;
    }
}

/* PORT_PROF=1 (a profiling build, make PORT_PROF=1: the game's code with
 * -finstrument-functions): a sampler on core 0, 1000 times a second, notes
 * what core 0 is doing: the geometry thread or the 3D's drawing thread
 * (their NITRO_WHERE), the game's function (the hooks' last: a function
 * entered, or the place returned to), or nothing. Every 10 s the log's
 * [prof] lines: the counts, and the game's 40 likeliest places (addresses,
 * addr2line on the ELF). */
/* (one slot: only the game's code has the hooks, and it runs on the game's
 * thread alone. With the port's code hooked too, each thread's slot in its
 * thread-local storage, the console crashed at start, 2026-12-10) */
static void *volatile sProfSlot;
/* (with port_gx3d.c hooked too, PORT_PROF=1's build: the geometry thread's
 * place in a slot of its own, told apart by its thread-local storage's
 * address (read in place, CP15's c13), sProfGeoTls; any other thread's
 * hooks in port_gx3d.c (the second stage's, on core 1) ignored) */
static void *volatile sProfGeoSlot;
static void *volatile sProfGeoTls, *volatile sProfGameTls;
static inline void *ProfTls(void) __attribute__((always_inline, no_instrument_function));
static inline void *ProfTls(void)
{
    void *t;

    __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(t));
    return t;
}
/* (a spinner at the lowest priority on core 0 counts while nothing else
 * runs there: a sample after it moved is idle, the game waiting for the
 * V-blank among it, which no NITRO_WHERE of the game's thread shows) */
static volatile u32 sProfIdleTick;
void __cyg_profile_func_enter(void *fn, void *site) __attribute__((no_instrument_function));
void __cyg_profile_func_exit(void *fn, void *site) __attribute__((no_instrument_function));
void __cyg_profile_func_enter(void *fn, void *site)
{
    void *t = ProfTls();

    (void)site;
    if (t == sProfGameTls) {
        sProfSlot = fn;
    } else if (t == sProfGeoTls) {
        sProfGeoSlot = fn;
    }
}
void __cyg_profile_func_exit(void *fn, void *site)
{
    void *t = ProfTls();

    (void)fn;
    if (t == sProfGameTls) {
        sProfSlot = site;
    } else if (t == sProfGeoTls) {
        sProfGeoSlot = site;
    }
}

#define PROF_SLOTS 4096
static u32 sProfCat[8];   /* (game, geometry, 3D drawing, other, idle, table full, the frame hook, second stage) */
static int sGpuFirst;   /* (defined below, StartGpuThread: the 3D's drawing thread above the game's) */
static uintptr_t sProfAddr[2][PROF_SLOTS];
static u32 sProfCount[2][PROF_SLOTS];

static void ProfNote(int t, uintptr_t a)
{
    unsigned h = (unsigned)((a >> 2) * 2654435761u) % PROF_SLOTS, k;

    for (k = 0; k < PROF_SLOTS; k++, h = (h + 1) % PROF_SLOTS) {
        if (sProfAddr[t][h] == a || sProfAddr[t][h] == 0) {
            sProfAddr[t][h] = a;
            sProfCount[t][h]++;
            return;
        }
    }
    sProfCat[5]++;
}
static int ProfBusy(const char *w)
{
    return w != NULL && strstr(w, "wait") == NULL && strstr(w, "idle") == NULL && strstr(w, "sleeps") == NULL;
}

static void ProfSpin(void *arg)
{
    (void)arg;
    for (;;) {
        sProfIdleTick++;
    }
}

/* (the hook's places, by its NITRO_WHERE(0) text, for the [prof] lines) */
#define PROF_WHERES 24
static const char *sProfWhere[PROF_WHERES];
static u32 sProfWhereCount[PROF_WHERES];
/* (the geometry thread on core 1, an Old 3DS: not core 0's, StartGeometryThread) */
static int sProfGeoElsewhere;

static void ProfSample(void)
{
    const char *g = NitroPort_Where[0], *geo = NitroPort_Where[1], *gpu = NitroPort_Where[3],
               *stageB = NitroPort_Where[2];
    int gameWaits = g != NULL && strstr(g, "wait") != NULL;
    static u32 lastIdle;
    u32 idle = sProfIdleTick;

    /* Who runs on core 0 now, by core 0's priorities: the 3D's drawing
     * thread above the game's (as an Old 3DS, sGpuFirst), then the
     * game's, then the geometry's second stage below it. The geometry
     * thread only when it's on core 0. (It was the geometry first, then
     * the game, then the 3D's: with the geometry on core 1, each of its
     * busy moments counted as core 0's, and the 3D's drawing never,
     * 2026-12-29) */
    if (idle != lastIdle) {
        lastIdle = idle;
        sProfCat[4]++;
    } else if (sGpuFirst && ProfBusy(gpu)) {
        sProfCat[2]++;
    } else if (!sProfGeoElsewhere && ProfBusy(geo)) {
        sProfCat[1]++;
        ProfNote(1, (uintptr_t)sProfGeoSlot);
    } else if (!gameWaits && g != NULL &&
               (strncmp(g, "game: frame hook", 16) == 0 || strcmp(g, "game: the frame hook") == 0)) {
        /* (the port's frame code: its place) */
        int k;

        sProfCat[6]++;
        for (k = 0; k < PROF_WHERES; k++) {
            if (sProfWhere[k] == g || sProfWhere[k] == NULL) {
                sProfWhere[k] = g;
                sProfWhereCount[k]++;
                break;
            }
        }
    } else if (!gameWaits) {
        sProfCat[0]++;
        ProfNote(0, (uintptr_t)sProfSlot);
    } else if (!sGpuFirst && ProfBusy(gpu)) {
        sProfCat[2]++;
    } else if (ProfBusy(stageB)) {
        sProfCat[7]++;
    } else {
        sProfCat[3]++;
    }
}

static void ProfDump(void)
{
    int n, k, t;

    NitroPort_Log("[prof] samples: game %lu, the frame hook %lu, geometry %lu, 3D drawing %lu, second stage %lu, "
                  "other %lu, idle %lu, lost %lu",
                  (unsigned long)sProfCat[0], (unsigned long)sProfCat[6], (unsigned long)sProfCat[1],
                  (unsigned long)sProfCat[2], (unsigned long)sProfCat[7], (unsigned long)sProfCat[3],
                  (unsigned long)sProfCat[4], (unsigned long)sProfCat[5]);
    for (k = 0; k < PROF_WHERES && sProfWhere[k] != NULL; k++) {
        NitroPort_Log("[prof] hook %lu: %s", (unsigned long)sProfWhereCount[k], sProfWhere[k]);
        sProfWhere[k] = NULL;
        sProfWhereCount[k] = 0;
    }
    for (t = 0; t < 2; t++) {
        for (n = 0; n < 40; n++) {
            int best = -1;

            for (k = 0; k < PROF_SLOTS; k++) {
                if (sProfCount[t][k] != 0 && (best < 0 || sProfCount[t][k] > sProfCount[t][best])) {
                    best = k;
                }
            }
            if (best < 0) {
                break;
            }
            NitroPort_Log("[prof] %s %08lx %lu", t ? "geo" : "game", (unsigned long)sProfAddr[t][best],
                          (unsigned long)sProfCount[t][best]);
            sProfCount[t][best] = 0;
        }
    }
    memset(sProfAddr, 0, sizeof(sProfAddr));
    memset(sProfCount, 0, sizeof(sProfCount));
    memset(sProfCat, 0, sizeof(sProfCat));
}

static void ProfThread(void *arg)
{
    u64 next = svcGetSystemTick() + 10ull * SYSCLOCK_ARM11;

    (void)arg;
    for (;;) {
        svcSleepThread(1000000LL);
        /* (closing: no more samples or log lines, the services going) */
        if (__atomic_load_n(&sExiting, __ATOMIC_SEQ_CST)) {
            for (;;) {
                svcSleepThread(1000000000LL);
            }
        }
        ProfSample();
        if (svcGetSystemTick() >= next) {
            ProfDump();
            next = svcGetSystemTick() + 10ull * SYSCLOCK_ARM11;
        }
    }
}

static void ProfStart(void)
{
    const char *v = getenv("PORT_PROF");

    if (v == NULL || atoi(v) == 0) {
        return;
    }
    if (threadCreate(ProfSpin, NULL, 4 * 1024, 0x3F, 0, true) == NULL) {
        NitroPort_Log("[prof] no idle spinner");
    }
    if (threadCreate(ProfThread, NULL, 16 * 1024, 0x18, 0, true) == NULL) {
        NitroPort_Log("[prof] no sampler thread");
        return;
    }
    NitroPort_Log("[prof] sampling core 0 (PORT_PROF)");
}

static void IdleMeterStart(void)
{
    uintptr_t core;
    const char *value = getenv("PORT_IDLE_METER");

    if (value == NULL || atoi(value) == 0) {
        return;
    }
    for (core = 0; core < 4; core++) {
        /* (none on core 1: it would take the system modules' share there,
         * the GPU's service among them) */
        if (core == 1) {
            continue;
        }
        if (threadCreate(IdleSpin, (void *)core, 4 * 1024, 0x3F, (int)core, true) == NULL) {
            NitroPort_Log("[idle] no spinner on core %u", (unsigned)core);
        }
    }
    sIdleOn = 1;
    sIdleT0 = svcGetSystemTick();
    NitroPort_Log("[idle] spinners on the cores (PORT_IDLE_METER)");
}

static void IdleMeterLog(void)
{
    u64 now = svcGetSystemTick();
    double frames = (double)(now - sIdleT0) * 60.0 / (double)SYSCLOCK_ARM11;
    unsigned long free[4];
    int k;

    if (!sIdleOn || frames <= 0.0) {
        return;
    }
    for (k = 0; k < 4; k++) {
        u32 c = sIdleCount[k];

        /* (IdleSpin's loop: 4 instructions) */
        free[k] = (unsigned long)((double)(c - sIdleBase[k]) * 4.0 * 1000000.0 / (double)SYSCLOCK_ARM11 / frames);
        sIdleBase[k] = c;
    }
    sIdleT0 = now;
    NitroPort_Log("[idle] free us a frame: core0 %lu core2 %lu core3 %lu", free[0], free[2], free[3]);
}

static void Probe_Log(unsigned frames)
{
    char line[512];
    size_t used = 0;
    int k;

    for (k = 0; k < PROBES; k++) {
        if (sProbeName[k] != NULL && used < sizeof(line) - 40) {
            used += (size_t)snprintf(line + used, sizeof(line) - used, " %s %.2f", sProbeName[k],
                                     (double)sProbeSum[k] * 1000.0 / SYSCLOCK_ARM11 / frames);
        }
        sProbeSum[k] = 0;
    }
    if (used) {
        NitroPort_Log("[probe] ms a frame:%s", line);
    }
    {
        unsigned regA, vramA, regB, vramB;

        NitroPort_Render2DChangeStats(0, &regA, &vramA);
        NitroPort_Render2DChangeStats(1, &regB, &vramB);
        extern unsigned NitroPort_Render2DPartial[2];

        {
            extern uint64_t NitroPort_Render2DStage[8];
            static const char *const kStage[8] = {"setup", "sprites", "front of the 3D", "blends", "lines",
                                                  "", "lines' starts", "lines' ends"};
            char st[260];
            size_t at = 0;
            int k;

            for (k = 0; k < 8; k++) {
                if (k == 5) {
                    continue;   /* (the count) */
                }
                at += (size_t)snprintf(st + at, sizeof(st) - at, ", %s %lu", kStage[k],
                                       (unsigned long)(NitroPort_Render2DStage[k] / (SYSCLOCK_ARM11 / 1000000)));
                NitroPort_Render2DStage[k] = 0;
            }
            extern unsigned NitroPort_Render2DEvaFast(void);
            extern unsigned NitroPort_Render2DEvyFast(void);
            extern unsigned NitroPort_Render2DObjLinesA(void);

            extern u32 Pad_GameFrames(void);

            NitroPort_Log("[2dstage] engine A drawn %lu times, %u by its alphas alone, %u by BLDY alone, %u on its "
                          "sprites' lines; us in all%s; game frame %lu",
                          (unsigned long)NitroPort_Render2DStage[5], NitroPort_Render2DEvaFast(),
                          NitroPort_Render2DEvyFast(),
                          NitroPort_Render2DObjLinesA(), st, (unsigned long)Pad_GameFrames());
            NitroPort_Render2DStage[5] = 0;
            {
                extern uint64_t NitroPort_Render2DSetupPart[10];
                const u64 us = SYSCLOCK_ARM11 / 1000000;

                NitroPort_Log("[2dstage] engine A's BGs' decisions, us in all: splits %lu, the pictures' look-up %lu, "
                              "band fills %lu, tall edges %lu, tall windows %lu",
                              (unsigned long)(NitroPort_Render2DSetupPart[5] / us),
                              (unsigned long)(NitroPort_Render2DSetupPart[6] / us),
                              (unsigned long)(NitroPort_Render2DSetupPart[7] / us),
                              (unsigned long)(NitroPort_Render2DSetupPart[8] / us),
                              (unsigned long)(NitroPort_Render2DSetupPart[9] / us));

                NitroPort_Log("[2dstage] engine A's setup, us in all: palettes %lu, the BGs' decisions %lu, "
                              "the sign's and a GPU BG's and the 3D's %lu, the sprites' sort and art %lu, the rest %lu",
                              (unsigned long)(NitroPort_Render2DSetupPart[0] / us),
                              (unsigned long)(NitroPort_Render2DSetupPart[1] / us),
                              (unsigned long)(NitroPort_Render2DSetupPart[2] / us),
                              (unsigned long)(NitroPort_Render2DSetupPart[3] / us),
                              (unsigned long)(NitroPort_Render2DSetupPart[4] / us));
                memset(NitroPort_Render2DSetupPart, 0, sizeof(NitroPort_Render2DSetupPart));
            }
        }
        NitroPort_Log("[probe] 2D drawn in %u frames: A %u for registers, %u for VRAM; B %u, %u (%u in part); 3D drawn %u",
                      frames, regA, vramA, regB, vramB, NitroPort_Render2DPartial[1], sGpuDraws);
        NitroPort_Render2DPartial[1] = 0;
        sGpuDraws = 0;
    }
    {
        extern unsigned NitroPort_Gx3dFlow[8];

        {
            void NitroPort_SoundReplyLag(unsigned *replies, unsigned *late, float *maxMs);
            unsigned replies, late;
            float lagMax;

            NitroPort_SoundReplyLag(&replies, &late, &lagMax);
            {
                extern unsigned char NitroPort_IoReg[];
                const unsigned char *io = NitroPort_IoReg;

                /* (engine A's colour effects, as the 3D layer is blended
                 * with them: BLDCNT, BLDALPHA, BLDY, MASTER_BRIGHT, and
                 * DISPCNT's low half) */
                NitroPort_Log("[2dfx] A: BLDCNT %04x BLDALPHA %04x BLDY %02x MASTER_BRIGHT %04x DISPCNT %04x; "
                              "B: BLDCNT %04x BLDY %02x MASTER_BRIGHT %04x",
                              io[0x50] | (io[0x51] << 8), io[0x52] | (io[0x53] << 8), io[0x54],
                              io[0x6C] | (io[0x6D] << 8), io[0x00] | (io[0x01] << 8),
                              io[0x1050] | (io[0x1051] << 8), io[0x1054], io[0x106C] | (io[0x106D] << 8));
            }
            NitroPort_Log("[audio] %u buffers filled, %u underruns (the DSP ran dry) so far; %u driver replies, "
                          "%u of them 10 ms or more late, the latest %.1f ms",
                          sAudioBuffers, sAudioUnderruns, replies, late, (double)lagMax);
        }
        NitroPort_Log("[gpuflow] published %u, drawn-calls %u, no scene %u, stereo %u, gpu off %u, to the GPU %u, GPU ok %u",
                      NitroPort_Gx3dFlow[0], NitroPort_Gx3dFlow[1], NitroPort_Gx3dFlow[2], NitroPort_Gx3dFlow[3],
                      NitroPort_Gx3dFlow[4], NitroPort_Gx3dFlow[5], NitroPort_Gx3dFlow[6]);
        NitroPort_Log("[present] queued %lu, presented %lu, replaced before presenting %lu; upper screens composed "
                      "by the GPU %lu, by the CPU %lu",
                      (unsigned long)sPresentsQueued, (unsigned long)sPresentsDone, (unsigned long)sPresentsDropped,
                      (unsigned long)sGpuComposedFrames, (unsigned long)sCpuComposedFrames);
        {
            /* (the in-between scenes' work, on the geometry's thread: making them, of it matching the
             * polygons; left out for time) */
            static uint64_t lastMid, lastMatch, lastIdle;
            uint64_t midT, matchT;
            uint32_t leftOut;

            NitroPort_Gx3dMidWork(&midT, &matchT, &leftOut);
            extern u32 NitroPort_PicaEyeMerged(void);

            NitroPort_Log("[mid] in-between scenes' work in these frames: %lu us, matching %lu us; left out %lu in all; "
                          "stereo scenes in one frame %lu; the GPU thread idle %lu ms",
                          (unsigned long)((midT - lastMid) / (SYSCLOCK_ARM11 / 1000000)),
                          (unsigned long)((matchT - lastMatch) / (SYSCLOCK_ARM11 / 1000000)), (unsigned long)leftOut,
                          (unsigned long)NitroPort_PicaEyeMerged(),
                          (unsigned long)((sGpuIdleTicks - lastIdle) / (SYSCLOCK_ARM11 / 1000)));
            lastIdle = sGpuIdleTicks;
            lastMid = midT;
            lastMatch = matchT;
        }
        NitroPort_Log("[present] screens left as they were (unchanged): upper %lu, lower %lu; 3D images outlined "
                      "for the GPU's compose %lu; pictures already in their slot: upper %lu %lu, lower %lu, 3D %lu "
                      "%lu, front %lu; upper pictures tagged by their compose %lu",
                      (unsigned long)sPresentScreensSkipped[0], (unsigned long)sPresentScreensSkipped[1],
                      (unsigned long)NitroPort_Gx3dRawEdgeImages, (unsigned long)sPresentReused[0],
                      (unsigned long)sPresentReused[1], (unsigned long)sPresentReused[2],
                      (unsigned long)sPresentReused[3], (unsigned long)sPresentReused[4],
                      (unsigned long)sPresentReused[5], (unsigned long)sPresentTagged);
        {
            extern u32 NitroPort_PicaComposeUnderSkipped, NitroPort_PicaComposeUnderFolded;

            NitroPort_Log("[present] composes without the 2D behind (an opaque 3D over it all): %lu, its one colour "
                          "folded into the 3D's pass %lu; frames from an in-between scene %lu",
                          (unsigned long)NitroPort_PicaComposeUnderSkipped,
                          (unsigned long)NitroPort_PicaComposeUnderFolded, (unsigned long)sMidFramesShown);
            {
                extern u32 NitroPort_PicaReadBacksSkipped, NitroPort_PicaReadBacksAsked, NitroPort_PicaReadBacksMissed;

                {
                    extern u32 NitroPort_PicaDirectFrames, NitroPort_PicaDirectMaterialized,
                        NitroPort_PicaDirectRecorded;

                    NitroPort_Log("[present] the 3D into the screens: scenes recorded %lu, eyes drawn %lu, "
                                  "textures drawn after all %lu",
                                  (unsigned long)NitroPort_PicaDirectRecorded, (unsigned long)NitroPort_PicaDirectFrames,
                                  (unsigned long)NitroPort_PicaDirectMaterialized);
                }
                NitroPort_Log("[present] 3D read-backs left out (composed from VRAM) %lu; asked for after %lu, "
                              "gone %lu",
                              (unsigned long)NitroPort_PicaReadBacksSkipped, (unsigned long)NitroPort_PicaReadBacksAsked,
                              (unsigned long)NitroPort_PicaReadBacksMissed);
            }
        }
        {
            extern u32 NitroPort_PicaWidePresents, NitroPort_PicaWideCleared;
            extern u32 NitroPort_PicaWideWhy[6], NitroPort_PicaWideHeld;

            NitroPort_Log("[wide] presents not wide: direct %lu, no 2x eye0 %lu, no 2x eye1 %lu, scroll %lu, "
                          "narrow scene %lu; eyes of two widths %lu",
                          (unsigned long)NitroPort_PicaWideWhy[0], (unsigned long)NitroPort_PicaWideWhy[1],
                          (unsigned long)NitroPort_PicaWideWhy[2], (unsigned long)NitroPort_PicaWideWhy[3],
                          (unsigned long)NitroPort_PicaWideWhy[4], (unsigned long)NitroPort_PicaWideWhy[5]);
            {
                extern u32 NitroPort_PicaRingSkipped;
                extern u32 NitroPort_PicaSceneOrder[4];
                extern u32 NitroPort_PicaOpaqueIgnored;
                extern u32 NitroPort_PicaSceneKept[2];

                NitroPort_Log("[order] the scene before shown again instead of an older one %lu; right eyes put "
                              "right %lu",
                              (unsigned long)NitroPort_PicaSceneKept[0], (unsigned long)NitroPort_PicaSceneKept[1]);

                NitroPort_Log("[order] composes with the 2D behind drawn though the DS-size 3D was opaque: %lu",
                              (unsigned long)NitroPort_PicaOpaqueIgnored);

                NitroPort_Log("[order] presents back to an older scene %lu, eyes of two scenes %lu, same scene again "
                              "%lu, stereo presents %lu",
                              (unsigned long)NitroPort_PicaSceneOrder[0], (unsigned long)NitroPort_PicaSceneOrder[1],
                              (unsigned long)NitroPort_PicaSceneOrder[2], (unsigned long)NitroPort_PicaSceneOrder[3]);

                extern u32 NitroPort_PicaRingNewest;

                NitroPort_Log("[wide] presents given the newest scene instead of narrow: %lu; ring slots kept for "
                              "a waiting present %lu; scene's slot drawn over, the newest instead: %lu",
                              (unsigned long)NitroPort_PicaWideHeld, (unsigned long)NitroPort_PicaRingSkipped,
                              (unsigned long)NitroPort_PicaRingNewest);
            }

            NitroPort_Log("[wide] frames asked wide %lu, not %lu; presents with the sides drawn %lu, cleared %lu",
                          sWideFrames, sWideOffFrames, (unsigned long)NitroPort_PicaWidePresents,
                          (unsigned long)NitroPort_PicaWideCleared);
        }
        {
            extern unsigned NitroPort_ComposeKinds[4];

            NitroPort_Log("[present] the CPU's composes: the 2D as it is %u, a whole fade's fill %u, a fade over the 2D "
                          "%u, with the 3D or the front 2D %u",
                          NitroPort_ComposeKinds[0], NitroPort_ComposeKinds[1], NitroPort_ComposeKinds[2],
                          NitroPort_ComposeKinds[3]);
        }
        NitroPort_Log("[present] not composed by the GPU: off %lu, capture plan %lu, screens %lu, A below %lu, "
                      "no 3D layer %lu, line scroll %lu, tint %lu, capture armed %lu, no textures %lu, outlined %lu; "
                      "GPU thread: %lu wakes, presents %lu us in all",
                      (unsigned long)sComposeWhy[0], (unsigned long)sComposeWhy[1], (unsigned long)sComposeWhy[2],
                      (unsigned long)sComposeWhy[3], (unsigned long)sComposeWhy[4], (unsigned long)sComposeWhy[5],
                      (unsigned long)sComposeWhy[6], (unsigned long)sComposeWhy[7], (unsigned long)sComposeWhy[8],
                      (unsigned long)sComposeWhy[9], (unsigned long)sGpuWakes,
                      (unsigned long)(sPresentTicks / (SYSCLOCK_ARM11 / 1000000)));
        NitroPort_Log("[present] parts, us in all: uploads %lu, frame begin %lu, passes %lu, to the screens %lu, "
                      "swaps %lu",
                      (unsigned long)(NitroPort_PresentParts[0] / (SYSCLOCK_ARM11 / 1000000)),
                      (unsigned long)(NitroPort_PresentParts[1] / (SYSCLOCK_ARM11 / 1000000)),
                      (unsigned long)(NitroPort_PresentParts[2] / (SYSCLOCK_ARM11 / 1000000)),
                      (unsigned long)(NitroPort_PresentParts[3] / (SYSCLOCK_ARM11 / 1000000)),
                      (unsigned long)(NitroPort_PresentParts[4] / (SYSCLOCK_ARM11 / 1000000)));
        {
            static const char *const kOp[4] = {"flushes", "uploads", "first to a screen", "other to the screens"};
            int op;

            for (op = 0; op < 4; op++) {
                NitroPort_Log("[present] %s: %lu, %lu us in all, longest %lu us", kOp[op],
                              (unsigned long)NitroPort_PresentOpsN[op],
                              (unsigned long)(NitroPort_PresentOps[op] / (SYSCLOCK_ARM11 / 1000000)),
                              (unsigned long)(NitroPort_PresentOpsMax[op] / (SYSCLOCK_ARM11 / 1000000)));
                NitroPort_PresentOpsMax[op] = 0;
            }
            NitroPort_Log("[present] the scenes' frame begins: %lu, %lu us in all, longest %lu us",
                          (unsigned long)NitroPort_SceneBegins,
                          (unsigned long)(NitroPort_SceneBeginTicks / (SYSCLOCK_ARM11 / 1000000)),
                          (unsigned long)(NitroPort_SceneBeginMax / (SYSCLOCK_ARM11 / 1000000)));
            NitroPort_SceneBeginMax = 0;
            {
                /* (the CPU's outlines: images converted with them, pixels
                 * outlined; the GPU's: scenes) */
                extern void NitroPort_Gx3dEdgeStats(uint32_t *images, uint32_t *pixels);
                extern u32 NitroPort_PicaGpuEdgeScenes, NitroPort_PicaGpuEdgeNone;
                extern u32 NitroPort_PicaScene2xUsed, NitroPort_PicaScene2xMissed;
                extern u64 NitroPort_PicaGpuEdgeArea;
                uint32_t edgeImages, edgePixels;

                NitroPort_Gx3dEdgeStats(&edgeImages, &edgePixels);
                NitroPort_Log("[present] outlines: by the CPU %lu images, %lu pixels; by the GPU %lu scenes (%lu "
                              "pixels a scene's region), %lu with none",
                              (unsigned long)edgeImages, (unsigned long)edgePixels,
                              (unsigned long)NitroPort_PicaGpuEdgeScenes,
                              (unsigned long)(NitroPort_PicaGpuEdgeScenes
                                                  ? NitroPort_PicaGpuEdgeArea / NitroPort_PicaGpuEdgeScenes
                                                  : 0),
                              (unsigned long)NitroPort_PicaGpuEdgeNone);
                NitroPort_Log("[present] the 3D at twice the size: composed from it %lu times, from the DS's size %lu "
                              "(its texture drawn over)",
                              (unsigned long)NitroPort_PicaScene2xUsed, (unsigned long)NitroPort_PicaScene2xMissed);
            }
            extern u32 NitroPort_PicaPieces1;

            {
                /* (port_gx3d_pica.c's NitroPort_PicaHelpStat: the helper's
                 * waking and pieces against this thread's, since the last
                 * line) */
                extern volatile u64 NitroPort_PicaHelpStat[10];
                u64 hs[10];
                int k;

                for (k = 0; k < 10; k++) {
                    hs[k] = NitroPort_PicaHelpStat[k];
                    NitroPort_PicaHelpStat[k] = 0;
                }
                NitroPort_Log("[helper] jobs %lu, us each start to done %lu; the helper: woke for %lu, us to its first "
                              "piece %lu, its first piece the %luth; pieces: helper %lu at %lu us each, here %lu at %lu us "
                              "each",
                              (unsigned long)hs[7], (unsigned long)(hs[7] ? hs[6] / hs[7] / 268u : 0),
                              (unsigned long)hs[5], (unsigned long)(hs[5] ? hs[4] / hs[5] / 268u : 0),
                              (unsigned long)(hs[5] ? hs[8] / hs[5] : 0), (unsigned long)hs[1],
                              (unsigned long)(hs[1] ? hs[0] / hs[1] / 268u : 0), (unsigned long)hs[3],
                              (unsigned long)(hs[3] ? hs[2] / hs[3] / 268u : 0));
            }
            NitroPort_Log("[present] scenes' vertices: pieces of 32 triangles built by core 2's helper %lu, core 1's %lu, here %lu; "
                          "%lu taken back from it; %lu waits for the helper's last, %lu us in all; the build %lu ns a triangle "
                          "(%lu triangles)",
                          (unsigned long)NitroPort_PicaPieces[0], (unsigned long)NitroPort_PicaPieces1,
                          (unsigned long)NitroPort_PicaPieces[1],
                          (unsigned long)NitroPort_PicaPiecesTaken,
                          (unsigned long)NitroPort_PicaHelpWaits,
                          (unsigned long)(NitroPort_PicaHelpWaitTicks / (SYSCLOCK_ARM11 / 1000000)),
                          (unsigned long)(NitroPort_PicaHereTris
                                              ? NitroPort_PicaHereTicks * 1000 / (SYSCLOCK_ARM11 / 1000000) /
                                                    NitroPort_PicaHereTris
                                              : 0),
                          (unsigned long)NitroPort_PicaHereTris);
        }
        {
            /* (the game's thread waiting for room in the geometry ring:
             * a geometry thread behind holds the game up) */
            static uint64_t sLastWait;
            uint64_t wait = NitroPort_Gx3dProducerWaitMicros();

            void NitroPort_Gx3dDrainStats(uint32_t *drains, uint64_t *micros);
            static uint32_t sLastDrains;
            static uint64_t sLastDrainMicros;
            uint32_t drains;
            uint64_t drainMicros;

            NitroPort_Gx3dDrainStats(&drains, &drainMicros);
            {
                static uint32_t sLastReads;
                static uint64_t sLastMicros;
                static uint32_t sLastPrefetches;
                uint32_t reads;
                uint64_t bytes, micros;

                NitroPort_FsReadStats(&reads, &bytes, &micros);
                static uint32_t sLastKeepHits;

                {
                    extern uint32_t NitroPort_PakResidentHits;
                    static uint32_t sLastResHits;
                    struct mallinfo mi = mallinfo();
                    extern u32 __ctru_heap_size;

                    NitroPort_Log("[pak] reads from the resident set %lu; heap %lu KB in use of %lu KB; linear heap "
                                  "%lu KB free",
                                  (unsigned long)(NitroPort_PakResidentHits - sLastResHits),
                                  (unsigned long)(mi.uordblks / 1024u), (unsigned long)(__ctru_heap_size / 1024u),
                                  (unsigned long)(linearSpaceFree() / 1024u));
                    sLastResHits = NitroPort_PakResidentHits;
                }
                {
                    static u64 sLastPakWait;
                    static uint32_t sLastBackoffs;

                    NitroPort_Log("[pak] the game waited %lu us for the pack (longest %lu us); the fill backed off "
                                  "%lu times",
                                  (unsigned long)((sPakGameWaitTicks - sLastPakWait) / (SYSCLOCK_ARM11 / 1000000)),
                                  (unsigned long)(sPakGameWaitMax / (SYSCLOCK_ARM11 / 1000000)),
                                  (unsigned long)(sPakBackoffs - sLastBackoffs));
                    sLastPakWait = sPakGameWaitTicks;
                    sLastBackoffs = sPakBackoffs;
                    sPakGameWaitMax = 0;
                }
                NitroPort_Log("[pak] the game read files %lu times in these 60 frames, for %lu us; %lu read-aheads, "
                              "%lu reads from the kept stream",
                              (unsigned long)(reads - sLastReads), (unsigned long)(micros - sLastMicros),
                              (unsigned long)(sPrefetchDone - sLastPrefetches),
                              (unsigned long)(NitroPort_PakKeepHits - sLastKeepHits));
                {
                    extern void NitroPort_PakMissLog(void);

                    NitroPort_PakMissLog();
                }
                sLastKeepHits = NitroPort_PakKeepHits;
                sLastReads = reads;
                sLastMicros = micros;
                sLastPrefetches = sPrefetchDone;
            }
            NitroPort_Log("[gx3dwait] the game waited %lu us for room in the geometry ring, and %lu us in %lu "
                          "read-backs (the geometry drained) in these 60 frames",
                          (unsigned long)(wait - sLastWait), (unsigned long)(drainMicros - sLastDrainMicros),
                          (unsigned long)(drains - sLastDrains));
            sLastWait = wait;
            sLastDrains = drains;
            sLastDrainMicros = drainMicros;
            {
                /* (the draw groups' cache, port_gx3d.c: groups found in it,
                 * looked at and kept, skipped as hidden, ending past their
                 * block; whether the game's thread hashes the blocks now) */
                extern uint32_t NitroPort_Gx3dGroupStats[4];
                extern int NitroPort_Gx3dGroupsActive(void);
                static uint32_t sLastGroups[4];
                uint32_t g[4];
                int k;

                for (k = 0; k < 4; k++) {
                    g[k] = __atomic_load_n(&NitroPort_Gx3dGroupStats[k], __ATOMIC_RELAXED);
                }
                NitroPort_Log("[groups] in these 60 frames: %lu found, %lu looked at, %lu hidden, %lu past their "
                              "block; the blocks hashed: %s",
                              (unsigned long)(g[0] - sLastGroups[0]), (unsigned long)(g[1] - sLastGroups[1]),
                              (unsigned long)(g[2] - sLastGroups[2]), (unsigned long)(g[3] - sLastGroups[3]),
                              NitroPort_Gx3dGroupsActive() ? "yes" : "no");
                memcpy(sLastGroups, g, sizeof(g));
            }
            {
                /* (an Old 3DS: scenes left out as a frame after one drawn) */
                extern int NitroPort_Gx3dHalfRate;
                extern uint32_t NitroPort_Gx3dHalfRateLeftOut(void);
                static uint32_t sLastHalf;
                uint32_t half = NitroPort_Gx3dHalfRateLeftOut();

                if (NitroPort_Gx3dHalfRate) {
                    NitroPort_Log("[gx3dhalf] scenes left out as a frame after one drawn: %lu in these 60 frames",
                                  (unsigned long)(half - sLastHalf));
                }
                sLastHalf = half;
            }
        }
    }
}

static void Perf_Pre(u64 tick, int start)
{
    if (start) {
        sPerfPreNext = 0;
    } else if (sPerfPreNext > 0 && sPerfPreNext <= 3) {
        u64 d = tick - sPerfPreLast;

        sPerfPreSum[sPerfPreNext - 1] += d;
        if (d > sPerfPreMax[sPerfPreNext - 1]) {
            sPerfPreMax[sPerfPreNext - 1] = d;
        }
    }
    sPerfPreLast = tick;
    sPerfPreNext++;
}

/* The frame's measured times (t0 at the hook's start; the bars' early
 * return passes 0 for the rest, so the phases are left out). t2b after the
 * 3D image's conversion, t2c after the top screen's compose, t2d after the
 * bottom's, t3 after the display capture's blend. */
/* (the helper's last frame, for the [slow] lines) */
static volatile u64 sHelper2dTicks, sHelperStart, sHelperEnd;
static volatile u64 sHookReturn, sGameWork;

/* (the handoff's steps, for the [slow] lines: the display's idle signal,
 * the game's hook entry, its wake after the wait, its Go signal) */
static volatile u64 sTickIdle, sTickHook, sTickWake, sTickGo;
static volatile u64 sLastIdle, sLastHook, sLastWake, sLastGo;
/* (the sound replies passed on while waiting: slices, the longest, and the
 * last one's end) */
static volatile u64 sPumpMax, sPumpLastEnd;
static volatile unsigned sPumpLoops;
static volatile u64 sLastPumpMax, sLastPumpEnd;
static volatile unsigned sLastPumpLoops;
static volatile u64 sLastLockWait, sLastReplyMax;
static u64 sLastTurn;
static uint32_t sLastTurnId, sLastTurnPrio;
static uintptr_t sLastTurnEntry;
static volatile int sHelperDrew;
static volatile unsigned sHelperPartial;

extern unsigned NitroPort_Render2DPartial[2];

static Thread sDisplayThread;   /* (defined below, StartDisplayThread) */
/* (the no-display-thread [slow] line's samples: the 3D thread's busy clock
 * at the last hook's end and its share of that hook, and the geometry
 * waits' and file reads' counters at the last frame's end and now) */
static u64 sSlowPrevHookGpu, sSlowPrevBusyEnd;
static uint64_t sSlowWaitPrev, sSlowWaitNow, sSlowDrainUsPrev, sSlowDrainUsNow, sSlowReadUsPrev;
static uint32_t sSlowDrainsPrev, sSlowDrainsNow, sSlowReadsPrev;

static void Perf_OnFrame(u64 t0, u64 t2, u64 t2b, u64 t2c, u64 t2d, u64 t3, u64 t4, u64 t5)
{
    u64 build, wait, publish, worker;
    uint32_t scenes, skipped, converted;
    uint32_t verts, polys;
    u64 swapTicks, texels, texTicks;
    u32 skipVerts;

    /* (a frame that took more than a V-blank and a half: its steps and the
     * frame's before it, in ms, [slow] lines, the first 40 after the
     * 2000th frame: the title's) */
    {
        static double sPrevSeg[8];
        static u64 sPrevT5;
        static unsigned sSlowLogged;
        const double ms = 1000.0 / SYSCLOCK_ARM11;
        double seg[8];

        seg[0] = sPrevT5 != 0 ? (double)(t0 - sPrevT5) * ms : 0.0;
        seg[1] = t2 ? (double)(t2 - t0) * ms : 0.0;
        seg[2] = t2b ? (double)(t2b - t2) * ms : 0.0;
        seg[3] = t2c ? (double)(t2c - t2b) * ms : 0.0;
        seg[4] = t2d ? (double)(t2d - t2c) * ms : 0.0;
        seg[5] = t3 ? (double)(t3 - t2d) * ms : 0.0;
        seg[6] = t4 ? (double)(t4 - t3) * ms : 0.0;
        seg[7] = t4 ? (double)(t5 - t4) * ms : 0.0;
        /* (this frame's samples for the no-display-thread [slow] line) */
        {
            void NitroPort_Gx3dDrainStats(uint32_t *drains, uint64_t *micros);
            uint64_t dus;
            uint32_t dn;

            NitroPort_Gx3dDrainStats(&dn, &dus);
            sSlowWaitNow = NitroPort_Gx3dProducerWaitMicros();
            sSlowDrainsNow = dn;
            sSlowDrainUsNow = dus;
        }
        static unsigned sSlowFrames;

        static long sSlowFrom = -1;

        if (sSlowFrom < 0) {
            /* (PORT_SLOW_FROM: the frame the [slow] lines start after) */
            const char *v = getenv("PORT_SLOW_FROM");

            sSlowFrom = v != NULL ? atol(v) : 2000;
        }
        if (sPerfPrevStart != 0 && ++sSlowFrames > (unsigned)sSlowFrom &&
            (t0 - sPerfPrevStart > SYSCLOCK_ARM11 / 57 ||   /* (17.5 ms: a V-blank missed) */ (sSlowFrames >= 2150 && sSlowFrames < 2210)) &&
            sSlowLogged < 4000 && !Lean()) {
            sSlowLogged++;
            {
                char pl[300];
                size_t at = 0;
                int k;

                for (k = 0; k < PROBES; k++) {
                    if (sProbeFrame[k] != 0 && sProbeName[k] != NULL && at < sizeof(pl) - 24) {
                        at += (size_t)snprintf(pl + at, sizeof(pl) - at, " %s %.1f", sProbeName[k],
                                               (double)sProbeFrame[k] * ms);
                    }
                }
                {
                    extern uint64_t NitroPort_Render2DVramFrame;

                    NitroPort_Log("[slow] probes ms:%s; A's VRAM checks %.1f", pl,
                                  (double)NitroPort_Render2DVramFrame * ms);
                }
            }
            if (sDisplayThread != NULL) {
                NitroPort_Log("[slow] handoff us: hook-idle %ld, wake-hook %ld, wake-idle %ld, go-wake %ld, start-go %ld",
                              (long)(((s64)sLastHook - (s64)sLastIdle) / (s64)(SYSCLOCK_ARM11 / 1000000)),
                              (long)(((s64)sLastWake - (s64)sLastHook) / (s64)(SYSCLOCK_ARM11 / 1000000)),
                              (long)(((s64)sLastWake - (s64)sLastIdle) / (s64)(SYSCLOCK_ARM11 / 1000000)),
                              (long)(((s64)sLastGo - (s64)sLastWake) / (s64)(SYSCLOCK_ARM11 / 1000000)),
                              (long)(((s64)t0 - (s64)sLastGo) / (s64)(SYSCLOCK_ARM11 / 1000000)));
                NitroPort_Log("[slow] wait slices %u, longest pump %ld us (lock wait %ld us, reply %ld us; sound held "
                              "the lock at most %ld us so far), wake after the last pump %ld us",
                              sLastPumpLoops, (long)(sLastPumpMax / (SYSCLOCK_ARM11 / 1000000)),
                              (long)(sLastLockWait / (SYSCLOCK_ARM11 / 1000000)),
                              (long)(sLastReplyMax / (SYSCLOCK_ARM11 / 1000000)),
                              (long)(NitroPort_SoundHoldMax / (SYSCLOCK_ARM11 / 1000000)),
                              sLastPumpEnd ? (long)(((s64)sLastWake - (s64)sLastPumpEnd) / (s64)(SYSCLOCK_ARM11 / 1000000)) : -1L);
                {
                    static uint64_t sPrevSpendTicks, sPrevReadMicros;
                    static uint32_t sPrevSpends, sPrevReads;
                    uint32_t reads;
                    uint64_t bytes, readMicros;

                    NitroPort_FsReadStats(&reads, &bytes, &readMicros);
                    NitroPort_Log("[slow] longest game-thread turn before the handoff: %lu us, thread %lu (priority %lu, "
                                  "started at %08lx); since the last slow line: %lu file reads for %lu us, %lu V-blanks "
                                  "for the reads' DS time, their handlers %lu us",
                                  (unsigned long)(sLastTurn / (SYSCLOCK_ARM11 / 1000000)), (unsigned long)sLastTurnId,
                                  (unsigned long)sLastTurnPrio, (unsigned long)sLastTurnEntry,
                                  (unsigned long)(reads - sPrevReads), (unsigned long)(readMicros - sPrevReadMicros),
                                  (unsigned long)(NitroPort_SpendVBlanks - sPrevSpends),
                                  (unsigned long)((NitroPort_SpendVBlankTicks - sPrevSpendTicks) / (SYSCLOCK_ARM11 / 1000000)));
                    sPrevReads = reads;
                    sPrevReadMicros = readMicros;
                    sPrevSpends = NitroPort_SpendVBlanks;
                    sPrevSpendTicks = NitroPort_SpendVBlankTicks;
                }
                NitroPort_Log("[slow] game work %lu us (sp&7 %u); helper 2D %.1f ms (drew %d, partial %u), start %.1f end %.1f after the frame's start",
                              (unsigned long)(sGameWork / (SYSCLOCK_ARM11 / 1000000)),
                              (unsigned)((uintptr_t)__builtin_frame_address(0) & 7u), (double)sHelper2dTicks * ms, sHelperDrew, sHelperPartial,
                              ((double)sHelperStart - (double)t0) * ms, ((double)sHelperEnd - (double)t0) * ms);
            } else {
                /* (no display thread, an Old 3DS: the frame is the hook before
                 * this one and the game's work since (gap); what the 3D's
                 * drawing thread, above the game's on core 0, took of each;
                 * the game's waits for the geometry on core 1, its file
                 * reads, and engine A's VRAM checks by part, since the last
                 * frame's end) */
                extern uint64_t NitroPort_Render2DVramPart[4];
                const u64 tpu = SYSCLOCK_ARM11 / 1000000;   /* (ticks a microsecond) */
                uint32_t reads;
                uint64_t bytes, readMicros;

                NitroPort_FsReadStats(&reads, &bytes, &readMicros);
                /* (whole microseconds: doubles here come out garbled, the
                 * stack 4 off 8 as the # line has it) */
                NitroPort_Log("[slow] 3D thread us: in the hook before %lu, in the gap %lu; the game waited for the "
                              "geometry %lu us (room) + %lu us (read-backs, %lu); file reads %lu for %lu us; A's VRAM "
                              "us: lines %lu, BGs %lu, OBJs %lu, bitmaps %lu",
                              (unsigned long)(sSlowPrevHookGpu / tpu),
                              (unsigned long)((sGpuBusyAtHook - sSlowPrevBusyEnd) / tpu),
                              (unsigned long)(sSlowWaitNow - sSlowWaitPrev),
                              (unsigned long)(sSlowDrainUsNow - sSlowDrainUsPrev),
                              (unsigned long)(sSlowDrainsNow - sSlowDrainsPrev),
                              (unsigned long)(reads - sSlowReadsPrev),
                              (unsigned long)(readMicros - sSlowReadUsPrev),
                              (unsigned long)(NitroPort_Render2DVramPart[0] / tpu),
                              (unsigned long)(NitroPort_Render2DVramPart[1] / tpu),
                              (unsigned long)(NitroPort_Render2DVramPart[2] / tpu),
                              (unsigned long)(NitroPort_Render2DVramPart[3] / tpu));
            }
            extern u32 Pad_GameFrames(void);

            NitroPort_Log("[slow] #%u gf %.0f %.1f ms: gap %.1f pre %.1f conv %.1f top %.1f cap+B %.1f rel %.1f blit %.1f vbl %.1f "
                          "| before: gap %.1f pre %.1f conv %.1f top %.1f cap+B %.1f rel %.1f blit %.1f vbl %.1f",
                          sSlowFrames, (double)Pad_GameFrames(),   /* (a double: the display's stack is 4 off 8, and
                                                                      * a word before the doubles shifted them) */ (double)(t0 - sPerfPrevStart) * ms, seg[0], seg[1], seg[2], seg[3], seg[4], seg[5], seg[6],
                          seg[7], sPrevSeg[0], sPrevSeg[1], sPrevSeg[2], sPrevSeg[3], sPrevSeg[4], sPrevSeg[5],
                          sPrevSeg[6], sPrevSeg[7]);
        }
        memcpy(sPrevSeg, seg, sizeof(seg));
        sPrevT5 = t5;
        {
            extern uint64_t NitroPort_Render2DVramPart[4];
            uint32_t reads;
            uint64_t bytes, readMicros;
            u64 busy = GpuBusyNow();

            sSlowPrevHookGpu = busy - sGpuBusyAtHook;
            sSlowPrevBusyEnd = busy;
            sSlowWaitPrev = sSlowWaitNow;
            sSlowDrainsPrev = sSlowDrainsNow;
            sSlowDrainUsPrev = sSlowDrainUsNow;
            NitroPort_FsReadStats(&reads, &bytes, &readMicros);
            sSlowReadsPrev = reads;
            sSlowReadUsPrev = readMicros;
            {
                int k;

                for (k = 0; k < 4; k++) {
                    sVramPartSum[k] += NitroPort_Render2DVramPart[k];
                }
            }
            memset(NitroPort_Render2DVramPart, 0, sizeof(NitroPort_Render2DVramPart));
        }
        memset(sProbeFrame, 0, sizeof(sProbeFrame));
        {
            extern uint64_t NitroPort_Render2DVramFrame;

            NitroPort_Render2DVramFrame = 0;
        }
    }
    if (sPerfPrevStart != 0) {
        u64 period = t0 - sPerfPrevStart;
        u64 pms = period / (SYSCLOCK_ARM11 / 1000);

        sPerfPeriodSum += period;
        if (period > SYSCLOCK_ARM11 / 60) {
            sPerfLate++;
        }
        sPerfHist[pms < 8 ? 0 : pms < 16 ? 1 : pms < 24 ? 2 : pms < 33 ? 3 : 4]++;
        sGameFrameHist[pms >= 100 ? 25 : pms / 4]++;
        if (sPerfEnd != 0) {
            u64 game = t0 - sPerfEnd;

            sPerfGameSum += game;
            if (game > sPerfGameMax) {
                sPerfGameMax = game;
            }
        }
    }
    sPerfPrevStart = t0;
    if (t2 != 0) {
        u64 d = t2 - t0;

        sPerf2dSum += d;
        if (d > sPerf2dMax) {
            sPerf2dMax = d;
        }
        d = t2b - t2;
        sPerfConvSum += d;
        if (d > sPerfConvMax) {
            sPerfConvMax = d;
        }
        d = t2c - t2b;
        sPerfComposeTopSum += d;
        if (d > sPerfComposeTopMax) {
            sPerfComposeTopMax = d;
        }
        d = t2d - t2c;
        sPerfComposeBotSum += d;
        if (d > sPerfComposeBotMax) {
            sPerfComposeBotMax = d;
        }
        d = t2d - t2b;
        sPerfComposeSum += d;
        if (d > sPerfComposeMax) {
            sPerfComposeMax = d;
        }
        d = t3 - t2d;
        sPerfCaptureSum += d;
        if (d > sPerfCaptureMax) {
            sPerfCaptureMax = d;
        }
        d = t4 - t3;
        sPerfBlitSum += d;
        if (d > sPerfBlitMax) {
            sPerfBlitMax = d;
        }
        d = t5 - t4;
        sPerfWaitSum += d;
        if (d > sPerfWaitMax) {
            sPerfWaitMax = d;
        }
    }
    sPerfEnd = t5;
    NitroPort_PicaTimes(&build, &wait, &publish);
    NitroPort_Gx3dThreadStats(&worker, &scenes, &skipped);
    NitroPort_Gx3dThreadWork(&swapTicks, &verts, &polys, &skipVerts);
    NitroPort_PicaTextureStats(&converted, &texels, &texTicks);
    {
        /* The 2D renderer's own split (its clock, main(): checking for
         * changes, drawing the changed picture, its sprites), both
         * engines; exchanged to 0 each read. */
        int e;

        for (e = 0; e < 2; e++) {
            uint64_t check, draw, spr;
            u64 d;

            NitroPort_Render2DTimes(e, &check, &draw, &spr);
            sPerf2dCheckE[e] += check;
            sPerf2dDrawE[e] += draw;
            d = draw;
            sPerf2dDrawSum += d;
            if (d > sPerf2dDrawMax) {
                sPerf2dDrawMax = d;
            }
            d = spr;
            sPerf2dObjSum += d;
            if (d > sPerf2dObjMax) {
                sPerf2dObjMax = d;
            }
        }
    }
    {
        double scene = NitroPort_Gx3dSwapMs();

        if (sPerfInit) {
            double d = scene - sPerfLastScene;

            sPerfSceneSum += d;
            if (d > sPerfSceneMax) {
                sPerfSceneMax = d;
            }
        }
        sPerfLastScene = scene;
    }
    if (sPerfInit) {
        u64 d = worker - sPerfLastWorker;

        sPerfWorkerSum += d;
        if (d > sPerfWorkerMax) {
            sPerfWorkerMax = d;
        }
        d = build - sPerfLastBuild;
        sPerfGpuBuildSum += d;
        if (d > sPerfGpuBuildMax) {
            sPerfGpuBuildMax = d;
        }
        d = wait - sPerfLastWait;
        sPerfGpuWaitSum += d;
        if (d > sPerfGpuWaitMax) {
            sPerfGpuWaitMax = d;
        }
        d = publish - sPerfLastPublish;
        sPerfGpuPublishSum += d;
        if (d > sPerfGpuPublishMax) {
            sPerfGpuPublishMax = d;
        }
    } else {
        /* The counters started before the port's first frame: take their
         * bases and start counting from the next. */
        sPerfInit = 1;
        sPerfScenesBase = scenes;
        sPerfSkippedBase = skipped;
        sPerfVertsBase = verts;
        sPerfPolysBase = polys;
        sPerfTexBase = converted;
    }
    sPerfLastWorker = worker;
    sPerfLastBuild = build;
    sPerfLastWait = wait;
    sPerfLastPublish = publish;
    sPerfCount++;
    if (sPerfCount == PERF_WINDOW) {
        Probe_Log(PERF_WINDOW);
        IdleMeterLog();
        const double ms = 1000.0 / SYSCLOCK_ARM11;

        NitroPort_Log("[perf] %d frames in %.1f ms (%.1f wall V-blanks): game %.1f/%.1f ms (scene %.1f/%.1f), "
                      "2D %.1f/%.1f (pre %.1f+%.1f+%.1f, draw %.1f/%.1f, obj %.1f/%.1f), "
                      "conv %.1f/%.1f, compose %.1f/%.1f (top %.1f/%.1f, bot %.1f/%.1f), capture %.1f/%.1f, "
                      "blit %.1f/%.1f, wait %.1f/%.1f ms; "
                      "worker %.1f/%.1f ms busy, %lu scenes (%lu skipped), %lu verts, %lu polys; "
                      "GPU build %.1f/%.1f, wait %.1f/%.1f, publish %.1f/%.1f ms, %lu textures; "
                      "late %u; hist <8 %u, 8-16 %u, 16-24 %u, 24-33 %u, 33+ %u",
                      PERF_WINDOW, (double)sPerfPeriodSum * ms,
                      (double)sPerfPeriodSum * 60.0 / (double)SYSCLOCK_ARM11,
                      (double)sPerfGameSum * ms / PERF_WINDOW, (double)sPerfGameMax * ms,
                      sPerfSceneSum / PERF_WINDOW, sPerfSceneMax,
                      (double)sPerf2dSum * ms / PERF_WINDOW, (double)sPerf2dMax * ms,
                      (double)sPerfPreSum[0] * ms / PERF_WINDOW, (double)sPerfPreSum[1] * ms / PERF_WINDOW,
                      (double)sPerfPreSum[2] * ms / PERF_WINDOW,
                      (double)sPerf2dDrawSum * ms / PERF_WINDOW, (double)sPerf2dDrawMax * ms,
                      (double)sPerf2dObjSum * ms / PERF_WINDOW, (double)sPerf2dObjMax * ms,
                      (double)sPerfConvSum * ms / PERF_WINDOW, (double)sPerfConvMax * ms,
                      (double)sPerfComposeSum * ms / PERF_WINDOW, (double)sPerfComposeMax * ms,
                      (double)sPerfComposeTopSum * ms / PERF_WINDOW, (double)sPerfComposeTopMax * ms,
                      (double)sPerfComposeBotSum * ms / PERF_WINDOW, (double)sPerfComposeBotMax * ms,
                      (double)sPerfCaptureSum * ms / PERF_WINDOW, (double)sPerfCaptureMax * ms,
                      (double)sPerfBlitSum * ms / PERF_WINDOW, (double)sPerfBlitMax * ms,
                      (double)sPerfWaitSum * ms / PERF_WINDOW, (double)sPerfWaitMax * ms,
                      (double)sPerfWorkerSum * ms / PERF_WINDOW, (double)sPerfWorkerMax * ms,
                      (unsigned long)(scenes - sPerfScenesBase),
                      (unsigned long)(skipped - sPerfSkippedBase),
                      (unsigned long)(verts - sPerfVertsBase),
                      (unsigned long)(polys - sPerfPolysBase),
                      (double)sPerfGpuBuildSum * ms / PERF_WINDOW, (double)sPerfGpuBuildMax * ms,
                      (double)sPerfGpuWaitSum * ms / PERF_WINDOW, (double)sPerfGpuWaitMax * ms,
                      (double)sPerfGpuPublishSum * ms / PERF_WINDOW, (double)sPerfGpuPublishMax * ms,
                      (unsigned long)(converted - sPerfTexBase),
                      sPerfLate, sPerfHist[0], sPerfHist[1], sPerfHist[2], sPerfHist[3], sPerfHist[4]);
        /* The next window's bases: the counters just read. */
        sPerfScenesBase = scenes;
        sPerfSkippedBase = skipped;
        sPerfVertsBase = verts;
        sPerfPolysBase = polys;
        sPerfTexBase = converted;
        sPerfPeriodSum = 0;
        sPerfGameSum = sPerfGameMax = 0;
        sPerfSceneSum = sPerfSceneMax = 0;
        sPerf2dSum = sPerf2dMax = 0;
        {
            /* (the new 3D pictures in these frames, by the V-blanks since the
             * one before: what the eye sees of the 3D's pace) */
            unsigned c[6];
            int k;

            for (k = 0; k < 6; k++) {
                c[k] = __atomic_exchange_n(&sCadence[k], 0u, __ATOMIC_ACQ_REL);
            }
            NitroPort_Log("[cadence] new 3D pictures, V-blanks after the one before: 0: %u, 1: %u, 2: %u, 3: %u, "
                          "4: %u, 5+: %u", c[0], c[1], c[2], c[3], c[4], c[5]);
        }
        {
            /* (the frame times themselves: the 3D's pictures by V-blanks
             * apart, and the game's frames by 4 ms steps) */
            char line[400];
            size_t at = 0;
            int k;

            at += (size_t)snprintf(line + at, sizeof(line) - at, "3D pictures by V-blanks apart 0-12+:");
            for (k = 0; k < 13; k++) {
                at += (size_t)snprintf(line + at, sizeof(line) - at, " %u",
                                       __atomic_exchange_n(&sCadenceFine[k], 0u, __ATOMIC_ACQ_REL));
            }
            at += (size_t)snprintf(line + at, sizeof(line) - at, "; game frames by 4 ms 0-100+:");
            for (k = 0; k < 26; k++) {
                at += (size_t)snprintf(line + at, sizeof(line) - at, " %u", sGameFrameHist[k]);
                sGameFrameHist[k] = 0;
            }
            NitroPort_Log("[frametime] %s", line);
            {
                /* (the 3D pictures taken for the screens, by V-blanks apart:
                 * what is shown, as the [frametime] line's are what's drawn) */
                extern volatile uint32_t NitroPort_Gx3dShownGaps[13];

                at = 0;
                for (k = 0; k < 13; k++) {
                    at += (size_t)snprintf(line + at, sizeof(line) - at, " %lu",
                                           (unsigned long)__atomic_exchange_n(&NitroPort_Gx3dShownGaps[k], 0u,
                                                                              __ATOMIC_ACQ_REL));
                }
                NitroPort_Log("[shown] 3D pictures shown by V-blanks apart 0-12+:%s", line);
            }
        }
        /* (whole microseconds: doubles here came out garbled) */
        NitroPort_Log("[2dsplit] us a frame: A checks %lu draws %lu, B checks %lu draws %lu",
                      (unsigned long)(sPerf2dCheckE[0] / (SYSCLOCK_ARM11 / 1000000) / PERF_WINDOW),
                      (unsigned long)(sPerf2dDrawE[0] / (SYSCLOCK_ARM11 / 1000000) / PERF_WINDOW),
                      (unsigned long)(sPerf2dCheckE[1] / (SYSCLOCK_ARM11 / 1000000) / PERF_WINDOW),
                      (unsigned long)(sPerf2dDrawE[1] / (SYSCLOCK_ARM11 / 1000000) / PERF_WINDOW));
        {
            extern uint64_t NitroPort_Render2DCheckPartE[2][8];
            int e;

            for (e = 0; e < 2; e++) {
                char parts[128];
                size_t at = 0;
                int k;

                for (k = 0; k < 8; k++) {
                    u64 v = __atomic_exchange_n(&NitroPort_Render2DCheckPartE[e][k], 0u, __ATOMIC_ACQ_REL);

                    at += (size_t)snprintf(parts + at, sizeof(parts) - at, " %d:%lu", k,
                                           (unsigned long)(v / (SYSCLOCK_ARM11 / 1000000) / PERF_WINDOW));
                }
                NitroPort_Log("[2dsplit] engine %c's check, its parts' us a frame:%s", e ? 'B' : 'A', parts);
            }
            NitroPort_Log("[2dsplit] engine A's shown VRAM hashed, us a frame: whole (H-blank) %lu, BGs %lu, "
                          "OBJs %lu, bitmap %lu",
                          (unsigned long)(sVramPartSum[0] / (SYSCLOCK_ARM11 / 1000000) / PERF_WINDOW),
                          (unsigned long)(sVramPartSum[1] / (SYSCLOCK_ARM11 / 1000000) / PERF_WINDOW),
                          (unsigned long)(sVramPartSum[2] / (SYSCLOCK_ARM11 / 1000000) / PERF_WINDOW),
                          (unsigned long)(sVramPartSum[3] / (SYSCLOCK_ARM11 / 1000000) / PERF_WINDOW));
            memset(sVramPartSum, 0, sizeof(sVramPartSum));
            {
                extern uint64_t NitroPort_Render2DTakePart[4];
                extern unsigned NitroPort_Render2DTakeCount[3];
                const u64 us = SYSCLOCK_ARM11 / 1000000;
                unsigned n = NitroPort_Render2DTakeCount[0] ? NitroPort_Render2DTakeCount[0] : 1;

                NitroPort_Log("[2dsplit] engine A's takes %u, us each: copies %lu, the wider screen's lists %lu, "
                              "the maps %lu, their tiles %lu; map entries %u, tiles taken %u each",
                              NitroPort_Render2DTakeCount[0],
                              (unsigned long)(NitroPort_Render2DTakePart[0] / us / n),
                              (unsigned long)(NitroPort_Render2DTakePart[1] / us / n),
                              (unsigned long)(NitroPort_Render2DTakePart[2] / us / n),
                              (unsigned long)(NitroPort_Render2DTakePart[3] / us / n),
                              NitroPort_Render2DTakeCount[1] / n, NitroPort_Render2DTakeCount[2] / n);
                memset(NitroPort_Render2DTakePart, 0, sizeof(NitroPort_Render2DTakePart));
                memset(NitroPort_Render2DTakeCount, 0, sizeof(NitroPort_Render2DTakeCount));
            }
            {
                extern unsigned NitroPort_Render2DBgsKept[2], NitroPort_Render2DBgsHashed[2];

                NitroPort_Log("[2dsplit] the BGs' hash kept %u times, worked out %u (engine A); B %u, %u",
                              NitroPort_Render2DBgsKept[0], NitroPort_Render2DBgsHashed[0],
                              NitroPort_Render2DBgsKept[1], NitroPort_Render2DBgsHashed[1]);
                memset(NitroPort_Render2DBgsKept, 0, sizeof(NitroPort_Render2DBgsKept));
                memset(NitroPort_Render2DBgsHashed, 0, sizeof(NitroPort_Render2DBgsHashed));
            }
        }
        memset(sPerf2dCheckE, 0, sizeof(sPerf2dCheckE));
        memset(sPerf2dDrawE, 0, sizeof(sPerf2dDrawE));
        {
            /* (port_snd.c's NitroPort_SoundParts: the sound's time by its
             * parts, whole microseconds a frame) */
            extern uint64_t NitroPort_SoundParts[12];
            extern uint32_t NitroSound_CacheStats[10];
            extern uint32_t NitroSound_CacheBytes(void);
            uint64_t sp[12];
            int k;

            for (k = 0; k < 12; k++) {
                sp[k] = __atomic_exchange_n(&NitroPort_SoundParts[k], 0u, __ATOMIC_ACQ_REL);
            }
            NitroPort_Log("[sndparts] us a frame: lock wait %lu, driver commands %lu, mix %lu, sequencer ticks %lu "
                          "(%lu ticks); frames mixed %lu, channel-frames %lu (PCM8 %lu, PCM16 %lu, ADPCM %lu, PSG %lu), "
                          "frames captured %lu; ADPCM cache: blocks %lu from it, %lu not, %lu fills; misses: not "
                          "clean %lu, too long %lu (longest %lu), none %lu, state %lu, end %lu, written %lu; %lu KB in it",
                          (unsigned long)(sp[0] / (SYSCLOCK_ARM11 / 1000000) / PERF_WINDOW),
                          (unsigned long)(sp[1] / (SYSCLOCK_ARM11 / 1000000) / PERF_WINDOW),
                          (unsigned long)(sp[2] / (SYSCLOCK_ARM11 / 1000000) / PERF_WINDOW),
                          (unsigned long)(sp[3] / (SYSCLOCK_ARM11 / 1000000) / PERF_WINDOW), (unsigned long)sp[5],
                          (unsigned long)sp[4], (unsigned long)sp[6], (unsigned long)sp[8], (unsigned long)sp[9],
                          (unsigned long)sp[10], (unsigned long)sp[11], (unsigned long)sp[7],
                          (unsigned long)__atomic_exchange_n(&NitroSound_CacheStats[0], 0u, __ATOMIC_ACQ_REL),
                          (unsigned long)__atomic_exchange_n(&NitroSound_CacheStats[1], 0u, __ATOMIC_ACQ_REL),
                          (unsigned long)__atomic_exchange_n(&NitroSound_CacheStats[2], 0u, __ATOMIC_ACQ_REL),
                          (unsigned long)__atomic_exchange_n(&NitroSound_CacheStats[3], 0u, __ATOMIC_ACQ_REL),
                          (unsigned long)__atomic_exchange_n(&NitroSound_CacheStats[4], 0u, __ATOMIC_ACQ_REL),
                          (unsigned long)__atomic_exchange_n(&NitroSound_CacheStats[9], 0u, __ATOMIC_ACQ_REL),
                          (unsigned long)__atomic_exchange_n(&NitroSound_CacheStats[5], 0u, __ATOMIC_ACQ_REL),
                          (unsigned long)__atomic_exchange_n(&NitroSound_CacheStats[6], 0u, __ATOMIC_ACQ_REL),
                          (unsigned long)__atomic_exchange_n(&NitroSound_CacheStats[7], 0u, __ATOMIC_ACQ_REL),
                          (unsigned long)__atomic_exchange_n(&NitroSound_CacheStats[8], 0u, __ATOMIC_ACQ_REL),
                          (unsigned long)(NitroSound_CacheBytes() / 1024u));
            if (NitroPortDsp_On()) {
                NitroPortDsp_LogStats();
            }
        }
        sPerf2dDrawSum = sPerf2dDrawMax = 0;
        sPerf2dObjSum = sPerf2dObjMax = 0;
        sPerfPreSum[0] = sPerfPreMax[0] = 0;
        sPerfPreSum[1] = sPerfPreMax[1] = 0;
        sPerfPreSum[2] = sPerfPreMax[2] = 0;
        sPerfConvSum = sPerfConvMax = 0;
        sPerfComposeSum = sPerfComposeMax = 0;
        sPerfComposeTopSum = sPerfComposeTopMax = 0;
        sPerfComposeBotSum = sPerfComposeBotMax = 0;
        sPerfCaptureSum = sPerfCaptureMax = 0;
        sPerfBlitSum = sPerfBlitMax = 0;
        sPerfWaitSum = sPerfWaitMax = 0;
        sPerfWorkerSum = sPerfWorkerMax = 0;
        sPerfGpuBuildSum = sPerfGpuBuildMax = 0;
        sPerfGpuWaitSum = sPerfGpuWaitMax = 0;
        sPerfGpuPublishSum = sPerfGpuPublishMax = 0;
        sPerfLate = 0;
        memset(sPerfHist, 0, sizeof(sPerfHist));
        sPerfCount = 0;
    }
}
#endif

/* Whether engine B's picture may be drawn again this frame, when the game's
 * thread draws it (no helper on core 1): every frame on a New 3DS; as an
 * Old 3DS every 6th (PORT_SUB2D_EVERY=N), where a lower screen drawn again
 * took 75 ms, 15 ms a frame in the field with the C-Gear changing 5 to 24
 * times a second (2026-12-09); every 6th: walking in the field smoother,
 * the 2D 9.3 to 7.6 ms a frame. A change waits for the next one due. */
static int O3dsMode(void);
static void GxPlaceForScenes(void);
/* (L+SELECT, debug builds: the GPU path turned off as the game runs) */
static int sGpuPathUserOff;
/* (an Old 3DS: the 3D's drawing thread above the game's, GpuThreadPlace;
 * PORT_GPU_FIRST=0 or R+SELECT, debug builds: below it) */
static int sGpuFirst;
static void GpuThreadPlace(void);
static int SubRedrawDue(void)
{
    static int sEvery = -1;
    static unsigned sCount;

    if (sEvery < 0) {
        const char *v = getenv("PORT_SUB2D_EVERY");

        sEvery = v != NULL && atoi(v) >= 1 ? atoi(v) : O3dsMode() ? 6 : 1;
        if (sEvery > 1) {
            NitroPort_Log("[display] engine B drawn again every %d frames at most", sEvery);
        }
    }
    return sEvery <= 1 || sCount++ % (unsigned)sEvery == 0;
}

/* Whether engine A's picture may be checked and drawn again this frame:
 * every frame on a New 3DS; as an Old 3DS every 2nd (PORT_MAIN2D_EVERY=N),
 * where in a battle its checks took 5.5 ms a frame and its drawings 7.3
 * (the HP boxes and text changing all the time), 2026-12-10. The 3D isn't
 * held back by it, only the 2D around it. */
/* (a New 3DS: every frame, but the one after a drawing that took over
 * 6 ms, MainRedrawNote: in a battle's busy moments engine A's drawings took
 * 8 to 18 ms of the display thread's 16.7, the frame late, 2026-12-10; the
 * next is left out then, never two in a row. PORT_MAIN2D_ADAPT=0: off) */
static int sMainSkipNext;
static void MainRedrawNote(u64 t0, int drew)
{
    static int sAdapt = -1;

    if (sAdapt < 0) {
        const char *v = getenv("PORT_MAIN2D_ADAPT");

        sAdapt = v == NULL || atoi(v) != 0;
    }
    if (sAdapt && drew && svcGetSystemTick() - t0 > (u64)SYSCLOCK_ARM11 * 6u / 1000u) {
        sMainSkipNext = 1;
    }
}
static int MainRedrawDue(void)
{
    static int sEvery = -1;
    static unsigned sCount;

    if (sEvery < 0) {
        const char *v = getenv("PORT_MAIN2D_EVERY");

        sEvery = v != NULL && atoi(v) >= 1 ? atoi(v) : O3dsMode() ? 2 : 1;
        if (sEvery > 1) {
            NitroPort_Log("[display] engine A checked and drawn again every %d frames at most", sEvery);
        }
    }
    if (sEvery <= 1) {
        if (sMainSkipNext) {
            sMainSkipNext = 0;
            return 0;
        }
        return 1;
    }
    return sCount++ % (unsigned)sEvery == 0;
}

/* Engine B drawn on core 1 in the background, when the display thread
 * isn't there (an Old 3DS): the game's thread takes engine B's state
 * (NitroPort_Render2DTakeState) and posts it, and goes on; this thread
 * draws and composes it into sSubAsyncPix, and a later frame of the game's
 * takes that picture. The game's thread never waits for it: drawn there,
 * a lower screen took 19 ms of the frame it was drawn in, one frame in 6
 * as long again as the others, 2026-12-09. PORT_SUB_ASYNC=0, debug builds:
 * on the game's thread. */
/* (defined below) */
static u32 sBottomSerial;
static int Core1Allowed(void);
enum { SUBASYNC_IDLE, SUBASYNC_POSTED, SUBASYNC_DONE };
static Thread sSubAsync;
static LightEvent sSubAsyncGo;
static volatile int sSubAsyncState;
static uint16_t sSubAsyncPix[SCREEN_W * SCREEN_H] __attribute__((aligned(8)));
static unsigned sSubAsyncDrawn, sSubAsyncTaken;
static volatile int sSubAsyncQuit;   /* (the program's close: StopWorkerThreads) */

static void SubAsyncMain(void *arg)
{
    (void)arg;
    NitroPort_CrashHandlerHere();
    for (;;) {
        NITRO_WHERE(5, "lower screen (core 1): waits");
        LightEvent_Wait(&sSubAsyncGo);
        if (__atomic_load_n(&sSubAsyncQuit, __ATOMIC_SEQ_CST)) {
            return;
        }
        if (__atomic_load_n(&sSubAsyncState, __ATOMIC_ACQUIRE) != SUBASYNC_POSTED) {
            continue;
        }
        NITRO_WHERE(5, "lower screen (core 1): draws");
#if PORT_DEBUG
        {
            u64 t = svcGetSystemTick();

            if (NitroPort_Render2DSplitIfChanged(1, sUnder[1], &sSplit[1])) {
                sSubAsyncDrawn++;
            }
            sProbeSum[7] += svcGetSystemTick() - t;
            sProbeName[7] = "2dB(core1)";
        }
#else
        if (NitroPort_Render2DSplitIfChanged(1, sUnder[1], &sSplit[1])) {
            sSubAsyncDrawn++;
        }
#endif
        NitroPort_ComposeScreen(sUnder[1], &sSplit[1], NULL, NULL, sSubAsyncPix);
        __atomic_store_n(&sSubAsyncState, SUBASYNC_DONE, __ATOMIC_RELEASE);
    }
}

/* (the game's thread, in the display's frame) The picture drawn since the
 * last call taken into sPixels[1], and the next drawing posted when one is
 * due. 1 when the background drawing is on (nothing else to do for engine
 * B), 0 when it isn't. */
static int SubAsyncFrame(void)
{
    int state;

    if (sSubAsync == NULL) {
        return 0;
    }
    state = __atomic_load_n(&sSubAsyncState, __ATOMIC_ACQUIRE);
    if (state == SUBASYNC_DONE) {
        memcpy(sPixels[1], sSubAsyncPix, sizeof(sPixels[1]));
        sBottomSerial++;
        sSubAsyncTaken++;
        state = SUBASYNC_IDLE;
        __atomic_store_n(&sSubAsyncState, state, __ATOMIC_RELEASE);
    }
    if (state == SUBASYNC_IDLE && SubRedrawDue()) {
        NitroPort_Render2DTakeState(1);
        __atomic_store_n(&sSubAsyncState, SUBASYNC_POSTED, __ATOMIC_RELEASE);
        LightEvent_Signal(&sSubAsyncGo);
    }
    return 1;
}

static void SubAsyncStart(s32 priority)
{
#if PORT_DEBUG
    if (getenv("PORT_SUB_ASYNC") != NULL && atoi(getenv("PORT_SUB_ASYNC")) == 0) {
        return;
    }
#endif
    if (!O3dsMode() || !Core1Allowed()) {
        return;
    }
    LightEvent_Init(&sSubAsyncGo, RESET_ONESHOT);
    sSplit[1].snapshot = 1;
    /* (below the sound and the geometry's second stage there) */
    sSubAsync = threadCreate(SubAsyncMain, NULL, 64 * 1024, priority + 2, 1, false);
    if (sSubAsync == NULL) {
        sSplit[1].snapshot = 0;
        NitroPort_Log("[display] couldn't start engine B's thread on core 1; it's drawn on the game's");
        return;
    }
    NitroPort_Log("[display] engine B drawn on core 1 in the background");
}

/* The display thread's helper on core 1 (StartDisplayThread): engine B's
 * 2D, drawn while the display thread draws engine A's. */
static Thread sSubThread;
static LightEvent sSubGo, sSubDone;
/* (no stereo) The helper also makes engine B's picture and puts it on its
 * screen (sHelperBlit), the display thread doing engine A's: where it put
 * it, for Debug_FrameFb. */
static volatile int sHelperBlit, sHelperAOnTop;
/* (the screens by the GPU) the helper composes engine B's picture all the
 * same, and on the lower screen converts it for the GPU too: sHelperB565 */
static volatile int sHelperCompose;
static u16 sHelperB565[256 * 192] __attribute__((aligned(8)));
static u16 *sHelperFbTop, *sHelperFbRight, *sHelperFbBottom;
static u16 *Blit(gfxScreen_t screen, gfx3dSide_t side, const uint16_t *ds, int centerX);
/* (and the display capture's bottom rows, from CAPTURE_SPLIT_ROW: the
 * frame's 3D image, when the display thread has it, sCapGo) */
static Thread sGxStageBThread;   /* (StartGeometryStageB: with it on core 1, the capture stays here) */
#define CAPTURE_SPLIT_ROW 128
static LightEvent sCapGo, sCapDone;
static const uint16_t *sCapJobImage;
static const uint8_t *sCapJobAlpha;
static volatile int sCapJobSkip;
/* (the capture's rows shared: each thread takes the next CAP_CHUNK rows
 * until none are left, so the display thread does them all while the
 * helper is still busy with engine B; a fixed half kept it waiting for
 * core 1, 11-13 ms at the title, 2026-12-04) */
#define CAP_CHUNK 16
static int sCapNext;

static void CaptureChunks(const uint16_t *img3d, const uint8_t *alpha3d)
{
    for (;;) {
        int y = __atomic_fetch_add(&sCapNext, CAP_CHUNK, __ATOMIC_ACQ_REL);

        if (y >= NITRO_RENDER2D_MAX_H) {
            break;
        }
        NitroPort_CaptureEngineAImageRows(sPixels[0], img3d, alpha3d, y, y + CAP_CHUNK, 0);
    }
}
#if PORT_DEBUG
static uint16_t sCapCheckB[SCREEN_W * SCREEN_H];   /* ([capcheck]) */
#endif   /* (the conversion did the capture's rows: none for the helper) */

/* (the helper's job, each frame: engine B's 2D, then its picture composed
 * or blitted) Done by the helper, or by the display thread when it takes
 * the job back (SubTakeBack). */
/* (SubWork's last time, and on which thread: the helper's or the display's;
 * sSubOnDisplay: frames left with engine B kept on the display thread) */
static u64 sSubWorkTicks;
static int sSubWorkOnHelper, sSubOnDisplay;
static unsigned sSubMoves;

/* (the helper's picture, sHelperB565: composed and converted again only
 * when engine B was drawn, or its master brightness, its 3D bit or which
 * screen it goes to moved; counted (sHelperB565Serial) for the present's
 * hash, kept until then. Done every frame before, and hashed, 2026-12-10) */
static u32 sHelperB565Serial, sHelperB565Done, sHelperB565HashedSerial = 0xFFFFFFFFu, sHelperB565Hash;
static int sHelperB565Mb = -1, sHelperB565Has3d, sHelperB565AOnTop;

static void SubWork(void)
{
    u64 subT0 = svcGetSystemTick();
    int drew;

#if PORT_DEBUG
    {
        u64 t = svcGetSystemTick();

        sHelperDrew = NitroPort_Render2DSplitIfChanged(1, sUnder[1], &sSplit[1]);
        drew = sHelperDrew;
        sHelperPartial = NitroPort_Render2DPartial[1];
        sHelper2dTicks = svcGetSystemTick() - t;
        sHelperStart = t;
        sProbeSum[7] += sHelper2dTicks;
        sProbeName[7] = "2dB(core1)";
    }
#else
    drew = NitroPort_Render2DSplitIfChanged(1, sUnder[1], &sSplit[1]);
#endif
    if (sHelperCompose && !sHelperBlit) {
        int i;

        if (!drew && sHelperB565Done && sHelperB565Mb == sSplit[1].masterBright &&
            sHelperB565Has3d == sSplit[1].has3d && sHelperB565AOnTop == sHelperAOnTop) {
            goto composed;   /* (the same picture as the frame before) */
        }
        sHelperB565Done = 1;
        sHelperB565Mb = sSplit[1].masterBright;
        sHelperB565Has3d = sSplit[1].has3d;
        sHelperB565AOnTop = sHelperAOnTop;
        sHelperB565Serial++;

        NitroPort_ComposeScreen(sUnder[1], &sSplit[1], NULL, NULL, sPixels[1]);
        if (sHelperAOnTop) {
            for (i = 0; i < 256 * 192; i++) {
                sHelperB565[i] = sToRgb565[sPixels[1][i] & 0x7FFF];
            }
        }
    }
composed:
    if (sHelperBlit) {
        NitroPort_ComposeScreen(sUnder[1], &sSplit[1], NULL, NULL, sPixels[1]);
        if (!sHelperAOnTop) {
            u16 w, h;

            sHelperFbTop = Blit(GFX_TOP, GFX_LEFT, sPixels[1], 40);
            sHelperFbRight = (u16 *)gfxGetFramebuffer(GFX_TOP, GFX_RIGHT, &w, &h);
            memcpy(sHelperFbRight, sHelperFbTop, (size_t)w * h * 2);
        } else {
            sHelperFbBottom = Blit(GFX_BOTTOM, GFX_LEFT, sPixels[1], 0);
        }
    }
#if PORT_DEBUG
    sHelperEnd = svcGetSystemTick();
#endif
    sSubWorkTicks = svcGetSystemTick() - subT0;
}

/* (the frame's job: SUB_POSTED by the display thread with sSubGo, then
 * SUB_HELPER once the helper starts it, or SUB_TAKEN_BACK by the display
 * thread if the helper hadn't started it 2 ms after engine A's picture was
 * done; whichever changes it from SUB_POSTED does it. The helper on core 1
 * was at times not run for 0.9 s, the display waiting for it, the helper's
 * last place "waits for sSubGo": core 1 is shared with the system and with
 * the sound and the 3D conversion above the helper, 2026-12-03) */
enum { SUB_IDLE, SUB_POSTED, SUB_HELPER, SUB_TAKEN_BACK, SUB_DISPLAY };
static volatile int sSubJob;
static unsigned sSubTakenBack;
static int sSubMine;   /* (this frame's job taken back: nothing to wait for) */

static void SubThreadMain(void *arg)
{
    (void)arg;
    NitroPort_CrashHandlerHere();
    for (;;) {
        int posted = SUB_POSTED;

        NITRO_WHERE(5, "helper: waits for sSubGo");
        LightEvent_Wait(&sSubGo);
#if PORT_DEBUG
        {
            /* (PORT_SUB_STARVE=N: every Nth frame the helper held 50 ms
             * first, as when core 1 didn't run it: SubTakeBack's test) */
            static int starve = -1;
            static unsigned n;

            if (starve < 0) {
                const char *v = getenv("PORT_SUB_STARVE");
                starve = v != NULL ? atoi(v) : 0;
            }
            if (starve > 0 && ++n % (unsigned)starve == 0) {
                NITRO_WHERE(5, "helper: held 50 ms (PORT_SUB_STARVE)");
                svcSleepThread(50 * 1000 * 1000);
            }
        }
#endif
        if (!__atomic_compare_exchange_n(&sSubJob, &posted, SUB_HELPER, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            continue;   /* (taken back, or a wake from one that was) */
        }
        NITRO_WHERE(5, "helper: engine B's 2D and picture");
        SubWork();
        sSubWorkOnHelper = 1;
        LightEvent_Signal(&sSubDone);
        NITRO_WHERE(5, "helper: waits for sCapGo");
        LightEvent_Wait(&sCapGo);
        NITRO_WHERE(5, "helper: the capture's rows");
        if (!sCapJobSkip) {
            CaptureChunks(sCapJobImage, sCapJobAlpha);
            LightEvent_Signal(&sCapDone);
        }
    }
}

/* (the display thread) The helper's job done, when it's the helper's. */
static void SubDoneWait(void)
{
    if (!sSubMine) {
        NITRO_WHERE(4, "display: waits for sSubDone");
        LightEvent_Wait(&sSubDone);
    }
}

/* (the display thread, before the capture) TRUE if this frame's job is the
 * display thread's: the helper not started 2 ms after the display was ready
 * for it, then done here. */
static int SubTakeBack(void)
{
    int posted = SUB_POSTED, waited;

    if (sSubThread == NULL) {
        return 0;
    }
    if (__atomic_load_n(&sSubJob, __ATOMIC_ACQUIRE) == SUB_DISPLAY) {
        /* (the display thread's this frame: SubPlace) */
        __atomic_store_n(&sSubJob, SUB_TAKEN_BACK, __ATOMIC_RELEASE);
        SubWork();
        sSubWorkOnHelper = 0;
        return 1;
    }
    for (waited = 0; waited < 10 && __atomic_load_n(&sSubJob, __ATOMIC_ACQUIRE) == SUB_POSTED; waited++) {
        svcSleepThread(200 * 1000);
    }
    if (!__atomic_compare_exchange_n(&sSubJob, &posted, SUB_TAKEN_BACK, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    if (sSubTakenBack++ < 20) {
        NitroPort_Log("[helper] engine B's job taken back from the helper on core 1, not started after 2 ms "
                      "(frame %lu)", (unsigned long)sFrame);
    }
    SubWork();
    sSubWorkOnHelper = 0;
    return 1;
}

/* (the display thread, posting the frame's job) Engine B on the helper on
 * core 1, unless it was heavy there: core 1 is about three times slower,
 * and shared with the sound, and a menu's engine B took 10-13 ms on it
 * while the display thread waited for the capture's rows (2026-12-04).
 * Over 7 ms there, it's the display thread's for 60 frames, and for as
 * long as it costs that thread more than 2 ms. */
static int SubPlace(void)
{
    const u64 ms = SYSCLOCK_ARM11 / 1000;
    static int on = -1;

    /* (off unless PORT_SUB_PLACE=1: the display thread too slow with both
     * engines at the title and menus, missed frames 20-30 -> 52-65 in the
     * replay, 2026-12-04) */
    if (on < 0) {
        const char *v = getenv("PORT_SUB_PLACE");

        on = v != NULL && v[0] == '1';
    }
    if (!on) {
        return 0;
    }
    if (sSubWorkOnHelper && sSubWorkTicks > 7 * ms) {
        if (sSubOnDisplay == 0 && sSubMoves++ < 20) {
            NitroPort_Log("[helper] engine B to the display thread: %lu us on core 1 (frame %lu)",
                          (unsigned long)(sSubWorkTicks * 1000 / ms), (unsigned long)sFrame);
        }
        sSubOnDisplay = 60;
    } else if (!sSubWorkOnHelper && sSubOnDisplay > 0 && sSubWorkTicks > 2 * ms) {
        sSubOnDisplay = 60;
    }
    if (sSubOnDisplay > 0) {
        sSubOnDisplay--;
        return 1;
    }
    return 0;
}

/* The 3D image's conversion shared with core 1 (NitroPort_Gx3dSetConvertSplit):
 * a thread there takes its part, the display thread the rest. */
static Thread sConvThread;
static LightEvent sConvGo, sConvDone;

/* (held from a job's start to its end: the 3D image's conversion and the
 * front layer's rows may be asked for from two threads) */
static LightLock sConvUse;

static void ConvStart(void)
{
    LightLock_Lock(&sConvUse);
    LightEvent_Signal(&sConvGo);
}

static void ConvWait(void)
{
    NITRO_WHERE(4,"display: waits for the conversion");
    LightEvent_Wait(&sConvDone);
    LightLock_Unlock(&sConvUse);
}

/* (the display thread's other jobs for it: the front layer's rows,
 * PresentConvertOverRows; NULL the 3D image's conversion) */
static void (*volatile sConvJob)(void);

static void ConvThreadMain(void *arg)
{
    (void)arg;
    NitroPort_CrashHandlerHere();
    for (;;) {
        void (*job)(void);

        NITRO_WHERE(7, "conversion: waits for sConvGo");
        LightEvent_Wait(&sConvGo);
        NITRO_WHERE(7, "conversion: converts");
        job = __atomic_load_n(&sConvJob, __ATOMIC_ACQUIRE);
        if (job != NULL) {
            job();
        } else {
            NitroPort_Gx3dConvertSplitRun();
        }
        LightEvent_Signal(&sConvDone);
    }
}

/* The display thread (StartDisplayThread): the frame to draw, its state
 * taken; sDisplayGo when there is one, sDisplayIdle when it's shown. */
static Thread sDisplayThread;
static LightEvent sDisplayGo, sDisplayIdle;
static float sJobStrength;
static int sJobAOnTop;

/* The frame's pictures: the 2D, the 3D between its layers, the display
 * capture, and the screens, then the V-blank. On the display thread (core
 * 3, StartDisplayThread) from the state the game's thread took when it
 * handed the frame over, while the game makes the next one; or at the end
 * of NitroPort_OnFrame without the thread. perfT0: when it began. */
static int CaptureEveryFrame(void);
/* --------------------------------------------- the screens, by the GPU
 * The display thread composes the screens' DS pictures as before, but the
 * GPU puts them on the LCDs (NitroPort_PicaPresent, on the 3D's thread,
 * citro3d's one user): they go as RGB565 rows into one of three slots, the
 * newest waiting one replaces an older, and the 3D's thread presents it
 * before its next scene. The display thread doesn't wait for it.
 * PORT_GPU_PRESENT=0 (debug builds) keeps the CPU's blits. */
/* (4: the one waiting, the one being presented, the one presented last,
 * which the GPU may still read when the present is queued whole, and the
 * one being written) */
#define PRESENT_FIFO 2    /* (pictures queued at most: sPresentFifo) */
#define PRESENT_SLOTS (4 + PRESENT_FIFO)
static int sPresentGpu;
/* The lower screen by the GPU too (PORT_GPU_PRESENT_BOTTOM=0, debug builds,
 * keeps the helper's blit): the Kyurem benchmark (a replayed boot, the
 * title held) ran 60 frames in 1.11 s with it against 1.14 without
 * (2026-11-27, the console). */
static int sPresentBottomGpu = 1;
static u16 *sPresentPics[PRESENT_SLOTS][3];   /* upper left, upper right, lower: 256 x 256 RGB565, tiled (see PresentConvert), in linear memory */
/* (the upper screen composed by the GPU, step 2: the 2D behind the 3D in
 * sPresentPics[slot][0], each eye's 3D and the 2D in front here, linear
 * premultiplied RGBA8 256 x 192; PORT_GPU_COMPOSE=0, debug builds, keeps
 * the CPU's compose) */
static u32 *sPresentRaw[PRESENT_SLOTS][2], *sPresentOver[PRESENT_SLOTS];
static NitroPortPresentCompose sPresentCompose[PRESENT_SLOTS];
static int sPresentComposed[PRESENT_SLOTS];
/* (the upper screen stretched over the whole width: an encounter effect
 * drawn from a capture of the wider view, NitroPort_FieldEffectStretched) */
static int sPresentStretch[PRESENT_SLOTS];
static int sGpuCompose = 1;
/* (premultiplied: a 5-bit level at alpha 0-16, in 8 bits) */
static uint8_t sPremul[17][32];
static u32 *sPresentSides[PRESENT_SLOTS];
static int sPresentStereo[PRESENT_SLOTS], sPresentHasBottom[PRESENT_SLOTS];
static int sPresentWaiting = -1, sPresentBusy = -1, sPresentLast = -1;
static LightLock sPresentLock;
/* A frame in flight (the user chose it, 2026-12-04: a turn-based game, a
 * frame more of latency for no missed ones): the display thread's picture
 * goes into sPresentFifo, and the pacer thread hands the oldest to the
 * GPU's at each V-blank. The display thread doesn't wait for the V-blank:
 * it waits for room in the queue before the next picture (sPresentRoom), so
 * finished pictures are ready ahead, and frames that take longer than a
 * V-blank to draw, even two running (the menus' whole redraws), show no
 * repeat. One deep missed those two, 2026-12-04. sScreenRepeats:
 * the V-blanks the queue was empty at (a picture shown twice), for the [gf]
 * lines. PORT_FIFO=0 (debug builds) keeps the V-blank wait as before. */
static int sPresentFifo[PRESENT_FIFO], sPresentFifoN, sPresentFifoOn;
static LightEvent sPresentRoom;
static Thread sPacerThread;
static u64 sPresentHandedAt;   /* (when the pacer last handed one to the GPU's thread) */
static volatile u32 sPresentsSkippedBoth;   /* (presents the same as the screens, left out: PresentRun) */
static volatile u32 sScreenRepeats, sScreenShown, sScreenGpuLate;
static int sPresentFifoFrame;   /* (DisplayFrame: this frame's picture went into the queue) */
static LightEvent sGpuGo;

static int PresentInit(void)
{
    int i, e;

    LightLock_Init(&sPresentLock);
    for (i = 0; i < PRESENT_SLOTS; i++) {
        for (e = 0; e < 3; e++) {
            sPresentPics[i][e] = linearAlloc(256 * 256 * 2);
            if (sPresentPics[i][e] == NULL) {
                return 0;
            }
            memset(sPresentPics[i][e], 0, 256 * 256 * 2);
        }
        for (e = 0; e < 2; e++) {
            sPresentRaw[i][e] = linearAlloc(256 * 256 * 4);   /* (tiled: a whole texture) */
        }
        sPresentOver[i] = linearAlloc(256 * 256 * 4);
        sPresentSides[i] = linearAlloc(128 * 256 * 4);
        if (sPresentRaw[i][0] == NULL || sPresentRaw[i][1] == NULL || sPresentOver[i] == NULL) {
            sGpuCompose = 0;
        }
    }
    for (i = 0; i <= 16; i++) {
        for (e = 0; e < 32; e++) {
            sPremul[i][e] = (uint8_t)((e * 255 / 31) * i / 16);
        }
    }
#if PORT_DEBUG
    if (getenv("PORT_GPU_COMPOSE") != NULL && atoi(getenv("PORT_GPU_COMPOSE")) == 0) {
        sGpuCompose = 0;
    }
    if (getenv("PORT_PRESENT_SKIP") != NULL && atoi(getenv("PORT_PRESENT_SKIP")) == 0) {
        sPresentSkip = 0;
    }
    if (getenv("PORT_RAW_EDGES") != NULL && atoi(getenv("PORT_RAW_EDGES")) == 0) {
        NitroPort_Gx3dSetRawEdges(0);
    }
#endif
    NitroPort_Log("[present] the upper screen's compose: %s", sGpuCompose ? "the GPU's when it can" : "the CPU's");
    return 1;
}

/* The 2D in front of the 3D (colour | 0x8000 where it covers, alpha 0-16)
 * as premultiplied RGBA8 words in the colour buffer's byte order (red in
 * the top byte, alpha in the bottom). */
/* (PORT_PRESENT_TILED=0, debug builds: linear pictures, tiled by an upload
 * transfer on the GPU's queue) The pictures written in the texture's own
 * order: 8 x 8 tiles, the pixels in each in Z order (x's bits at the even
 * places, y's at the odd), the rows of tiles from the bottom, so the
 * picture's row y is the texture's row 255 - y, as the transfer with its
 * vertical flip wrote them. */
static int sPresentTiled = 1;
static const uint8_t kTileX[8] = {0, 1, 4, 5, 16, 17, 20, 21};
static const uint8_t kTileY[8] = {0, 2, 8, 10, 32, 34, 40, 42};

static inline u16 *TiledRow(u16 *dst, int y)
{
    int ty = 255 - y;

    return dst + (ty >> 3) * (32 * 64) + kTileY[ty & 7];
}

/* (the same for a 32-bit texture: RGBA8) */
static inline u32 *TiledRow32(u32 *dst, int y)
{
    int ty = 255 - y;

    return dst + (ty >> 3) * (32 * 64) + kTileY[ty & 7];
}

/* (the wider screen's sides, per slot: a 128 x 256 RGBA8 texture, tiled;
 * columns 0-31 the 2D behind's left band, 32-63 its right, 64-127 the
 * 2D in front's (premultiplied, as PresentConvertOverRows)) */
static void PresentSides(u32 *dst)
{
    int y, x, b;

    for (y = 0; y < 192; y++) {
        int ty = 255 - y;
        u32 *row = dst + (ty >> 3) * (16 * 64) + kTileY[ty & 7];

        for (b = 0; b < 2; b++) {
            /* (the canvas's x of the band: left of the DS's, right of it) */
            int cx0 = b ? WIDE_CANVAS_X + SCREEN_W : 0;

            for (x = 0; x < 32; x++) {
                int at = y * WIDE_CANVAS_W + cx0 + x, tx = b * 32 + x, ox = 64 + tx;
                uint16_t c = sUnderWide[at], o = sOverWide[at];
                u32 w = 0;

                row[(tx >> 3) * 64 + kTileX[tx & 7]] = ((u32)sPremul[16][c & 31] << 24) |
                                                       ((u32)sPremul[16][(c >> 5) & 31] << 16) |
                                                       ((u32)sPremul[16][(c >> 10) & 31] << 8) | 0xFFu;
                if (o & 0x8000) {
                    int a = sOverAlphaWide[at] > 16 ? 16 : sOverAlphaWide[at];
                    const uint8_t *t = sPremul[a];

                    w = ((u32)t[o & 31] << 24) | ((u32)t[(o >> 5) & 31] << 16) | ((u32)t[(o >> 10) & 31] << 8) |
                        (u32)(a * 255 / 16);
                }
                row[(ox >> 3) * 64 + kTileX[ox & 7]] = w;
            }
        }
    }
}

/* What a screen's picture is made of, hashed while it's converted: a
 * present leaves out a screen whose hash is the same as the two it showed
 * last (both framebuffers have that picture already). PORT_PRESENT_SKIP=0,
 * debug builds: every screen every time. */
#define PRESENT_HASH(h, v) ((h) = ((h) ^ (u32)(v)) * 0x9E3779B1u)
static u32 sPresentKey[PRESENT_SLOTS][2];   /* (the upper screen's, the lower's) */
/* What each slot's pictures were converted from (0 none): upper left,
 * upper right, lower, the 3D's two eyes, the 2D in front. A picture whose
 * source is the same as the one the slot holds already isn't converted
 * again: the slots go round four presents, and the lower screen, the 2D in
 * front and the 3D (a new one every other frame) mostly come back the
 * same. */
enum { TAG_TOP, TAG_TOPR, TAG_BOTTOM, TAG_3D, TAG_3DR, TAG_OVER, TAGS };
static u32 sSlotTag[PRESENT_SLOTS][TAGS];
/* The 3D's tiled copies (sPresentRaw[b]), a pool of their own: each made
 * once for its image (tagged with its generation and eyes) and used by
 * every present while that image is the newest; one is written over only
 * when no slot still waiting, drawn or on the screen uses it. */
static u32 sBuf3dTag[PRESENT_SLOTS], sBuf3dKey[PRESENT_SLOTS];
static int sBuf3dOpaque[PRESENT_SLOTS];      /* (both eyes' pixels all opaque) */
static int sSlotOverEmpty[PRESENT_SLOTS];    /* (the slot's 2D in front: nothing) */
static int sSlotUnderUniform[PRESENT_SLOTS]; /* (the slot's upper picture all one colour: sSlotUnderColor) */
static u32 sSlotUnderColor[PRESENT_SLOTS];

/* (the upper picture, DS colours: all one colour? Its colour then as the
 * RGB565 texture shows it, 0xAABBGGRR) */
typedef uint32_t PresentUniWord __attribute__((may_alias, aligned(4)));

static int PresentUniform(const uint16_t *ds, u32 *color)
{
    const PresentUniWord *w = (const PresentUniWord *)ds;
    u32 first = w[0] & 0x7FFF7FFFu;
    int i;
    u16 c;
    unsigned r, g, b;

    if ((first & 0x7FFFu) != (first >> 16)) {
        return 0;
    }
    for (i = 1; i < 256 * 192 / 2; i++) {
        if ((w[i] & 0x7FFF7FFFu) != first) {
            return 0;
        }
    }
    c = sToRgb565[first & 0x7FFFu];
    r = c >> 11;
    g = (c >> 5) & 63u;
    b = c & 31u;
    r = (r << 3) | (r >> 2);
    g = (g << 2) | (g >> 4);
    b = (b << 3) | (b >> 2);
    *color = r | (g << 8) | (b << 16) | 0xFF000000u;
    return 1;
}
static int sSlot3d[PRESENT_SLOTS] = {-1, -1, -1, -1};

/* (the tags of 2D pictures: their sources hashed, a word at a time) */
typedef uint32_t PresentWord __attribute__((may_alias, aligned(4)));
static u32 PresentHashWords(const void *src, int words, u32 h)
{
    const PresentWord *w = (const PresentWord *)src;
    int i;

    for (i = 0; i < words; i += 4) {
        PRESENT_HASH(h, w[i] ^ (w[i + 1] << 1));
        PRESENT_HASH(h, w[i + 2] ^ (w[i + 3] << 1));
    }
    return h | 1u;   /* (never 0, the tag of nothing) */
}
static u32 sShownKey[2][2];
static int sShownKeys[2];

/* ("presskip 0|1", a debug command) */
void Present_SetSkip(int on)
{
    sPresentSkip = on != 0;
}

/* (PresentCopy3d's last copy: the AND of its pixels, alpha in the low
 * byte, 255 when all are opaque) */
static u32 sCopy3dAll;

/* (PresentConvertOverRows's last: the OR of its pixels, 0 when nothing's in
 * front) */
static u32 sOverAny;
/* (engine A's pictures drawn, counted: sOver[0] changes only then; and the
 * count when sOver[0] was last hashed, with that hash: the 2D in front was
 * hashed every frame, 144 KB, though it changes only when drawn) */
static u32 sOverSerial, sOverHashedSerial = 0xFFFFFFFFu, sOverHash;
/* (the same for the 2D behind, sUnder[0], drawn at the same time: hashed
 * every frame, 96 KB, 1.6 ms of an Old 3DS's frame in the field; and the
 * count each slot's wider sides were made at, plus one, 0 for none: made
 * every frame, 2026-12-09) */
static u32 sUnderHashedSerial = 0xFFFFFFFFu, sUnderHash;
/* (the CPU's compose of sPixels[0] this frame from sUnder[0]: its kind, for
 * the present's tag without hashing the picture: the 2D as it is, its tag;
 * a whole fade's fill, its colour's; a fade over the 2D, the 2D's tag with
 * the fade's. Frames without the 3D layer hashed it, 96 KB, every frame,
 * 2026-12-29. sPixTagFrame: the frame it's for, else not known) */
static int sPixTagKind = -1;
static unsigned long sPixTagFrame;
/* (the lower screen the same way, when the game's thread draws engine B (no
 * helper): its drawings counted (sSubSerial); the count, master brightness
 * and 3D bit sPixels[1] was last composed with (sSubComposedSerial, plus
 * one, 0 for none): composed again only when one moved, and counted
 * (sBottomSerial), the count the lower picture was last hashed at with that
 * hash. Composed and hashed every frame, 2.7 ms of an Old 3DS's frame in
 * the field, 2026-12-09) */
static u32 sSubSerial, sSubComposedSerial, sBottomSerial, sBottomHashedSerial = 0xFFFFFFFFu, sBottomHash;
static int sSubComposedMb, sSubComposedHas3d;
static u32 sSlotSidesSerial[PRESENT_SLOTS];

/* (the 2D in front, row by row: each row's hash, of its colours and alphas,
 * for the picture last hashed (sOverHashedSerial); and for each slot the
 * rows its texture holds, with whether anything in each is in front. Only
 * the rows that differ from the slot's are converted: a whole conversion
 * was 3-4.5 ms of a frame on the field's slow frames, its sprites moving
 * on a few rows, 2026-12-03) */
static u32 sOverRows[192];
static u32 sSlotOverRows[PRESENT_SLOTS][192];
static u8 sSlotOverRowAny[PRESENT_SLOTS][192];
static u8 sSlotOverRowsValid[PRESENT_SLOTS];

static u32 PresentHashOverRows(u32 *rows, const uint16_t *over, const uint8_t *alpha)
{
    u32 t = 0x9E3779B9u;
    int y;

    for (y = 0; y < 192; y++) {
        rows[y] = PresentHashWords(alpha + y * 256, 256 / 4, PresentHashWords(over + y * 256, 256 / 2, 0x9E3779B9u + y));
        PRESENT_HASH(t, rows[y]);
    }
    return t;
}

static void PresentConvertOverRow(u32 *dst, const uint16_t *over, const uint8_t *alpha, int y, u8 *rowAny);

/* (the rows of slot's texture that differ from rows: converted; sOverAny
 * for the whole picture after) */
/* (PresentConvertOverRows: the rows to convert, and those of them the
 * conversion thread on core 1 takes, the first half: a fade's alphas change
 * every row, ~3.5 ms of the display's core a frame, 2026-12-04) */
static u8 sOverRowTodo[192];
static struct {
    u32 *dst;
    const uint16_t *over;
    const uint8_t *alpha;
    int slot, lo, hi;
} sOverJob;

static void PresentConvertOverRange(u32 *dst, const uint16_t *over, const uint8_t *alpha, int slot, int lo, int hi)
{
    int y;

    for (y = lo; y < hi; y++) {
        if (sOverRowTodo[y]) {
            PresentConvertOverRow(dst, over, alpha, y, &sSlotOverRowAny[slot][y]);
        }
    }
}

/* (both threads take the next 8 rows until none are left: core 1 is about
 * three times slower, and a fixed half kept the display thread waiting) */
static int sOverNext;

static void PresentConvertOverShare(void)
{
    for (;;) {
        int y = __atomic_fetch_add(&sOverNext, 8, __ATOMIC_ACQ_REL);

        if (y >= 192) {
            break;
        }
        PresentConvertOverRange(sOverJob.dst, sOverJob.over, sOverJob.alpha, sOverJob.slot, y, y + 8);
    }
}

static void PresentConvertOverRows(int slot, u32 *dst, const uint16_t *over, const uint8_t *alpha, const u32 *rows)
{
    u32 any = 0;
    int y, valid = sSlotOverRowsValid[slot], todo = 0, half = 0;

    for (y = 0; y < 192; y++) {
        sOverRowTodo[y] = !valid || sSlotOverRows[slot][y] != rows[y];
        todo += sOverRowTodo[y];
    }
    if (todo >= 48 && sConvThread != NULL) {
        /* (the rows shared with core 1, PresentConvertOverShare) */
        PresentConvertOverRow(NULL, NULL, NULL, -1, NULL);   /* (its table made before two threads read it) */
        sOverJob.dst = dst;
        sOverJob.over = over;
        sOverJob.alpha = alpha;
        sOverJob.slot = slot;
        __atomic_store_n(&sOverNext, 0, __ATOMIC_RELEASE);
        LightLock_Lock(&sConvUse);
        __atomic_store_n(&sConvJob, PresentConvertOverShare, __ATOMIC_RELEASE);
        LightEvent_Signal(&sConvGo);
        PresentConvertOverShare();
        half = 1;
    } else {
        PresentConvertOverRange(dst, over, alpha, slot, 0, 192);
    }
    if (half > 0) {
        LightEvent_Wait(&sConvDone);
        __atomic_store_n(&sConvJob, NULL, __ATOMIC_RELEASE);
        LightLock_Unlock(&sConvUse);
    }
    for (y = 0; y < 192; y++) {
        sSlotOverRows[slot][y] = rows[y];
        any |= sSlotOverRowAny[slot][y];
    }
    sSlotOverRowsValid[slot] = 1;
    sOverAny = any;
}

static void PresentConvertOverRow(u32 *dst, const uint16_t *over, const uint8_t *alpha, int y, u8 *rowAny)
{
    static u8 alphaByte[17];
    int i, tx;
    u32 any = 0;
    u32 *row;

    if (alphaByte[16] == 0) {
        for (i = 0; i <= 16; i++) {
            alphaByte[i] = (u8)(i * 255 / 16);
        }
    }
    if (y < 0) {
        return;   /* (the table alone) */
    }
    /* (tiled, as the pictures: the texture reads it where it is) */
    row = sPresentTiled ? TiledRow32(dst, y) : dst + y * 256;
    for (tx = 0; tx < 32; tx++, row += sPresentTiled ? 64 : 8) {
        for (i = 0; i < 8; i++) {
            int at = y * 256 + tx * 8 + i;
            uint16_t c = over[at];
            u32 w = 0;

            if (c & 0x8000) {
                int a = alpha[at] > 16 ? 16 : alpha[at];
                const uint8_t *t = sPremul[a];

                w = ((u32)t[c & 31] << 24) | ((u32)t[(c >> 5) & 31] << 16) | ((u32)t[(c >> 10) & 31] << 8) |
                    (u32)alphaByte[a];
            }
            row[sPresentTiled ? kTileX[i] : i] = w;
            any |= w;
        }
    }
    *rowAny = any != 0;
}

/* (the 3D's picture for the GPU's compose: copied, and hashed) */
static u32 PresentCopy3d(u32 *dst, const u32 *src)
{
    int i, y, tx;
    u32 h = 0x811C9DC5u;
    u32 all = 0xFFFFFFFFu;

    if (!sPresentTiled) {
        for (i = 0; i < 256 * 192; i += 2) {
            u32 a = src[i], b = src[i + 1];

            dst[i] = a;
            dst[i + 1] = b;
            all &= a & b;
            PRESENT_HASH(h, a ^ (b << 1));
        }
        sCopy3dAll = all;
        return h;
    }
    for (y = 0; y < 192; y++) {
        /* (tiled, as the pictures: the texture reads it where it is) */
        u32 *row = TiledRow32(dst, y);
        const u32 *s = src + y * 256;

        for (tx = 0; tx < 32; tx++, row += 64, s += 8) {
            for (i = 0; i < 8; i += 2) {
                u32 a = s[i], b = s[i + 1];

                row[kTileX[i]] = a;
                row[kTileX[i + 1]] = b;
                all &= a & b;
                PRESENT_HASH(h, a ^ (b << 1));
            }
        }
    }
    sCopy3dAll = all;
    return h;
}

/* (two DS colours in a word, the alpha bits left out, to two RGB565 ones:
 * sToRgb565's shuffle worked out, its 64 KB table too big for the data
 * cache: the upper picture's conversion was 2-3 ms a frame on the title,
 * 2026-12-03) */
typedef uint32_t PairWord __attribute__((may_alias, aligned(4)));   /* (two pixels read or written at once) */
static inline u32 Rgb565Pair(u32 w)
{
    return ((w & 0x001F001Fu) << 11) | ((w & 0x03E003E0u) << 1) | ((w & 0x02000200u) >> 4) | ((w >> 10) & 0x001F001Fu);
}

static void PresentConvert(u16 *dst, const uint16_t *ds)
{
    const PairWord *s2 = (const PairWord *)ds;
    int i, y, tx;

    if (!sPresentTiled) {
        PairWord *d2 = (PairWord *)dst;

        for (i = 0; i < 256 * 192 / 2; i++) {
            d2[i] = Rgb565Pair(s2[i]);
        }
        return;
    }
    for (y = 0; y < 192; y++) {
        u16 *row = TiledRow(dst, y);
        const PairWord *s = s2 + y * 128;

        /* (the tile's pairs of columns next to each other: a word each) */
        for (tx = 0; tx < 32; tx++, row += 64, s += 4) {
            *(PairWord *)(row + 0) = Rgb565Pair(s[0]);
            *(PairWord *)(row + 4) = Rgb565Pair(s[1]);
            *(PairWord *)(row + 16) = Rgb565Pair(s[2]);
            *(PairWord *)(row + 20) = Rgb565Pair(s[3]);
        }
    }
}

/* (RGB565 already: only tiled, or copied) */
static u32 PresentCopy565(u16 *dst, const u16 *src)
{
    int i, y, tx;
    u32 h = 0x811C9DC5u;

    if (!sPresentTiled) {
        memcpy(dst, src, 256 * 192 * 2);
        for (i = 0; i < 256 * 192; i += 2) {
            PRESENT_HASH(h, src[i] | ((u32)src[i + 1] << 16));
        }
        return h;
    }
    for (y = 0; y < 192; y++) {
        u16 *row = TiledRow(dst, y);
        const u16 *s = src + y * 256;

        for (tx = 0; tx < 32; tx++, row += 64, s += 8) {
            for (i = 0; i < 8; i += 2) {
                u16 a = s[i], b = s[i + 1];

                row[kTileX[i]] = a;
                row[kTileX[i + 1]] = b;
                PRESENT_HASH(h, a | ((u32)b << 16));
            }
        }
    }
    return h;
}

/* (Black 2's place name sign drawn by the GPU: NitroPort_Render2DObjSignGpu)
 * Its picture as the 2D renderer made it, its texture (tiled, premultiplied,
 * as the 2D in front's; one: made again only when the sign's content
 * changes, as it comes up), and this frame's quads. PORT_OBJSIGN_GPU=0:
 * pasted over the picture instead. */
static uint16_t sSignPic[256 * 256];
static u32 *sSignTex;
static uint32_t sSignKey, sSignTexKey;
static NitroPortSign sSignNow;
static int sSignGpuNow;
static int sObjSignWas;   /* (the last paste's: 0 none, 1 changed, 2 the same) */
static unsigned sSignTexMade, sSignGpuFrames;

static uint16_t sSignPicWas[256 * 256];
static int sSignPicWasValid;

static void SignTexMake(void)
{
    int y, x;

    for (y = 0; y < 256; y++) {
        u32 *row = TiledRow32(sSignTex, y);

        /* (only the rows that changed: the sprites' as they come on) */
        if (sSignPicWasValid && memcmp(sSignPicWas + y * 256, sSignPic + y * 256, 512) == 0) {
            continue;
        }
        memcpy(sSignPicWas + y * 256, sSignPic + y * 256, 512);

        for (x = 0; x < 256; x++) {
            uint16_t c = sSignPic[y * 256 + x];
            u32 w = 0;

            if (c & 0x8000) {
                const uint8_t *t = sPremul[16];

                w = ((u32)t[c & 31] << 24) | ((u32)t[(c >> 5) & 31] << 16) | ((u32)t[(c >> 10) & 31] << 8) | 255u;
            }
            row[(x >> 3) * 64 + kTileX[x & 7]] = w;
        }
    }
    GSPGPU_FlushDataCache(sSignTex, 256 * 256 * 4);
    sSignPicWasValid = 1;
    sSignTexMade++;
}

/* (a weather's sprites drawn by the GPU: NitroRender2DSplit.gpuObjs 2) The
 * picture's sprites and their atlas as the 2D renderer left them out, the
 * atlas's texture (tiled, premultiplied; its rows made again as they
 * change), and this frame's quads from the sprites' places in OAM.
 * PORT_OBJS_GPU=0: drawn in the picture. */
static NitroGpuObj sGpuObjBuf[NITRO_GPU_OBJ_MAX], sGpuObjPlaces[NITRO_GPU_OBJ_MAX];
static uint16_t sGpuAtlas[NITRO_GPU_OBJ_ATLAS_W * NITRO_GPU_OBJ_ATLAS_H];
static uint16_t sGpuAtlasWas[NITRO_GPU_OBJ_ATLAS_W * NITRO_GPU_OBJ_ATLAS_H];
static int sGpuAtlasWasValid;
static u32 *sObjTex;
static NitroPortSign sObjsNow, sObjSidesNow;
static int sObjsGpuNow, sObjsUnderNow;
static unsigned sObjTexRows, sObjsGpuFrames;

static void ObjTexMake(void)
{
    int y, x;
    int changed = 0;

    for (y = 0; y < NITRO_GPU_OBJ_ATLAS_H; y++) {
        const uint16_t *src = sGpuAtlas + y * NITRO_GPU_OBJ_ATLAS_W;
        u32 *row = TiledRow32(sObjTex, y);

        if (sGpuAtlasWasValid && memcmp(sGpuAtlasWas + y * NITRO_GPU_OBJ_ATLAS_W, src, NITRO_GPU_OBJ_ATLAS_W * 2) == 0) {
            continue;
        }
        memcpy(sGpuAtlasWas + y * NITRO_GPU_OBJ_ATLAS_W, src, NITRO_GPU_OBJ_ATLAS_W * 2);
        for (x = 0; x < NITRO_GPU_OBJ_ATLAS_W; x++) {
            uint16_t c = src[x];   /* (RGBA5551, red in the top bits) */
            u32 w = 0;

            if (c & 1) {
                const uint8_t *t = sPremul[16];

                w = ((u32)t[(c >> 11) & 31] << 24) | ((u32)t[(c >> 6) & 31] << 16) | ((u32)t[(c >> 1) & 31] << 8) | 255u;
            }
            row[(x >> 3) * 64 + kTileX[x & 7]] = w;
        }
        changed = 1;
        sObjTexRows++;
    }
    if (changed) {
        GSPGPU_FlushDataCache(sObjTex, 256 * 256 * 4);
    }
    sGpuAtlasWasValid = 1;
}

/* A quad into a list, cut to x0-x1 (the DS's x), its texels cut with it. */
static void ObjQuadAdd(NitroPortSign *l, int x, int y0, int y1, int w, int ax, int ay, int hflip, int vflip,
                       int r0, int r1, int h, int cx0, int cx1)
{
    int a = x > cx0 ? x : cx0, b = x + w < cx1 ? x + w : cx1;
    NitroPortSignQuad *q;

    if (a >= b || y0 >= y1 || l->n >= NITRO_PORT_SIGN_QUADS) {
        return;
    }
    q = &l->q[l->n++];
    q->x0 = (short)a;
    q->x1 = (short)b;
    q->y0 = (short)y0;
    q->y1 = (short)y1;
    q->u0 = (short)(hflip ? ax + w - (a - x) : ax + (a - x));
    q->u1 = (short)(hflip ? ax + w - (b - x) : ax + (b - x));
    q->v0 = (short)(vflip ? ay + h - r0 : ay + r0);
    q->v1 = (short)(vflip ? ay + h - r1 : ay + r1);
}

/* (each frame, engine A's sprites left out of its last picture) Their
 * quads from their places now, back to front: the lower priorities in
 * front, and of one priority the first in OAM. */
static void ObjQuadsMake(int origin)
{
    int n = NitroPort_Render2DObjPlaces(0, sGpuObjPlaces, NITRO_GPU_OBJ_MAX), pr, i, k;

    sObjsNow.n = 0;
    sObjSidesNow.n = 0;
    for (pr = 3; pr >= 0 && n > 0; pr--) {
        for (i = n - 1; i >= 0; i--) {
            const NitroGpuObj *o = &sGpuObjPlaces[i];
            int x = o->x - origin, y0 = o->y < 0 ? 0 : o->y, y1 = o->y + o->h > 192 ? 192 : o->y + o->h;

            if ((int)((o->key >> 10) & 3) != pr) {
                continue;
            }
            for (k = 0; k < sSplit[0].gpuObjCount && sGpuObjBuf[k].key != o->key; k++) {
            }
            if (k >= sSplit[0].gpuObjCount) {
                continue;   /* (not in the atlas: the picture's drawn again with it) */
            }
            ObjQuadAdd(&sObjsNow, x, y0, y1, o->w, sGpuObjBuf[k].ax, sGpuObjBuf[k].ay, o->hflip, o->vflip,
                       y0 - o->y, y1 - o->y, o->h, 0, 256);
            if (origin > 0) {
                ObjQuadAdd(&sObjSidesNow, x, y0, y1, o->w, sGpuObjBuf[k].ax, sGpuObjBuf[k].ay, o->hflip, o->vflip,
                           y0 - o->y, y1 - o->y, o->h, -32, 0);
                ObjQuadAdd(&sObjSidesNow, x, y0, y1, o->w, sGpuObjBuf[k].ax, sGpuObjBuf[k].ay, o->hflip, o->vflip,
                           y0 - o->y, y1 - o->y, o->h, 256, 288);
            }
        }
    }
    sObjsNow.tex = sObjsNow.n ? sObjTex : NULL;
    sObjSidesNow.tex = sObjSidesNow.n ? sObjTex : NULL;
}

/* (the display thread) What PresentQueue's next upper picture is composed
 * from, when the GPU composes it (set just before the call). */
typedef struct PresentComposeIn {
    const u32 *raw3d[2];
    const u32 *src3d[2];
    const uint16_t *over;
    const uint8_t *overAlpha;
    int scroll3d, mbMode, mbFactor;
    int tint3d, evy;   /* (BLDCNT's brightening (2) or darkening (3) of the 3D, by EVY) */
    int scroll3dLines;   /* (the 3D's scroll line by line: scroll3dLine) */
    short scroll3dLine[192];
    int mid;   /* (the 3D an in-between scene's) */
    NitroPortSign sign;   /* (the place name sign drawn by the GPU; n 0 none) */
    NitroPortSign objs, objSides;   /* (a weather's sprites drawn by the GPU) */
    int objsUnder;
} PresentComposeIn;
static const PresentComposeIn *sPresentComposeNext;
static PresentComposeIn sComposeIn;
static int sComposeInReady;   /* (this frame's upper picture is the GPU's to compose) */

/* (the display thread) The screens' pictures to the GPU: through the queue
 * (fifo: sPresentFifo, its room waited for first), or straight to it. */
static void PresentQueueTo(const uint16_t *topLeft, const uint16_t *topRight, const uint16_t *bottom,
                           const u16 *bottom565, int fifo)
{
    int slot;

    if (fifo) {
        NITRO_WHERE(4, "display: waits for room in the present queue");
        for (;;) {
            int full;

            LightLock_Lock(&sPresentLock);
            full = sPresentFifoN >= PRESENT_FIFO;
            LightLock_Unlock(&sPresentLock);
            if (!full || __atomic_load_n(&sExiting, __ATOMIC_SEQ_CST)) {
                break;
            }
            LightEvent_WaitTimeout(&sPresentRoom, 50000000LL);
        }
        NITRO_WHERE(4, "display: present");
    }
    LightLock_Lock(&sPresentLock);
    for (slot = 0; slot < PRESENT_SLOTS; slot++) {
        int q, queued = 0;

        for (q = 0; q < sPresentFifoN; q++) {
            queued |= sPresentFifo[q] == slot;
        }
        if (slot != sPresentWaiting && slot != sPresentBusy && slot != sPresentLast && !queued) {
            break;
        }
    }
    LightLock_Unlock(&sPresentLock);
#if PORT_DEBUG
    PROBE_BEGIN(12);
#endif
    {
        u32 t;

        if (topLeft == sUnder[0] && sUnderHashedSerial == sOverSerial) {
            t = sUnderHash;   /* (engine A not drawn since it was hashed) */
        } else if (topLeft == sPixels[0] && sPixTagFrame == sFrame && sPixTagKind >= 0 && sPixTagKind <= 2) {
            extern int NitroPort_ComposeLastMode, NitroPort_ComposeLastFactor;
            extern unsigned NitroPort_ComposeLastColor;

            if (sPixTagKind == 1) {
                t = ((0x46494C4Cu ^ NitroPort_ComposeLastColor) * 16777619u) | 1u;
            } else {
                u32 u;

                if (sUnderHashedSerial == sOverSerial) {
                    u = sUnderHash;
                } else {
                    u = PresentHashWords(sUnder[0], 256 * 192 / 2, 0x811C9DC5u);
                    sUnderHashedSerial = sOverSerial;
                    sUnderHash = u;
                }
                t = sPixTagKind == 0 ? u
                                     : ((u ^ (0x9E3779B1u * (u32)(NitroPort_ComposeLastMode * 32 +
                                                                 NitroPort_ComposeLastFactor + 1))) * 16777619u) | 1u;
            }
            sPresentTagged++;
        } else {
            t = PresentHashWords(topLeft, 256 * 192 / 2, 0x811C9DC5u);
            sUnderHashedSerial = topLeft == sUnder[0] ? sOverSerial : 0xFFFFFFFFu;
            sUnderHash = t;
        }
        if (sSlotTag[slot][TAG_TOP] != t) {
            PresentConvert(sPresentPics[slot][0], topLeft);
            sSlotUnderUniform[slot] = PresentUniform(topLeft, &sSlotUnderColor[slot]);
            sSlotTag[slot][TAG_TOP] = t;
        } else {
            sPresentReused[TAG_TOP]++;
        }
        sPresentKey[slot][0] = t;
    }
    if (topRight != NULL) {
        u32 t = PresentHashWords(topRight, 256 * 192 / 2, 0x01000193u);

        if (sSlotTag[slot][TAG_TOPR] != t) {
            PresentConvert(sPresentPics[slot][1], topRight);
            sSlotTag[slot][TAG_TOPR] = t;
        } else {
            sPresentReused[TAG_TOPR]++;
        }
        PRESENT_HASH(sPresentKey[slot][0], t + 1);
    }
#if PORT_DEBUG
    PROBE_END(12, "q-top");
#endif
    sPresentKey[slot][1] = 0;
#if PORT_DEBUG
    PROBE_BEGIN(13);
#endif
    if (bottom565 != NULL || bottom != NULL) {
        /* (converted on the helper already, or the DS's colours) */
        u32 t;

        if (bottom565 == NULL && bottom == sPixels[1] && sSubThread == NULL && sBottomHashedSerial == sBottomSerial) {
            t = sBottomHash;   /* (not composed again since it was hashed) */
        } else if (bottom565 != NULL && bottom565 == sHelperB565 && sHelperB565Done &&
                   sHelperB565HashedSerial == sHelperB565Serial) {
            t = sHelperB565Hash;   /* (the helper's, not made again since) */
        } else {
            t = PresentHashWords(bottom565 != NULL ? (const void *)bottom565 : (const void *)bottom, 256 * 192 / 2,
                                 bottom565 != NULL ? 0x2545F491u : 0x811C9DC5u);
            sBottomHashedSerial = bottom565 == NULL && bottom == sPixels[1] && sSubThread == NULL ? sBottomSerial
                                                                                                   : 0xFFFFFFFFu;
            sBottomHash = t;
            if (bottom565 != NULL && bottom565 == sHelperB565 && sHelperB565Done) {
                sHelperB565HashedSerial = sHelperB565Serial;
                sHelperB565Hash = t;
            }
        }

        if (sSlotTag[slot][TAG_BOTTOM] != t) {
            if (bottom565 != NULL) {
                (void)PresentCopy565(sPresentPics[slot][2], bottom565);
            } else {
                PresentConvert(sPresentPics[slot][2], bottom);
            }
            sSlotTag[slot][TAG_BOTTOM] = t;
        } else {
            sPresentReused[TAG_BOTTOM]++;
        }
        sPresentKey[slot][1] = t;
    }
#if PORT_DEBUG
    PROBE_END(13, "q-bottom");
    PROBE_BEGIN(14);
#endif
    sPresentHasBottom[slot] = bottom != NULL;
    sPresentStereo[slot] = topRight != NULL;
    sPresentComposed[slot] = 0;
    sSlot3d[slot] = -1;
    if (sPresentComposeNext != NULL) {
        /* (the upper screen to compose: topLeft is the 2D behind the 3D) */
        const PresentComposeIn *in = sPresentComposeNext;
        NitroPortPresentCompose *c = &sPresentCompose[slot];
        u32 t = NitroPort_Gx3dRawCurGeneration() * 8u + (in->mid ? 4u : 0u) + (in->raw3d[1] != NULL ? 2u : 0u) + 1u;
        int k, b;

        c->raw3d[0] = c->raw3d[1] = NULL;
        c->src3d[0] = in->src3d[0];
        c->src3d[1] = in->src3d[1];
        c->opaque3d = 0;
        c->underUniform = sSlotUnderUniform[slot];
        c->underColor = sSlotUnderColor[slot];
        sSlot3d[slot] = -1;
        c->ring3d = 0;
        if (in->raw3d[0] != NULL && NitroPort_Gx3dRawCurUnread()) {
            /* (not read back: the GPU composes from its own copy, the
             * ring's texture; the picture known by its generation) */
            c->ring3d = 1;
            PRESENT_HASH(sPresentKey[slot][0], t * 2654435761u + 7u);
        } else if (in->raw3d[0] != NULL) {
            for (b = 0; b < PRESENT_SLOTS && sBuf3dTag[b] != t; b++) {
            }
            if (b < PRESENT_SLOTS) {
                sPresentReused[TAG_3D]++;
            } else {
                /* (a copy no other slot uses: those waiting, being drawn
                 * and on the screen keep theirs) */
                int used[PRESENT_SLOTS] = {0}, s2;

                LightLock_Lock(&sPresentLock);
                for (s2 = 0; s2 < PRESENT_SLOTS; s2++) {
                    int q, queued = 0;

                    for (q = 0; q < sPresentFifoN; q++) {
                        queued |= sPresentFifo[q] == s2;
                    }
                    if ((s2 == sPresentWaiting || s2 == sPresentBusy || s2 == sPresentLast || queued) &&
                        sSlot3d[s2] >= 0) {
                        used[sSlot3d[s2]] = 1;
                    }
                }
                LightLock_Unlock(&sPresentLock);
                for (b = 0; b < PRESENT_SLOTS && used[b]; b++) {
                }
                sBuf3dKey[b] = 0x811C9DC5u;
                sBuf3dOpaque[b] = 1;
                for (k = 0; k < 2; k++) {
                    if (in->raw3d[k] != NULL) {
                        PRESENT_HASH(sBuf3dKey[b], PresentCopy3d(sPresentRaw[b][k], in->raw3d[k]) + 2u + (u32)k);
                        sBuf3dOpaque[b] &= (sCopy3dAll & 255u) == 255u;
                    }
                }
                sBuf3dTag[b] = t;
            }
            sSlot3d[slot] = b;
            for (k = 0; k < 2; k++) {
                if (in->raw3d[k] != NULL) {
                    c->raw3d[k] = sPresentRaw[b][k];
                }
            }
            PRESENT_HASH(sPresentKey[slot][0], sBuf3dKey[b]);
            c->opaque3d = sBuf3dOpaque[b];
        }
#if PORT_DEBUG
        PROBE_END(14, "q-3d");
        PROBE_BEGIN(15);
#endif
        c->over = NULL;
        if (in->over != NULL) {
            u32 t;

            if (in->over == sOver[0] && sOverHashedSerial == sOverSerial) {
                t = sOverHash;   /* (engine A not drawn since it was hashed) */
            } else {
                t = PresentHashOverRows(sOverRows, in->over, in->overAlpha);
                sOverHashedSerial = in->over == sOver[0] ? sOverSerial : 0xFFFFFFFFu;
                sOverHash = t;
            }
            if (sSlotTag[slot][TAG_OVER] != t) {
                PresentConvertOverRows(slot, sPresentOver[slot], in->over, in->overAlpha, sOverRows);
                sSlotOverEmpty[slot] = sOverAny == 0;
                sSlotTag[slot][TAG_OVER] = t;
            } else {
                sPresentReused[TAG_OVER]++;
            }
            PRESENT_HASH(sPresentKey[slot][0], t + 4);
            /* (nothing in front: no pass for it) */
            c->over = sSlotOverEmpty[slot] ? NULL : sPresentOver[slot];
        }
        c->objs = in->objs;
        c->objSides = in->objSides;
        c->objsUnder = in->objsUnder;
        {
            const NitroPortSign *l[2] = { &c->objs, &c->objSides };
            int li, qn;

            for (li = 0; li < 2; li++) {
                for (qn = 0; qn < l[li]->n; qn++) {
                    const short *g = &l[li]->q[qn].x0;

                    PRESENT_HASH(sPresentKey[slot][0], (u32)(u16)g[0] | (u32)(u16)g[1] << 16);
                    PRESENT_HASH(sPresentKey[slot][0], (u32)(u16)g[2] | (u32)(u16)g[3] << 16);
                    PRESENT_HASH(sPresentKey[slot][0], (u32)(u16)g[4] | (u32)(u16)g[5] << 16);
                    PRESENT_HASH(sPresentKey[slot][0], (u32)(u16)g[6] | (u32)(u16)g[7] << 16);
                }
            }
            PRESENT_HASH(sPresentKey[slot][0], sObjTexRows * 3u + (u32)c->objsUnder + 13u);
        }
        c->sign = in->sign;
        if (c->sign.n > 0) {
            int qn;

            PRESENT_HASH(sPresentKey[slot][0], sSignTexKey + 11u);
            for (qn = 0; qn < c->sign.n; qn++) {
                const short *g = &c->sign.q[qn].x0;

                PRESENT_HASH(sPresentKey[slot][0], (u32)(u16)g[0] | (u32)(u16)g[1] << 16);
                PRESENT_HASH(sPresentKey[slot][0], (u32)(u16)g[2] | (u32)(u16)g[3] << 16);
                PRESENT_HASH(sPresentKey[slot][0], (u32)(u16)g[4] | (u32)(u16)g[5] << 16);
                PRESENT_HASH(sPresentKey[slot][0], (u32)(u16)g[6] | (u32)(u16)g[7] << 16);
            }
        }
        c->scroll3d = in->scroll3d;
        c->scroll3dLines = in->scroll3dLines;
        if (in->scroll3dLines) {
            int ln;

            memcpy(c->scroll3dLine, in->scroll3dLine, sizeof(c->scroll3dLine));
            for (ln = 0; ln < 192; ln++) {
                PRESENT_HASH(sPresentKey[slot][0], (u32)in->scroll3dLine[ln] * 7u + (u32)ln);
            }
        }
        c->mbMode = in->mbMode;
        c->mbFactor = in->mbFactor;
        c->tint3d = in->tint3d;
        c->evy = in->evy;
        PRESENT_HASH(sPresentKey[slot][0], (u32)in->tint3d * 131u + (u32)in->evy + 9u);
        PRESENT_HASH(sPresentKey[slot][0], (u32)in->scroll3d * 977u + (u32)in->mbMode * 31u + (u32)in->mbFactor + 5u);
        c->tiled = sPresentTiled;
        c->sides = NULL;
        if (sWideCanvasNow && sPresentSides[slot] != NULL && sPresentTiled) {
            /* (made again only when engine A was drawn since) */
            if (sSlotSidesSerial[slot] != sOverSerial + 1u) {
                PresentSides(sPresentSides[slot]);
                sSlotSidesSerial[slot] = sOverSerial + 1u;
            }
            c->sides = sPresentSides[slot];
        }
#if PORT_DEBUG
        PROBE_END(15, "q-over");
#endif
        sPresentComposed[slot] = 1;
        sPresentStereo[slot] = 0;
        sPresentComposeNext = NULL;
    }
    sPresentStretch[slot] = sCaptureStretchFrame || (!sWideCanvasNow && NitroPort_FieldEffectStretched());
    LightLock_Lock(&sPresentLock);
    sPresentsQueued++;
    if (fifo) {
        sPresentFifo[sPresentFifoN++] = slot;   /* (the pacer's to hand on, oldest first) */
        LightLock_Unlock(&sPresentLock);
        sPresentFifoFrame = 1;
        return;
    }
    if (sPresentWaiting >= 0) {
        sPresentsDropped++;
    }
    sPresentWaiting = slot;
    LightLock_Unlock(&sPresentLock);
    LightEvent_Signal(&sGpuGo);
}

static void PresentQueue(const uint16_t *topLeft, const uint16_t *topRight, const uint16_t *bottom,
                         const u16 *bottom565)
{
    /* (both screens the GPU's: the queue; a screen blitted here goes on
     * its own, and the other must keep step with it) */
    /* (not with the 3D slider up: each scene takes two of the 3D ring's four
     * textures then, and two pictures queued outlived theirs, the eyes from
     * two scenes in ~23% of the stereo presents, the screen shaking; the user,
     * 2026-12-04. Those queued dropped as it goes up.) */
    int fifo = sPresentFifoOn && sPresentBottomGpu && !(sJobStrength > 0.0f);

    if (!fifo && sPresentFifoN > 0) {
        LightLock_Lock(&sPresentLock);
        sPresentFifoN = 0;
        LightLock_Unlock(&sPresentLock);
        LightEvent_Signal(&sPresentRoom);
    }
    PresentQueueTo(topLeft, topRight, bottom, bottom565, fifo);
}

/* (settings.txt's fps_counter) The pictures a second for the counter
 * (port_osd.c): the new ones handed to the screens, counted over each
 * second, told each V-blank (pictures 0 too: a freeze shows as it goes on). */
static void FpsTick(int pictures)
{
    static u64 t0;
    static u32 n;
    u64 now = svcGetSystemTick();

    if (PortOsd_Fps() < 0) {
        return;
    }
    n += (u32)pictures;
    if (t0 == 0) {
        t0 = now;
        n = 0;
    } else if (now - t0 >= SYSCLOCK_ARM11) {
        PortOsd_SetFps((int)(((u64)n * SYSCLOCK_ARM11 + (now - t0) / 2) / (now - t0)));
        t0 = now;
        n = 0;
    }
}

/* The pacer: each V-blank, the queue's oldest picture handed to the GPU's
 * thread, if it has taken the one before. (Handing one ahead, the swaps
 * paced by port_gx3d_pica.c's swap thread, was worse on the console, 73
 * repeats a run against 14, and its count of pictures applied missed the
 * screens the present leaves out as unchanged: 2026-12-04.) sScreenRepeats:
 * V-blanks with nothing handed (the queue empty, or sScreenGpuLate: the
 * GPU's thread hadn't taken the last). */
/* Whether the game runs as on an Old 3DS: on one (APT_CheckNew3DS), or on a
 * New 3DS with PORT_O3DS=1 (debug builds), to see how it would: the CPU at
 * 268 MHz without the L2 cache (no osSetSpeedupEnable) and no threads on
 * cores 2 and 3, which only the New 3DS has (Port_ThreadCreate). The GPU,
 * VRAM and the 64 MB memory layout are the same on both. */
int NitroPort_O3dsMode(void);
static int O3dsMode(void)
{
    return NitroPort_O3dsMode();
}
int NitroPort_O3dsMode(void)
{
    static int sMode = -1;

    if (sMode < 0) {
        const char *v = getenv("PORT_O3DS");
        bool isNew = false;

        sMode = R_FAILED(APT_CheckNew3DS(&isNew)) || !isNew || (v != NULL && atoi(v) != 0);
    }
    return sMode;
}

#undef threadCreate
Thread Port_ThreadCreate(ThreadFunc entry, void *arg, size_t stack, int prio, int core, bool detached)
{
    static int sNoHigh = -1;

    if (sNoHigh < 0) {
        const char *v = getenv("PORT_NO_HIGH_CORES");

        sNoHigh = v != NULL && atoi(v) != 0;
    }
    /* As an Old 3DS, a thread asked for core 2 or 3 isn't made, as on a
     * real one, whose kernel refuses those cores: every caller then does
     * that work on its own thread (the display, the pacer, the geometry).
     * Moved to core 0 instead, they ran slower, 10.7 fps in the field
     * against 14.9 (2026-12-09): the display thread's picture copy took
     * 12 to 25 ms a frame there, sharing core 0 with the game, against
     * 5 ms done inline. */
    if (core >= 2 && O3dsMode()) {
        return NULL;
    }
    if (sNoHigh && core >= 2) {
        core = 0;
    }
    return threadCreate(entry, arg, stack, prio, core, detached);
}
#define threadCreate(entry, arg, stack, prio, core, detached) Port_ThreadCreate(entry, arg, stack, prio, core, detached)

/* Whether the port asks for a share of core 1, the system's core
 * (APT_SetAppCpuTimeLimit) for its helpers (engine B's 2D, the 3D image's
 * conversion, the sound): no, unless PORT_CORE1=1 in env.txt. With them
 * there, Rosalina's menu (L+Down+Select) froze the whole console when it
 * paused or resumed the program, and the game ran slower, 47 frames a
 * second against 59 with the C-Gear's screen and 3D on (2026-12-05): the
 * system's share of that core holds them up more than they help. */
static int Core1Allowed(void)
{
    const char *v = getenv("PORT_CORE1");

    /* (as an Old 3DS on unless PORT_CORE1=0: its only other core, 80% of
     * it the program's; 8 to 11 fps in the field with it, 2026-12-09) */
    if (v == NULL) {
        return O3dsMode();
    }
    return atoi(v) != 0;
}

static void PacerThreadMain(void *arg)
{
    (void)arg;
    NitroPort_CrashHandlerHere();
    while (!__atomic_load_n(&sExiting, __ATOMIC_SEQ_CST)) {
        int handed = 0, empty;

        gspWaitForVBlank();
        {
            /* (a V-blank long after the last: the program was paused, by
             * Rosalina's menu or the HOME Menu; logged, for what follows) */
            static u64 sLastVBlank;
            u64 now = svcGetSystemTick();

            if (sLastVBlank != 0 && now - sLastVBlank > SYSCLOCK_ARM11 / 4) {
                NitroPort_Log("[pacer] resumed: no V-blank for %lu ms",
                              (unsigned long)((now - sLastVBlank) / (SYSCLOCK_ARM11 / 1000)));
            }
            sLastVBlank = now;
        }
        LightLock_Lock(&sPresentLock);
        empty = sPresentFifoN == 0;
        if (!empty && sPresentWaiting < 0) {
            int q;

            sPresentWaiting = sPresentFifo[0];
            for (q = 1; q < sPresentFifoN; q++) {
                sPresentFifo[q - 1] = sPresentFifo[q];
            }
            sPresentFifoN--;
            handed = 1;
            sPresentHandedAt = svcGetSystemTick();
        }
        LightLock_Unlock(&sPresentLock);
        FpsTick(handed);
        if (handed) {
            sScreenShown++;
            LightEvent_Signal(&sPresentRoom);
            LightEvent_Signal(&sGpuGo);
        } else if (sScreenShown != 0) {
            sScreenRepeats++;   /* (nothing new for this V-blank: a picture shown twice) */
            if (!empty) {
                sScreenGpuLate++;   /* (one was there: the GPU's thread hadn't taken the last yet) */
#if PORT_DEBUG
                if (sScreenGpuLate <= 30) {
                    NitroPort_Log("[pacer] the GPU's thread late: the picture handed %lu us ago not taken; it: %s",
                                  (unsigned long)((svcGetSystemTick() - sPresentHandedAt) / (SYSCLOCK_ARM11 / 1000000)),
                                  NitroPort_Where[3] != NULL ? NitroPort_Where[3] : "?");
                }
#endif
            }
        }
    }
}

/* (the 3D's thread, port_gx3d_pica.c's ring of 2x textures) Whether the
 * 3D image is one the present waiting, or the frame being composed, is
 * made from: its texture not drawn over by a newer scene yet. */
int NitroPort_PresentNeeds3d(const u32 *image)
{
    int slot, needs = 0;

    if (image == NULL) {
        return 0;
    }
    LightLock_Lock(&sPresentLock);
    {
        int k;

        for (k = 0; k <= sPresentFifoN; k++) {
            slot = k == 0 ? sPresentWaiting : sPresentFifo[k - 1];
            if (slot >= 0 && sPresentComposed[slot] &&
                (sPresentCompose[slot].src3d[0] == image || sPresentCompose[slot].src3d[1] == image)) {
                needs = 1;
            }
        }
    }
    LightLock_Unlock(&sPresentLock);
    if (sComposeIn.src3d[0] == image || sComposeIn.src3d[1] == image) {
        needs = 1;
    }
    return needs;
}

/* (the 3D's thread) The pictures waiting, if any, put on the screens. */
static void PresentRun(void)
{
    int slot;

    LightLock_Lock(&sPresentLock);
    slot = sPresentWaiting;
    sPresentWaiting = -1;
    sPresentBusy = slot;
    LightLock_Unlock(&sPresentLock);
    if (slot < 0) {
        return;
    }
    {
        /* (each screen left as it is when its picture is the one both its
         * framebuffers have: the same twice running) */
        int show[2], e;
        u32 key[2];

        key[0] = sPresentKey[slot][0] ^ (sPresentStereo[slot] ? 0x5151u : 0u) ^ (sPresentComposed[slot] ? 0xA0A0u : 0u) ^
                 (u32)(PortOsd_Fps() + 1) * 0x9E3779B1u;   /* (the counter changed: the upper screen shown again) */
        key[0] ^= (u32)sPresentStretch[slot] * 0x51ED27u;
        key[1] = sPresentKey[slot][1] ^ (LowerMenu_On() ? LowerMenu_Serial() * 0x9E3779B1u + 1u : 0u);
        show[1] = sPresentHasBottom[slot];
        show[0] = 1;
        for (e = 0; e < 2; e++) {
            if (!show[e]) {
                continue;
            }
            if (sPresentSkip && sShownKeys[e] >= 2 && sShownKey[e][0] == key[e] && sShownKey[e][1] == key[e]) {
                show[e] = 0;
                sPresentScreensSkipped[e]++;
                continue;
            }
            sShownKey[e][1] = sShownKey[e][0];
            sShownKey[e][0] = key[e];
            if (sShownKeys[e] < 2) {
                sShownKeys[e]++;
            }
        }
        /* the DS's 256 x 192 at 1.25 times: in the middle of the upper 400
         * x 240, over all of the lower 320 x 240 */
        if (!show[0] && !show[1]) {
            sPresentsSkippedBoth++;   /* (the same as on the screens: as good as shown, for the pacer) */
        }
        if (show[0] || show[1]) {
            NITRO_WHERE(3, "gpu thread: presenting (NitroPort_PicaPresent)");
            NitroPort_PicaPresent(show[0] ? sPresentPics[slot][0] : NULL,
                                  show[0] && sPresentStereo[slot] ? sPresentPics[slot][1] : NULL,
                                  show[1] ? sPresentPics[slot][2] : NULL,
                                  /* (stretched: the DS's 256 columns, which hold the wider
                                   * view's 336, at that view's 420 pixels) */
                                  sPresentStretch[slot] ? -10.0f : 40.0f, 0.0f,
                                  sPresentStretch[slot] ? 420.0f : 320.0f, 240.0f,
                                  show[0] && sPresentComposed[slot] ? &sPresentCompose[slot] : NULL);
        }
    }
    LightLock_Lock(&sPresentLock);
    /* (this present's frame began once the one before was drawn: only
     * this slot may still be read) */
    sPresentLast = slot;
    sPresentBusy = -1;
    sPresentsDone++;
    LightLock_Unlock(&sPresentLock);
}

/* The display's pace: at most a frame a V-blank. A frame done before the
 * next V-blank waits for it; one done after it (a V-blank went by while it
 * was drawn) goes straight on to the next, instead of waiting for the one
 * after that, a whole frame lost for being a little late: with ~13 ms a
 * frame of work, varying, about half the frames took two V-blanks.
 * "vbpace 0" (a debug command): every frame waits for the next. */
static int sVbPace = 1;
static u64 sVbLast;

void Display_SetVbPace(int on)
{
    sVbPace = on != 0;
}

static void DisplayPace(void)
{
    /* (the screens' refresh, 59.83 Hz) */
    const u64 period = SYSCLOCK_ARM11 * 100ull / 5983ull;
    u64 now = svcGetSystemTick();

    if (sVbPace && sVbLast != 0 && now - sVbLast >= period + period / 64) {
        /* (late: the V-blanks since, as if waited for) */
        sVbLast += (now - sVbLast) / period * period;
        return;
    }
    gspWaitForVBlank();
    sVbLast = svcGetSystemTick();
}

/* (an experiment, off) The 3D image taken for the GPU's compose
 * (NitroPort_Gx3dTakeRaw: its copy and outlines, 3-5 ms a frame) on a
 * thread on core 0 while the display thread draws engine A's 2D: started
 * as the frame begins (RawPrepStart), waited for before the frame's 3D is
 * looked at (RawPrepWait). */
static Thread sRawThread;
static LightEvent sRawGo, sRawDone;
static int sRawResult, sRawStarted, sRawTaken;
/* (off: core 0 has the GPU's thread, the slider-up limit; with this on
 * it, 35 -> 28.6 fps on the screen, slider up, and 59 -> 53.5 down; "rawthread
 * 1" turns it on) */
static volatile int sRawThreadOn = 0;

void Display_SetRawThread(int on)
{
    sRawThreadOn = on != 0;
}

static void RawThreadMain(void *arg)
{
    (void)arg;
    NitroPort_CrashHandlerHere();
    for (;;) {
        LightEvent_Wait(&sRawGo);
        sRawResult = NitroPort_Gx3dTakeRaw();
        LightEvent_Signal(&sRawDone);
    }
}

static void StartRawThread(s32 priority)
{
    LightEvent_Init(&sRawGo, RESET_ONESHOT);
    LightEvent_Init(&sRawDone, RESET_ONESHOT);
    sRawThread = threadCreate(RawThreadMain, NULL, 32 * 1024, priority + 2, 0, false);
    NitroPort_Log("[display] the 3D image taken for the GPU's compose %s",
                  sRawThread != NULL ? "on core 0" : "on the display thread");
}

static void RawPrepWait(void);

static void RawPrepStart(void)
{
    /* (a frame that ended before its wait: that one's waited for first) */
    RawPrepWait();
    sRawTaken = 0;
    if (sRawThread != NULL && sRawThreadOn && !NitroPort_Gx3dInterpolation()) {
        sRawStarted = 1;
        LightEvent_Signal(&sRawGo);
    }
}

static void RawPrepWait(void)
{
    if (sRawStarted) {
#if PORT_DEBUG
        PROBE_BEGIN(17);
#endif
        LightEvent_Wait(&sRawDone);
#if PORT_DEBUG
        PROBE_END(17, "rawwait");
#endif
        sRawStarted = 0;
        sRawTaken = 1;
    }
}

/* (NitroPort_Gx3dTakeRaw, timed: the copy and the raw outlines; or what the
 * thread got this frame) */
static int DisplayTakeRaw(void)
{
    int r;

    if (sRawTaken) {
        sRawTaken = 0;
        return sRawResult;
    }
#if PORT_DEBUG
    PROBE_BEGIN(16);
#endif
    r = NitroPort_Gx3dTakeRaw();
#if PORT_DEBUG
    PROBE_END(16, "takeraw");
#endif
    return r;
}

#if PORT_DEBUG
/* (PORT_SNAP_GF: the game frame to take a snapshot of, set by the game's
 * thread, taken by the display's) */
static volatile u32 sSnapGameFrame;

static void SnapIfAsked(void)
{
    extern volatile int NitroPort_Render2DWantSnap;
    extern int Snap_Write(const char *path);

    if (NitroPort_Render2DWantSnap == 1) {
        NitroPort_Render2DWantSnap = 2;
        NitroPort_Log("[debug] fade snapshot (PORT_SNAP_FADE)");
        (void)Snap_Write("sdmc:/3ds/Black-And-White-2-3DS/snapshot-fade.bin");
    }
    /* (PORT_SNAP_GF=N,N,...: at those game frames of a replay,
     * snapshot-gf<N>.bin, which GET /snapshot-gf<N>.bin fetches) */
    {
        u32 want = __atomic_exchange_n(&sSnapGameFrame, 0u, __ATOMIC_ACQ_REL);

        if (want != 0) {
            char path[96];

            snprintf(path, sizeof(path), "sdmc:/3ds/Black-And-White-2-3DS/snapshot-gf%lu.bin", (unsigned long)want);
            NitroPort_Log("[debug] snapshot at game frame %lu (PORT_SNAP_GF)", (unsigned long)want);
            (void)Snap_Write(path);
        }
    }
}
#endif

/* (the screen's V-blanks, for port_gx3d_image.c's cap and its [shown]
 * line: the game's own V-blanks are its frames) */
static uint32_t ScreenVBlanks(void)
{
    extern u32 C3D_FrameCounter(int id);

    return C3D_FrameCounter(0);
}

static void DisplayFrame(u64 perfT0)
{
    int aOnTop;
#if PORT_DEBUG
    u64 perfT2 = 0, perfT2b = 0, perfT2c = 0, perfT2d = 0, perfT3 = 0, perfT4 = 0;
#else
    (void)perfT0;
#endif

    RawPrepStart();
    NITRO_WHERE(0, "game: frame hook: the display: the 2D (both engines)");
    /* The DS's two pictures, from the display state as the game left it
     * for this frame: each engine in two layers (what is behind the 3D and
     * what is in front), then the 3D between them. */
    {
        int e;

        for (e = 0; e < 2; e++) {
            /* (the layers' buffers, kept by the call: a picture that didn't
             * change is left as it was) */
            sSplit[e].over = sOver[e];
            sSplit[e].overAlpha = sOverAlpha[e];
        }
        /* (engine B on the helper on core 1, beside engine A here: the
         * renderer keeps each engine's working memory apart) */
        if (sSubThread != NULL) {
            /* (with the GPU presenting the screens, the helper blits
             * nothing: it draws engine B, which the display thread
             * composes) */
            sHelperBlit = !(sJobStrength > 0.0f) && (!sPresentGpu || (!sPresentBottomGpu && sJobAOnTop));
            sHelperCompose = sPresentGpu && sPresentBottomGpu;
            sHelperAOnTop = sJobAOnTop;
            if (SubPlace()) {
                __atomic_store_n(&sSubJob, SUB_DISPLAY, __ATOMIC_RELEASE);
            } else {
                __atomic_store_n(&sSubJob, SUB_POSTED, __ATOMIC_RELEASE);
                LightEvent_Signal(&sSubGo);
            }
        }
#if PORT_DEBUG
        PROBE_BEGIN(3);
#endif
        /* (no display thread, an Old 3DS: engine A drawn from a copy of
         * its state taken now, as the display thread's is, rather than
         * from the live registers: only from a copy can a picture whose
         * sprites alone moved be drawn on their lines alone. Live, Floccesy
         * Town's few drifting sprites had all of it drawn again every other
         * frame, 27 ms each, the town at 25 frames a second, 2026-12-11.
         * PORT_MAIN2D_SNAPSHOT=0, debug builds: live.) */
        static int sMainSnap = -1;
        static int sWideCopiedAll;   /* (the wide canvas's last picture copied whole into sUnder[0] etc.) */
        int mainDue;

        if (sMainSnap < 0) {
            sMainSnap = sDisplayThread == NULL;
#if PORT_DEBUG
            if (getenv("PORT_MAIN2D_SNAPSHOT") != NULL) {
                sMainSnap = sMainSnap && atoi(getenv("PORT_MAIN2D_SNAPSHOT")) != 0;
            }
#endif
            sSplit[0].snapshot = sMainSnap;
            NitroPort_Log("[display] engine A drawn from %s", sMainSnap ? "a copy of its state" : "the live registers");
        }
        mainDue = MainRedrawDue();
        {
            /* (Black 2's place name sign left out of engine A's picture and
             * pasted over it after each draw, here: port_render2d.c, "the
             * place name sign, BW2's". Only from a copy of the state, on
             * the DS's canvas. PORT_OBJSIGN=0: drawn in the picture.) */
            static int sObjSignOn = -1;

            if (sObjSignOn < 0) {
                const char *v = getenv("PORT_OBJSIGN");

                sObjSignOn = v == NULL || atoi(v) != 0;
                NitroPort_Log("[display] the place name sign %s", sObjSignOn ? "pasted over engine A's picture"
                                                                          : "drawn in engine A's picture");
            }
            NitroPort_Render2DObjSigns(sObjSignOn && sMainSnap && sSplit[0].top == 0);
        }
        {
            /* (a weather's sprites drawn by the GPU: left out of the picture
             * while one's up, where the GPU composes the upper screen) */
            static int sObjsGpuOn = -1;
            extern int NitroPort_WeatherSprites(void);
            int want;

            if (sObjsGpuOn < 0) {
                const char *v = getenv("PORT_OBJS_GPU");

                sObjsGpuOn = v == NULL || atoi(v) != 0;
            }
            want = sObjsGpuOn && sMainSnap && sSplit[0].top == 0 && sPresentTiled && sGpuCompose &&
                   NitroPort_PicaPresentCanCompose() && NitroPort_WeatherSprites();
            if (want && sObjTex == NULL) {
                sObjTex = linearAlloc(256 * 256 * 4);
                if (sObjTex != NULL) {
                    memset(sObjTex, 0, 256 * 256 * 4);
                }
            }
            want = want && sObjTex != NULL;
            sSplit[0].gpuObjs = want ? 2 : 0;
            sSplit[0].gpuObj = want ? sGpuObjBuf : NULL;
            sSplit[0].gpuObjAtlas = want ? sGpuAtlas : NULL;
        }
        if (mainDue && sMainSnap) {
            NitroPort_Render2DTakeState(0);
        }
        int objSignKept = 0;   /* (the sign's picture not taken off before the draw: the wider canvas's) */

        /* (not on an encounter effect's first frame either: the effect
         * turns the wider view off only in WideDecide, later in the frame,
         * and that frame's picture showed the DS's narrower one with the
         * sides plain, 2026-12-08) */
        sWideCanvasNow = sWideOn && sWideCanvasOn && sWideGood >= WIDE_SETTLE && !NitroPort_FieldEffect();
        /* (an encounter effect drawn from a capture of the wider view: the
         * DS's picture, its 3D with it, stretched over the whole screen,
         * NitroPort_FieldEffectStretched) */
        sSplit[0].stretch = !sWideCanvasNow && NitroPort_FieldEffectStretched();
        if (sWideCanvasNow) {
            sSplit[0].width = WIDE_CANVAS_W;
            sSplit[0].origin = WIDE_CANVAS_X;
            sSplit[0].over = sOverWide;
            sSplit[0].overAlpha = sOverAlphaWide;
            /* (each BG within the DS's 256 columns, its edge's colour
             * carried on past them only where that edge is plain: without
             * clip a BG's map goes on, wrapping, and a shop's prices or a
             * text box's right end showed on the left) */
            memset(sSplit[0].clip, 2, sizeof(sSplit[0].clip));   /* (2: the BGs in front of the 3D) */
            u64 mainT0 = svcGetSystemTick();
            /* (drawn on the canvas, the lines it changed copied into sOver[0]:
             * the place name sign pasted there isn't taken off first) */
            objSignKept = 1;
            int mainDrew = mainDue && NitroPort_Render2DSplitIfChanged(0, sUnderWide, &sSplit[0]);

            MainRedrawNote(mainT0, mainDrew);
            if (mainDrew) {
                int y, lo = 0, hi = -1;
                const uint8_t *mask = NULL;

                sOverSerial++;
                /* (the lines the renderer changed alone, after a copy of
                 * them all: the town's snow drew ~40 of the 192 lines, all
                 * 192 copied each time, 2026-12-14) */
                extern volatile int NitroPort_Render2DFast;

                if (NitroPort_Render2DFast && sWideCopiedAll && sSplit[0].top == 0) {
                    NitroPort_Render2DLastLines(0, &lo, &hi, &mask);
                }
                if (hi < 0 || hi > SCREEN_H) {
                    lo = 0;
                    hi = SCREEN_H;
                    mask = NULL;
                }
                /* (those lines' place name sign drawn over: pasted again) */
                NitroPort_Render2DObjSignLinesDrawn(mask, lo, hi);
                for (y = lo; y < hi; y++) {
                    if (mask != NULL && !mask[y]) {
                        continue;
                    }
                    memcpy(sUnder[0] + y * SCREEN_W, sUnderWide + y * WIDE_CANVAS_W + WIDE_CANVAS_X, SCREEN_W * 2);
                    memcpy(sOver[0] + y * SCREEN_W, sOverWide + y * WIDE_CANVAS_W + WIDE_CANVAS_X, SCREEN_W * 2);
                    memcpy(sOverAlpha[0] + y * SCREEN_W, sOverAlphaWide + y * WIDE_CANVAS_W + WIDE_CANVAS_X, SCREEN_W);
                }
                sWideCopiedAll = 1;
#if PORT_DEBUG
                {
                    /* (PORT_WIDECOPY_CHECK=1: the copies compared whole with
                     * the canvas, the [widecopy] lines) */
                    static int check = -1;
                    static unsigned checks, bad;

                    if (check < 0) {
                        check = getenv("PORT_WIDECOPY_CHECK") != NULL;
                    }
                    if (check) {
                        int d = 0;

                        for (y = 0; y < SCREEN_H; y++) {
                            d += memcmp(sUnder[0] + y * SCREEN_W, sUnderWide + y * WIDE_CANVAS_W + WIDE_CANVAS_X,
                                        SCREEN_W * 2) != 0 ||
                                 memcmp(sOver[0] + y * SCREEN_W, sOverWide + y * WIDE_CANVAS_W + WIDE_CANVAS_X,
                                        SCREEN_W * 2) != 0 ||
                                 memcmp(sOverAlpha[0] + y * SCREEN_W,
                                        sOverAlphaWide + y * WIDE_CANVAS_W + WIDE_CANVAS_X, SCREEN_W) != 0;
                        }
                        checks++;
                        bad += d != 0;
                        if ((d && bad <= 20) || checks % 300u == 1) {
                            NitroPort_Log("[widecopy] %u checked, %u differed (this one: %d lines; copied %d-%d%s)",
                                          checks, bad, d, lo, hi - 1, mask ? " marked" : "");
                        }
                    }
                }
#endif
            }
            /* (everything after reads the DS's 256 columns) */
            memset(sSplit[0].clip, 0, sizeof(sSplit[0].clip));
            sSplit[0].width = 0;
            sSplit[0].origin = 0;
            sSplit[0].over = sOver[0];
            sSplit[0].overAlpha = sOverAlpha[0];
        } else {
            u64 mainT0 = svcGetSystemTick();
            if (mainDue) {
                NitroPort_Render2DObjSignRestore();   /* (drawn into sOver[0] itself: the picture as the renderer left it) */
            }
            int mainDrew = mainDue && NitroPort_Render2DSplitIfChanged(0, sUnder[0], &sSplit[0]);

            if (mainDrew) {
                sWideCopiedAll = 0;   /* (sUnder[0] drawn here: the next wide copy whole) */
            }

            MainRedrawNote(mainT0, mainDrew);
            if (mainDrew) {
                sOverSerial++;
            }
        }
        if (mainDue) {
            /* (the sign drawn by the GPU, when it composes the upper screen:
             * its quads, the picture as the renderer left it) */
            static int sSignGpuOn = -1;
            int n = -1;

            if (sSignGpuOn < 0) {
                const char *v = getenv("PORT_OBJSIGN_GPU");

                sSignGpuOn = v == NULL || atoi(v) != 0;
            }
            if (sSignGpuOn && sPresentTiled && sGpuCompose && NitroPort_PicaPresentCanCompose()) {
                if (sSignTex == NULL) {
                    sSignTex = linearAlloc(256 * 256 * 4);
                }
                if (sSignTex != NULL) {
                    n = NitroPort_Render2DObjSignGpu(sSignPic, &sSignKey, (short (*)[8])(void *)sSignNow.q,
                                                     NITRO_PORT_SIGN_QUADS);
                }
            }
            sSignGpuNow = n >= 0;
            sSignNow.n = n > 0 ? n : 0;
            if (n > 0 && sSignTexKey != sSignKey) {
                SignTexMake();
                sSignTexKey = sSignKey;
            }
            sSignNow.tex = n > 0 ? sSignTex : NULL;
            sSignGpuFrames += n > 0;
            {
                /* (the weather's sprites: the atlas's texture when the
                 * picture was drawn again, and their quads now) */
                static u32 atlasSerial = 0xFFFFFFFFu;

                sObjsGpuNow = sSplit[0].gpuObjs == 2 && sSplit[0].gpuObjsLeftOut && sSplit[0].gpuObjCount >= 0;
                if (sObjsGpuNow) {
                    if (atlasSerial != sOverSerial) {
                        ObjTexMake();
                        atlasSerial = sOverSerial;
                    }
                    ObjQuadsMake(sWideCanvasNow ? WIDE_CANVAS_X : 0);
                    sObjsUnderNow = sSplit[0].gpuObjsUnder != 0;
                    sObjsGpuFrames++;
                } else {
                    sObjsNow.n = sObjSidesNow.n = 0;
                }
            }
            {
                static unsigned frames;
                extern unsigned NitroPort_PicaSignPasses;
                extern uint32_t NitroPort_Render2DObjSignReused;

                if (++frames % 600u == 0 && sObjsGpuFrames) {
                    NitroPort_Log("[objs] a weather's sprites by the GPU: %u frames, %u atlas rows made", sObjsGpuFrames, sObjTexRows);
                }
                if (frames % 600u == 0 && (sSignGpuFrames || NitroPort_Render2DObjSignPastes)) {
                    NitroPort_Log("[sign] the place name sign: %u frames by the GPU (%u passes, its texture made %u "
                                  "times), %lu pasted (%lu the same again)",
                                  sSignGpuFrames, NitroPort_PicaSignPasses, sSignTexMade,
                                  (unsigned long)NitroPort_Render2DObjSignPastes,
                                  (unsigned long)NitroPort_Render2DObjSignReused);
                }
            }
        }
        if (mainDue) {
            int pasted;

            if (sSignGpuNow) {
                /* (a pasted one taken off: the picture as the renderer left it) */
                NitroPort_Render2DObjSignRestore();
                pasted = 0;
            } else {
                pasted = NitroPort_Render2DObjSignPaste(sOver[0], sOverAlpha[0], NULL, SCREEN_W, 0, objSignKept);
            }

            /* (the picture changed here, hashed again: unless it's the same
             * sign over the same picture; hashed each frame it was up, the
             * crossings' stutters went from 2.0 to 2.7 a second) */
            if (pasted == 1 || (pasted == 0) != (sObjSignWas == 0)) {
                sOverSerial++;
            }
            sObjSignWas = pasted;
        }
#if PORT_DEBUG
        {
            /* (a battle's ground and sky flashing black on the console,
             * 2026-11-29: the 2D behind the 3D turning mostly black from one
             * frame to the next while the 3D is on: its registers and
             * palette logged. It was the 3D's in-between scenes, not the
             * 2D: port_gx3d.c interp_mid) */
            extern unsigned char NitroPort_IoReg[], NitroPort_Pltt[];
            static int prevDark = -1;
            static unsigned long sFrameCount;
            int i, dark = 0;

            for (i = Lean() ? SCREEN_W * SCREEN_H : 0; i < SCREEN_W * SCREEN_H; i += 7) {
                uint16_t c = sUnder[0][i];

                dark += ((c & 31) + ((c >> 5) & 31) + ((c >> 10) & 31)) < 6;
            }
            dark = dark * 100 / (SCREEN_W * SCREEN_H / 7 + 1);
            sFrameCount++;
            if (sSplit[0].has3d && prevDark >= 0 && prevDark < 20 && dark > 60) {
                const u16 *io = (const u16 *)NitroPort_IoReg, *pl = (const u16 *)NitroPort_Pltt;
                int zeros = 0;

                for (i = 0; i < 256; i++) {
                    zeros += pl[i] == 0;
                }
                NitroPort_Log("[black] frame %lu: the 2D behind %d%% dark (was %d%%); DISPCNT %04x%04x BG0-3CNT %04x %04x "
                              "%04x %04x BG3 ofs %d,%d BLDCNT %04x BLDALPHA %04x MASTER %04x; BG palette zeros %d/256, "
                              "backdrop %04x; split has3d %d prio3d %d backdrop %04x",
                              sFrameCount, dark, prevDark, io[1], io[0], io[4], io[5], io[6], io[7],
                              io[0x1C / 2], io[0x1E / 2], io[0x50 / 2], io[0x52 / 2], io[0x6C / 2], zeros, pl[0],
                              sSplit[0].has3d, sSplit[0].prio3d, (unsigned)sSplit[0].backdrop & 0xFFFFu);
            }
            prevDark = dark;
        }
#endif
#if PORT_DEBUG
        PROBE_END(3, "2dA");
#endif
        if (sSubThread == NULL && !SubAsyncFrame() && SubRedrawDue()) {
            if (NitroPort_Render2DSplitIfChanged(1, sUnder[1], &sSplit[1])) {
                sSubSerial++;
            }
        }
    }
#if PORT_DEBUG
    perfT2 = svcGetSystemTick();
    NITRO_WHERE(0, "game: frame hook: the display: the 3D image's conversion");
#endif
    RawPrepWait();
    {
        uint32_t count;
        const uint16_t *img3dL, *img3dR;
        const uint8_t *alphaL, *alphaR;
        int capFused = 0, capPlan = 0, gpuCompose = 0, midNow = 0;
        uint16_t *capPlanDest = NULL;
        const uint16_t *capPlanB = NULL;
        sStereo = sJobStrength > 0.0f;
        count = NitroPort_Gx3dImageCount();
        /* 60 frames a second: at the V-blank a new scene comes with, the
         * scene halfway back to the one before; the next V-blank, the
         * scene itself. */
        if (count != sLastImageCount) {
            sLastImageCount = count;
            /* (the CPU rasterizer's in-between images; the GPU's are
             * composed from their textures, below) */
            sShowMid = NitroPort_Gx3dInterpolation() && !sGpuOn;
        } else {
            sShowMid = 0;
        }
        if (sShowMid) {
            img3dL = NitroPort_Gx3dAcquireMidImageEye(0);
            img3dR = NitroPort_Gx3dAcquireMidImageEye(1);
            alphaL = img3dL != NULL ? NitroPort_Gx3dMidImageAlpha(img3dL) : NULL;
            alphaR = img3dR != NULL ? NitroPort_Gx3dMidImageAlpha(img3dR) : NULL;
        } else {
            /* The display capture done by the 3D image's conversion, as it
             * goes, when it's a plain blend and engine A's picture is its
             * 2D alone (no 3D layer of its own, nothing over it, no fade:
             * the title's VRAM display), on a frame with a new image. */
            uint16_t *capDest;
            const uint16_t *capB;
            uint32_t capEva, capEvb;
            int mbMode = (sSplit[0].masterBright >> 14) & 3, mbFactor = sSplit[0].masterBright & 31;

            if (!sSplit[0].has3d && (mbFactor == 0 || (mbMode != 1 && mbMode != 2)) &&
                NitroPort_CaptureBlendPlan(&capDest, &capB, &capEva, &capEvb)) {
                capPlan = 1;
                capPlanDest = capDest;
                capPlanB = capB;
                NitroPort_Gx3dSetCaptureBlend(capDest, capB, sUnder[0], capEva, capEvb);
#if PORT_DEBUG
                if (getenv("PORT_CAPCHECK") != NULL) {
                    memcpy(sCapCheckB, capB, sizeof(sCapCheckB));   /* (B as it was, for [capcheck]) */
                }
#endif
            }
            /* Step 2: the GPU composes the upper screen from the 3D image
             * as it is, when nothing needs the CPU's picture or its
             * conversion: a display capture, outlines (TakeRaw says), a
             * 3D scrolled line by line, a 3D brightened or darkened. */
#if PORT_DEBUG
            {
                /* (PORT_TEST_SCROLL3D=N: the 3D's lines scrolled N pixels
                 * left and right in bands of 16, a door's H-blank effect
                 * faked to test the compose's strips) */
                static int testScroll = -1;

                if (testScroll < 0) {
                    testScroll = getenv("PORT_TEST_SCROLL3D") != NULL ? atoi(getenv("PORT_TEST_SCROLL3D")) : 0;
                }
                if (testScroll > 0 && sSplit[0].has3d) {
                    int ln;

                    for (ln = 0; ln < 192; ln++) {
                        sSplit[0].scroll3dLine[ln] = (short)(((ln >> 4) & 1 ? testScroll : -testScroll) & 511);
                    }
                    sSplit[0].scroll3dLines = 1;
                }
            }
#endif
            int why = !sGpuCompose ? 0 : capPlan ? 1 : !(sPresentGpu && sPresentBottomGpu) ? 2 : !sJobAOnTop ? 3
                      : !sSplit[0].has3d ? 4
                      : NitroPort_CaptureArmed() ? 7
                      : !NitroPort_PicaPresentCanCompose() ? 8 : DisplayTakeRaw() < 0 ? 9 : -1;

            if (why >= 0) {
                sComposeWhy[why]++;
            }
            /* (a frame without the 3D layer, a door's still picture: the
             * wider view kept asked for, so the 3D comes back wide at once) */
            if (why != 4) {
                WideDecide(why < 0);
            }
            midNow = NitroPort_Gx3dRawCurTakeMid();
            {
                /* (the 3D read back while the CPU composes, and for a
                 * second after it last did; the GPU composes from VRAM) */
                extern void NitroPort_PicaSetReadBack(int on);
                static int cpuRecent = 60;

                cpuRecent = why >= 0 ? 60 : cpuRecent > 0 ? cpuRecent - 1 : 0;
                NitroPort_PicaSetReadBack(cpuRecent > 0);
            }
            if (why < 0) {
                gpuCompose = 1;
                img3dL = img3dR = NULL;
                alphaL = alphaR = NULL;
                capFused = 1;   /* (no capture: its end alone, as a fused one) */
            } else {
                /* (an image taken as it is before: converted now) */
                NitroPort_Gx3dConvertRawCur();
                img3dL = NitroPort_Gx3dAcquireImageEye(0);
                capFused = NitroPort_Gx3dCaptureBlendDone();
                img3dR = NitroPort_Gx3dAcquireImageEye(1);
                alphaL = img3dL != NULL ? NitroPort_Gx3dImageAlpha(img3dL) : NULL;
                alphaR = img3dR != NULL ? NitroPort_Gx3dImageAlpha(img3dR) : NULL;
            }
        }
#if PORT_DEBUG
        perfT2b = svcGetSystemTick();   /* (the image's conversion done) */
        NITRO_WHERE(0, "game: frame hook: the display: the top screen's compose");
#endif
        if (gpuCompose) {
            /* (the GPU's: its inputs, for PresentQueue) */
            int mbMode = (sSplit[0].masterBright >> 14) & 3;

            sComposeIn.raw3d[0] = NitroPort_Gx3dRawCur(0);
            sComposeIn.raw3d[1] = NitroPort_Gx3dRawCurStereo() ? NitroPort_Gx3dRawCur(1) : NULL;
            sComposeIn.src3d[0] = NitroPort_Gx3dRawCurSource(0);
            sComposeIn.src3d[1] = NitroPort_Gx3dRawCurStereo() ? NitroPort_Gx3dRawCurSource(1) : NULL;
            /* (a new scene with its in-between one: that one this V-blank,
             * the scene the next) */
            sComposeIn.mid = midNow && NitroPort_Gx3dRawCurMidSource(0) != NULL;
            if (sComposeIn.mid) {
                sComposeIn.src3d[0] = NitroPort_Gx3dRawCurMidSource(0);
                sComposeIn.src3d[1] = NitroPort_Gx3dRawCurStereo() ? NitroPort_Gx3dRawCurMidSource(1) : NULL;
                sMidFramesShown++;
            }
            sComposeIn.over = sSplit[0].over != NULL && sSplit[0].overAlpha != NULL ? sSplit[0].over : NULL;
            sComposeIn.overAlpha = sSplit[0].overAlpha;
            sComposeIn.scroll3d = sSplit[0].scroll3d;
            sComposeIn.scroll3dLines = sSplit[0].scroll3dLines;
            if (sSplit[0].scroll3dLines) {
                memcpy(sComposeIn.scroll3dLine, sSplit[0].scroll3dLine, sizeof(sComposeIn.scroll3dLine));
            }
            sComposeIn.tint3d = sSplit[0].tint3d == 2 || sSplit[0].tint3d == 3 ? sSplit[0].tint3d : 0;
            sComposeIn.evy = sSplit[0].evy;
            sComposeIn.mbMode = mbMode;
            sComposeIn.mbFactor = sSplit[0].masterBright & 31;
            sComposeIn.sign = sSignNow;
            if (!sSignGpuNow) {
                sComposeIn.sign.n = 0;
                sComposeIn.sign.tex = NULL;
            }
            sComposeIn.objs = sObjsNow;
            sComposeIn.objSides = sObjSidesNow;
            sComposeIn.objsUnder = sObjsUnderNow;
            if (!sObjsGpuNow) {
                sComposeIn.objs.n = sComposeIn.objSides.n = 0;
            }
            sGpuComposedFrames++;
            sComposeInReady = 1;
        } else {
            sCpuComposedFrames++;
            sComposeInReady = 0;
        }
        /* Both eyes get the same picture with the slider down: compose it
         * once and copy (the compose is the frame's second-biggest phase;
         * doing it twice was two thirds of it for nothing). */
        if (!gpuCompose && sSignGpuNow) {
            /* (the CPU composes this frame: the sign pasted after all) */
            sObjSignWas = NitroPort_Render2DObjSignPaste(sOver[0], sOverAlpha[0], NULL, SCREEN_W, 0, 0);
            sOverSerial++;
            sSignGpuNow = 0;
        }
        if (!gpuCompose) {
            NitroPort_ComposeScreen(sUnder[0], &sSplit[0], img3dL, alphaL, sPixels[0]);
            {
                extern int NitroPort_ComposeLastKind;

                sPixTagKind = NitroPort_ComposeLastKind;
                sPixTagFrame = sFrame;
            }
            if (sStereo) {
                NitroPort_ComposeScreen(sUnder[0], &sSplit[0], img3dR, alphaR, sPixelsRight[0]);
            }
            /* (the right eye's only with the slider up, composed then: copied
             * otherwise for nothing, 96 KB a frame, 2026-12-29) */
        }
#if PORT_DEBUG
        perfT2c = svcGetSystemTick();   /* (the top screen's compose done) */
        NITRO_WHERE(0, "game: frame hook: the display: the bottom screen");
#endif
        /* The display capture, when the game armed it: engine A's composite
         * into VRAM, which the sub engine's bitmap shows (its dual-3D trick:
         * the 3D on both screens). The same 3D image the screens show. */
#if PORT_DEBUG
        PROBE_BEGIN(0);
#endif
#if PORT_DEBUG
        if (capFused && getenv("PORT_CAPCHECK") != NULL) {
            /* (the fused capture against the rows': its result kept, B put
             * back as it was, the rows' worked out again) */
            static uint16_t sKept[SCREEN_W * SCREEN_H];
            static unsigned sChecks;
            uint16_t *capDest;
            const uint16_t *capB;
            uint32_t capEva, capEvb;

            if (NitroPort_CaptureBlendPlan(&capDest, &capB, &capEva, &capEvb)) {
                unsigned bad = 0, k;

                memcpy(sKept, capDest, sizeof(sKept));
                memcpy((uint16_t *)capB, sCapCheckB, sizeof(sCapCheckB));   /* (B back, when it's the capture's bank) */
                NitroPort_CaptureEngineAImageRows(sPixels[0], img3dL, alphaL, 0, NITRO_RENDER2D_MAX_H, 0);
                for (k = 0; k < SCREEN_W * SCREEN_H; k++) {
                    bad += sKept[k] != capDest[k];
                }
                if (sChecks++ % 60u == 0) {
                    NitroPort_Log("[capcheck] fused capture against the rows': %u pixels differ", bad);
                }
            }
        }
#endif
        if (capPlan && !capFused && !CaptureEveryFrame()) {
            /* No new 3D image this frame (the 3D a frame behind the game):
             * the capture would blend the same image in again, the
             * afterimage moving on without the 3D. It's left as it is
             * instead, kept in step with the 3D's own frames (the same as
             * the DS whenever the 3D keeps up; PORT_CAPTURE_EVERY_FRAME=1,
             * debug builds, blends it again as the DS does). */
            if (capPlanDest != capPlanB) {
                memcpy(capPlanDest, capPlanB, SCREEN_W * SCREEN_H * sizeof(uint16_t));
            }
            capFused = 1;
        }
        sSubMine = SubTakeBack();
        if (capFused) {
            /* (the rows blended already: its end alone; the helper told) */
            if (sSubThread != NULL && !sSubMine) {
                /* (told, not waited for: it has nothing to do) */
                sCapJobSkip = 1;
                LightEvent_Signal(&sCapGo);
            }
            NitroPort_CaptureEngineAImageRows(sPixels[0], img3dL, alphaL, 0, 0, 1);
        } else if (sSubThread != NULL && !sSubMine) {
            /* (the rows halved: the bottom ones on the helper, after its
             * engine B) */
            sCapJobImage = img3dL;
            sCapJobAlpha = alphaL;
            sCapJobSkip = 0;
            __atomic_store_n(&sCapNext, 0, __ATOMIC_RELEASE);
            LightEvent_Signal(&sCapGo);
            CaptureChunks(img3dL, alphaL);
            (NITRO_WHERE(4,"display: waits for sCapDone"), LightEvent_Wait(&sCapDone));
            NitroPort_CaptureEngineAImageRows(sPixels[0], img3dL, alphaL, 0, 0, 1);
        } else {
            NitroPort_CaptureEngineAImage(sPixels[0], img3dL, alphaL);
        }
#if PORT_DEBUG
        PROBE_END(0, "capture");
#endif
        /* (engine B's picture, once the helper has drawn it: everything
         * above is engine A's, done meanwhile) */
#if PORT_DEBUG
        PROBE_BEGIN(4);
#endif
        if (sSubThread != NULL && !sHelperBlit) {
            SubDoneWait();
        }
#if PORT_DEBUG
        PROBE_END(4, sSubThread != NULL ? "2dBwait" : "2dB");
#endif
        if (sSubThread == NULL || !(sHelperBlit || sHelperCompose)) {
            /* (composed here this frame: the helper's picture is made
             * again the next time it composes) */
            sHelperB565Done = 0;
            if (sSubAsync != NULL) {
                /* (composed on core 1: SubAsyncFrame took it) */
            } else if (sSubThread != NULL || sSubComposedSerial != sSubSerial + 1u ||
                sSubComposedMb != sSplit[1].masterBright || sSubComposedHas3d != sSplit[1].has3d) {
                NitroPort_ComposeScreen(sUnder[1], &sSplit[1], NULL, NULL, sPixels[1]);
                /* (no right eye for the lower screen: sPixelsRight[1] read nowhere) */
                sBottomSerial++;
                sSubComposedSerial = sSubThread == NULL ? sSubSerial + 1u : 0;
                sSubComposedMb = sSplit[1].masterBright;
                sSubComposedHas3d = sSplit[1].has3d;
            }
        }
#if PORT_DEBUG
        perfT2d = svcGetSystemTick();   /* (the bottom screen's done) */
        PROBE_BEGIN(1);
#endif
        if (img3dL != NULL) {
            if (sShowMid) {
                NitroPort_Gx3dReleaseMidImage(img3dL);
            } else {
                NitroPort_Gx3dReleaseImage(img3dL);
            }
        }
        if (img3dR != NULL) {
            if (sShowMid) {
                NitroPort_Gx3dReleaseMidImage(img3dR);
            } else {
                NitroPort_Gx3dReleaseImage(img3dR);
            }
        }
    }
#if PORT_DEBUG
    PROBE_END(1, "release");
    PROBE_BEGIN(2);
#endif
    aOnTop = sJobAOnTop;
#if PORT_DEBUG
    PROBE_END(2, "aontop");
    perfT3 = svcGetSystemTick();
    NITRO_WHERE(0, "game: frame hook: the display: the screens' blit");
#endif
    {
        u16 *fbTop = NULL;
        u16 *fbRight = NULL;
        u16 *fbBottom = NULL;

#if PORT_DEBUG
        /* A framebuffer test of the presentation itself (env.txt:
         * PORT_FBTEST_BARS=1/2/3), instead of the DS picture:
         *   1  eight colour bars across both screens (the whole buffers)
         *   2  a white top screen with a coloured 40x40 square in each
         *      corner (top left red, top right blue, bottom left yellow,
         *      bottom right green), a blue bottom screen with a red
         *      square; only the buffer being drawn is filled (as the
         *      normal blit does)
         *   3  as 2, but every frame fills the other slot too
         * The bars show when the emulator displays what the port swaps;
         * the squares' corners say which buffer and which way round. */
        if (sFbBars) {
            static u16 *sFbPrevL = NULL, *sFbPrevR = NULL, *sFbPrevB = NULL;

            if (sSubThread != NULL && sHelperBlit) {
                SubDoneWait();   /* (its picture under the bars: waited for all the same) */
            }
            u16 w, h;
            u16 *tL = (u16 *)gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &w, &h);
            u16 *tR = (u16 *)gfxGetFramebuffer(GFX_TOP, GFX_RIGHT, &w, &h);
            u16 *b = (u16 *)gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &w, &h);
            int x, y;

            if (sFbBars == 4) {
                /* which eye the display takes: left red, right green */
                for (x = 0; x < 400; x++) {
                    for (y = 0; y < 240; y++) {
                        tL[x * 240 + (239 - y)] = 0xF800;
                        tR[x * 240 + (239 - y)] = 0x07E0;
                    }
                }
                for (x = 0; x < 320; x++) {
                    for (y = 0; y < 240; y++) {
                        b[x * 240 + (239 - y)] = 0x001F;
                    }
                }
            } else if (sFbBars == 1) {
                static const u16 bars[8] = {0xF800, 0x07E0, 0x001F, 0xFFFF, 0x0000, 0xF81F, 0x07FF, 0xFFE0};

                for (x = 0; x < 400; x++) {
                    u16 c = bars[x * 8 / 400];

                    for (y = 0; y < 240; y++) {
                        tL[x * 240 + (239 - y)] = c;
                        tR[x * 240 + (239 - y)] = c;
                    }
                }
                for (x = 0; x < 320; x++) {
                    for (y = 0; y < 240; y++) {
                        b[x * 240 + (239 - y)] = 0x07E0;
                    }
                }
            } else {
                for (x = 0; x < 400; x++) {
                    for (y = 0; y < 240; y++) {
                        u16 c = 0xFFFF;

                        if (x < 40 && y < 40) c = 0xF800;
                        if (x >= 360 && y < 40) c = 0x001F;
                        if (x < 40 && y >= 200) c = 0xFFE0;
                        if (x >= 360 && y >= 200) c = 0x07E0;
                        tL[x * 240 + (239 - y)] = c;
                        tR[x * 240 + (239 - y)] = c;
                    }
                }
                for (x = 0; x < 320; x++) {
                    for (y = 0; y < 240; y++) {
                        b[x * 240 + (239 - y)] = (x < 40 && y < 40) ? 0xF800 : 0x001F;
                    }
                }
                if (sFbBars == 3 && sFbPrevL != NULL && sFbPrevL != tL) {
                    memcpy(sFbPrevL, tL, 240 * 400 * 2);
                    memcpy(sFbPrevR, tR, 240 * 400 * 2);
                    memcpy(sFbPrevB, b, 240 * 320 * 2);
                }
                sFbPrevL = tL;
                sFbPrevR = tR;
                sFbPrevB = b;
            }
            gfxFlushBuffers();
            gfxSwapBuffers();
            NITRO_WHERE(4,"display: gspWaitForVBlank");
            gspWaitForVBlank();
            Perf_OnFrame(perfT0, 0, 0, 0, 0, 0, 0, svcGetSystemTick());
            return;
        }
#endif

        if (sPresentGpu && sPresentBottomGpu) {
            /* Both screens to the GPU (it swaps them); the upper one
             * composed there, from engine A's 2D behind the 3D, when this
             * frame's is (sComposeInReady). */
            if (sComposeInReady) {
                sComposeInReady = 0;
                sPresentComposeNext = &sComposeIn;
                PresentQueue(sUnder[0], NULL, sPixels[1], (sSubThread != NULL && sHelperCompose) ? sHelperB565 : NULL);
                (void)fbTop;
                (void)fbRight;
                (void)fbBottom;
                goto presented;
            }
            PresentQueue(aOnTop ? sPixels[0] : sPixels[1], (sStereo && aOnTop) ? sPixelsRight[0] : NULL,
                         aOnTop ? sPixels[1] : sPixels[0],
                         (aOnTop && sSubThread != NULL && sHelperCompose) ? sHelperB565 : NULL);
            (void)fbTop;
            (void)fbRight;
            (void)fbBottom;
            goto presented;
        }
        if (sPresentGpu) {
            /* The upper screen to the GPU (it swaps it); the lower one
             * blitted here or by the helper, and swapped alone. */
            PresentQueue(aOnTop ? sPixels[0] : sPixels[1], (sStereo && aOnTop) ? sPixelsRight[0] : NULL, NULL,
                         NULL);
            if (sSubThread != NULL && sHelperBlit) {
                SubDoneWait();
                fbBottom = sHelperFbBottom;
            } else {
                fbBottom = Blit(GFX_BOTTOM, GFX_LEFT, aOnTop ? sPixels[1] : sPixels[0], 0);
            }
            svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)fbBottom, 240 * 320 * 2);
            gfxScreenSwapBuffers(GFX_BOTTOM, false);
            Debug_FrameFb(NULL, fbBottom, NULL);
            (void)fbTop;
            (void)fbRight;
            goto presented;
        }
        /* The upper screen's two eyes. The port's own stereo (the 3D
         * slider) gives the eyes different pictures; otherwise both eyes
         * get the same one. Both are written either way: the display
         * (hardware or emulator) picks the eye it shows from the right
         * eye's buffer, which nothing writes otherwise. */
        if (sStereo && aOnTop) {
            u16 wL, hL, wR, hR;
            u16 *fbL = (u16 *)gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &wL, &hL);
            u16 *fbR = (u16 *)gfxGetFramebuffer(GFX_TOP, GFX_RIGHT, &wR, &hR);

            NitroPort_ComposeBlitStereo(fbL, fbR, wL, sPixels[0], sPixelsRight[0], sToRgb565,
                                        (400 - 320) / 2, (400 - 320) / 2, 0, 320, 240);
            fbTop = fbL;
            fbRight = fbR;
            fbBottom = Blit(GFX_BOTTOM, GFX_LEFT, sPixels[1], 0);
        } else if (sStereo && !aOnTop) {
            /* (both eyes the same picture, engine B on top: blit once, copy) */
            u16 w, h;
            u16 *fbR;

            fbTop = Blit(GFX_TOP, GFX_LEFT, sPixels[1], 40);
            fbR = (u16 *)gfxGetFramebuffer(GFX_TOP, GFX_RIGHT, &w, &h);
            memcpy(fbR, fbTop, (size_t)w * h * 2);
            fbRight = fbR;
            fbBottom = Blit(GFX_BOTTOM, GFX_LEFT, sPixels[0], 0);
        } else if (sSubThread != NULL && sHelperBlit) {
            /* (engine B's screen the helper's: engine A's here, then the
             * helper waited for) */
            if (aOnTop) {
                u16 w, h;

                fbTop = Blit(GFX_TOP, GFX_LEFT, sPixels[0], 40);
                fbRight = (u16 *)gfxGetFramebuffer(GFX_TOP, GFX_RIGHT, &w, &h);
                memcpy(fbRight, fbTop, (size_t)w * h * 2);
            } else {
                fbBottom = Blit(GFX_BOTTOM, GFX_LEFT, sPixels[0], 0);
            }
#if PORT_DEBUG
            PROBE_BEGIN(11);
#endif
            SubDoneWait();
#if PORT_DEBUG
            PROBE_END(11, "helperwait");
#endif
            if (aOnTop) {
                fbBottom = sHelperFbBottom;
            } else {
                fbTop = sHelperFbTop;
                fbRight = sHelperFbRight;
            }
        } else {
            const uint16_t *top = aOnTop ? sPixels[0] : sPixels[1];
            u16 w, h;
            u16 *fbR;

            fbTop = Blit(GFX_TOP, GFX_LEFT, top, 40);
            fbR = (u16 *)gfxGetFramebuffer(GFX_TOP, GFX_RIGHT, &w, &h);
            memcpy(fbR, fbTop, (size_t)w * h * 2);
            fbRight = fbR;
            fbBottom = Blit(GFX_BOTTOM, GFX_LEFT, aOnTop ? sPixels[1] : sPixels[0], 0);
        }
        gfxFlushBuffers();
        gfxSwapBuffers();
        Debug_FrameFb(fbTop, fbBottom, fbRight);
    }
presented:
#if PORT_DEBUG
    perfT4 = svcGetSystemTick();
    NITRO_WHERE(0, "game: frame hook: the display: waits for the V-blank");
#endif
    if (sPresentFifoFrame) {
        sPresentFifoFrame = 0;   /* (paced by the queue's room instead) */
    } else {
        DisplayPace();
        FpsTick(1);   /* (no pacer: the display's own frames) */
    }
#if PORT_DEBUG
    Perf_OnFrame(perfT0, perfT2, perfT2b, perfT2c, perfT2d, perfT3, perfT4, svcGetSystemTick());
    SnapIfAsked();
#endif
}

/* (DisplayFrame) Whether the display capture is blended on every frame,
 * a new 3D image or not (PORT_CAPTURE_EVERY_FRAME=1, debug builds). */
static int CaptureEveryFrame(void)
{
#if PORT_DEBUG
    static int every = -1;

    if (every < 0) {
        every = getenv("PORT_CAPTURE_EVERY_FRAME") != NULL && atoi(getenv("PORT_CAPTURE_EVERY_FRAME")) != 0;
    }
    return every;
#else
    return 0;
#endif
}

static void DisplayThreadMain(void *arg)
{
    (void)arg;
    NitroPort_CrashHandlerHere();
    for (;;) {
#if PORT_DEBUG
        PROBE_BEGIN(9);
#endif
        NITRO_WHERE(4,"display: idle");
        LightEvent_Wait(&sDisplayGo);
#if PORT_DEBUG
        PROBE_END(9, "dispidle");
#endif
        SuspendGate_Enter(GATE_DISPLAY);
        NITRO_WHERE(4,"display: drawing");
        DisplayFrame(svcGetSystemTick());
        NITRO_WHERE(4,"display: frame done");
        SuspendGate_Leave(GATE_DISPLAY);
#if PORT_DEBUG
        sTickIdle = svcGetSystemTick();
#endif
        LightEvent_Signal(&sDisplayIdle);
    }
}

/* (StartDisplayThread, and the GPU's present once on) The pacer, when both
 * the display thread and the GPU's present are there; above the display
 * thread on its core, a few us a V-blank. */
static s32 sDisplayPriority;

static void StartPacer(void)
{
    s32 prio;
    int core;

    if (sPacerThread != NULL || sDisplayThread == NULL || !sPresentGpu || !sPresentBottomGpu) {
        return;
    }
#if PORT_DEBUG
    if (getenv("PORT_FIFO") != NULL && atoi(getenv("PORT_FIFO")) == 0) {
        NitroPort_Log("[present] no frame in flight (PORT_FIFO=0): the display waits for each V-blank");
        return;
    }
#endif
    LightEvent_Init(&sPresentRoom, RESET_ONESHOT);
    prio = sDisplayPriority - 2 > 0x18 ? sDisplayPriority - 2 : 0x18;
    for (core = 2; core >= 0 && sPacerThread == NULL; core -= 2) {
        sPacerThread = threadCreate(PacerThreadMain, NULL, 8 * 1024, prio, core, false);
    }
    if (sPacerThread != NULL) {
        __atomic_store_n(&sPresentFifoOn, 1, __ATOMIC_RELEASE);
        NitroPort_Log("[present] a frame in flight: pictures queued, one a V-blank (the pacer, core %d)", core + 2);
    } else {
        NitroPort_Log("[present] couldn't start the pacer: the display waits for each V-blank");
    }
}

/* The frame's pictures on a core of their own (core 2, a New 3DS's first
 * extra one, beside the game's on core 0 and the geometry's on core 3): the
 * game's thread takes the state they're drawn from and goes on with the
 * next frame. PORT_DISPLAY_THREAD=0 in env.txt keeps them on the game's
 * thread (debug builds). */
static void StopAt(int stage);

static void StartDisplayThread(s32 priority)
{
    int core;

#if PORT_DEBUG
    if (getenv("PORT_DISPLAY_THREAD") != NULL && atoi(getenv("PORT_DISPLAY_THREAD")) == 0) {
        NitroPort_Log("[display] the pictures stay on the game's thread (PORT_DISPLAY_THREAD=0)");
        return;
    }
#endif
    sDisplayPriority = priority - 1;
    LightEvent_Init(&sDisplayGo, RESET_ONESHOT);
    LightEvent_Init(&sDisplayIdle, RESET_ONESHOT);
    LightEvent_Signal(&sDisplayIdle);
    sSplit[0].snapshot = 1;
    sSplit[1].snapshot = 1;
    /* (PORT_DISPLAY_CORE: another core first) */
    if (getenv("PORT_DISPLAY_CORE") != NULL) {
        int want = atoi(getenv("PORT_DISPLAY_CORE"));

        sDisplayThread = threadCreate(DisplayThreadMain, NULL, 64 * 1024, priority - 1, want, false);
        if (sDisplayThread != NULL) {
            NitroPort_Log("[display] the display thread is on core %d (PORT_DISPLAY_CORE)", want);
        }
    }
    /* (core 2 first: on core 3 the system held the thread for up to 5 ms
     * at a time, a frame missed in five seconds, 2026-12-03) */
    for (core = 2; sDisplayThread == NULL && core <= 3; core++) {
        sDisplayThread = threadCreate(DisplayThreadMain, NULL, 64 * 1024, priority - 1, core, false);
        if (sDisplayThread != NULL) {
            NitroPort_Log("[display] the display thread is on core %d", core);
            break;
        }
    }
    if (sDisplayThread != NULL) {
        StopAt(7);
        StartPacer();
        StopAt(8);
#if PORT_DEBUG
        if (getenv("PORT_SUB2D_THREAD") != NULL && atoi(getenv("PORT_SUB2D_THREAD")) == 0) {
            return;
        }
#endif
        /* (core 1's share: the sound driver's and this helper's) */
        LightEvent_Init(&sSubGo, RESET_ONESHOT);
        LightEvent_Init(&sSubDone, RESET_ONESHOT);
        LightEvent_Init(&sCapGo, RESET_ONESHOT);
        LightEvent_Init(&sCapDone, RESET_ONESHOT);
        if (Core1Allowed() && R_SUCCEEDED(APT_SetAppCpuTimeLimit(80))) {
            sSubThread = threadCreate(SubThreadMain, NULL, 64 * 1024, priority, 1, false);
        }
        NitroPort_Log("[display] engine B's 2D %s", sSubThread != NULL ? "on core 1" : "on the display thread");
        if (sSubThread != NULL) {
            LightEvent_Init(&sConvGo, RESET_ONESHOT);
            LightEvent_Init(&sConvDone, RESET_ONESHOT);
            LightLock_Init(&sConvUse);
            sConvThread = threadCreate(ConvThreadMain, NULL, 32 * 1024, priority - 1, 1, false);
            if (sConvThread != NULL) {
                NitroPort_Gx3dSetConvertSplit(ConvStart, ConvWait);
                NitroPort_Log("[display] the 3D image's conversion shared with core 1");
                /* (only asked for: off, a thread the pacer may need, near the
                 * process's limit) */
                if (getenv("PORT_RAW_THREAD") != NULL && atoi(getenv("PORT_RAW_THREAD")) != 0) {
                    StartRawThread(priority);
                }
            }
        }
        return;
    }
    sSplit[0].snapshot = 0;
    sSplit[1].snapshot = 0;
    NitroPort_Log("[display] couldn't start the display thread; the pictures stay on the game's thread");
    SubAsyncStart(priority);
}

/* The eyes' shift with the slider all the way up: the farthest polygons
 * STEREO_STRENGTH * 128 DS pixels apart (6.4: 8 of the upper screen's at
 * its 1.25 times). It was 0.01 (1.3 pixels), which on the console looked
 * the same as no depth at all. */
#define STEREO_STRENGTH NITRO_GX3D_STEREO_SLIDER_FULL

/* The game reads its keys, once a frame of its own (src/gfl/ui.c's
 * GFL_HIDUpdate): a game-frame playback's input set then, or the input the
 * frame hook last set recorded (debug_pad.c). */
#if PORT_DEBUG
/* The game's pace, by its own frames: the screen's real V-blanks (citro3d's
 * count, C3D_FrameCounter) between one game frame's input read and the
 * next, more than one a frame missed; every 60 game frames a [gf] line
 * with them and a hash of what the game set up to show (both engines' 2D
 * registers, palettes, OAM): runs of a recording compare by game frame,
 * not by the wall clock, and a run whose hashes differ from another's
 * desynced there (2026-12-04). */
static void GameFramePace(void)
{
    extern unsigned char NitroPort_IoReg[], NitroPort_Pltt[], NitroPort_Oam[];
    extern u32 Pad_GameFrames(void);
    extern u32 C3D_FrameCounter(int id);
    static u32 lastVb, missed, worst, quick, all, loads;
    static unsigned long lastHooks;
    u32 vb = C3D_FrameCounter(0), gf = Pad_GameFrames() + 1u;
    /* (the game's own V-blank waits since the last read, each a frame hook:
     * a scene change waits for several in one pass of its main loop, as on
     * the DS, and those aren't missed) */
    u32 waits = (u32)(sFrame - lastHooks);

    lastHooks = sFrame;
    if (lastVb != 0) {
        u32 real = vb - lastVb, want = waits > 0 ? waits : 1u;
        /* (gap: the V-blanks this frame took for the DS's one, the game's
         * own extra waits taken out) */
        u32 gap = real > want ? real - want + 1u : (real > 0 ? 1u : 0u);

        if (gap > 1) {
            missed += gap - 1;
            all += gap - 1;
            if (gap >= 6) {
                loads += gap - 1;   /* (a tenth of a second or more: a load's) */
            }
            if (!Lean()) {
                NitroPort_Log("[gfgap] %lu: %lu V-blanks (%lu waits of the game's); the game's last frame %lu us "
                              "of work",
                              (unsigned long)gf, (unsigned long)gap, (unsigned long)waits,
                              (unsigned long)(sGameWork / (SYSCLOCK_ARM11 / 1000000)));
            }
        } else if (gap == 0) {
            quick++;
        }
        if (gap > worst) {
            worst = gap;
        }
    }
    lastVb = vb;
    if (gf % 60u == 0) {
        u32 h = 0x811C9DC5u;
        int k;

        for (k = 0x08; k < 0x60; k++) {
            h = (h ^ NitroPort_IoReg[k]) * 16777619u;
            h = (h ^ NitroPort_IoReg[0x1000 + k]) * 16777619u;
        }
        for (k = 0; k < 0x800; k++) {
            h = (h ^ NitroPort_Pltt[k]) * 16777619u;
            h = (h ^ NitroPort_Oam[k]) * 16777619u;
        }
        static u32 repeatsWas, lateWas;
        u32 repeats = sScreenRepeats;

        NitroPort_Log("[gf] %lu: missed %lu (%lu in gaps of 6+ V-blanks; worst gap %lu, %lu frames in one), %lu in "
                      "all; state %08lx; screen repeats %lu (GPU late %lu)",
                      (unsigned long)gf, (unsigned long)missed, (unsigned long)loads, (unsigned long)worst,
                      (unsigned long)quick, (unsigned long)all, (unsigned long)h,
                      (unsigned long)(repeats - repeatsWas), (unsigned long)(sScreenGpuLate - lateWas));
        repeatsWas = repeats;
        lateWas = sScreenGpuLate;
        missed = worst = quick = loads = 0;
    }
}
#endif

void NitroPort_GameFrameInput(void)
{
    u16 held, tx, ty;
    int touch;

#if PORT_DEBUG
    {
        static const char *list = (const char *)1;
        extern u32 Pad_GameFrames(void);

        if (list == (const char *)1) {
            list = getenv("PORT_SNAP_GF");
        }
        if (list != NULL) {
            u32 now = Pad_GameFrames() + 1u;   /* (the frame about to be read) */
            const char *at = list;

            while (*at) {
                if ((u32)strtoul(at, NULL, 10) == now) {
                    sSnapGameFrame = now;
                }
                at = strchr(at, ',');
                if (at == NULL) {
                    break;
                }
                at++;
            }
        }
    }
#endif

#if PORT_DEBUG
    GameFramePace();
#endif
    if (Debug_GameFrameInput(&held, &touch, &tx, &ty)) {
        NitroPort_SetButtons(DsButtons(held), 0);
        NitroPort_SetTouch(touch ? 1 : 0, tx, ty);
    }
}

#if PORT_DEBUG
/* PORT_MEM_BENCH=1 (debug builds): what the data cache's misses cost, at
 * start, before the game, above every thread: cycles a 32-byte line for
 * reads and writes, hot (in the 16 KB L1) and cold (a 2 MB buffer), whole
 * lines and one word a line, and whether a write that misses brings its
 * line in (write-allocate). [membench] lines, tenths of a cycle. The
 * geometry engine's cache model (arm_profile.py --cache) counts ~141K
 * write misses a battle scene against 18K read misses, assuming writes
 * don't allocate: this says what those cost on the console (2026-12-16). */
#define MEMB_BIG (2u << 20)
#define MEMB_SMALL (8u << 10)
#define MEMB_EVICT (64u << 10)
static void __attribute__((noinline)) MembWrite8(u32 *p, u32 bytes, u32 v)
{
    u32 *end = p + bytes / 4;

    for (; p < end; p += 8) {
        p[0] = v; p[1] = v; p[2] = v; p[3] = v; p[4] = v; p[5] = v; p[6] = v; p[7] = v;
    }
    __asm__ volatile("" ::: "memory");
}
static void __attribute__((noinline)) MembWrite1(u32 *p, u32 bytes, u32 v)
{
    u32 *end = p + bytes / 4;

    for (; p < end; p += 8) {
        p[0] = v;
    }
    __asm__ volatile("" ::: "memory");
}
static u32 __attribute__((noinline)) MembRead1(const u32 *p, u32 bytes)
{
    const u32 *end = p + bytes / 4;
    u32 s = 0;

    for (; p < end; p += 8) {
        s += p[0];
    }
    return s;
}
static u32 __attribute__((noinline)) MembRead8(const u32 *p, u32 bytes)
{
    const u32 *end = p + bytes / 4;
    u32 s = 0;

    for (; p < end; p += 8) {
        s += p[0] + p[1] + p[2] + p[3] + p[4] + p[5] + p[6] + p[7];
    }
    return s;
}
/* (read a word of the line, then write another: a struct's fields updated) */
static void __attribute__((noinline)) MembUpdate(u32 *p, u32 bytes)
{
    u32 *end = p + bytes / 4;

    for (; p < end; p += 8) {
        p[1] = p[0] + 1u;
    }
    __asm__ volatile("" ::: "memory");
}
static void MemBench(void)
{
    u32 *big, *small, *evict;
    volatile u32 sink = 0;
    s32 was = 0;
    int round;
    /* (the fewest ticks of 3 rounds each) */
    u64 best[11];
    static const char *const kNames[11] = {
        "hot write 8w", "cold write 8w", "cold write 1w", "hot read 1w", "cold read 1w", "cold read 8w",
        "after write-miss read 1w", "after evict read 1w", "cold update", "hot update", "cold write 8w 32K",
    };
    u32 lines[11];
    int i;

    if (getenv("PORT_MEM_BENCH") == NULL || atoi(getenv("PORT_MEM_BENCH")) == 0) {
        return;
    }
    big = memalign(32, MEMB_BIG);
    small = memalign(32, MEMB_SMALL);
    evict = memalign(32, MEMB_EVICT);
    if (big == NULL || small == NULL || evict == NULL) {
        NitroPort_Log("[membench] no memory");
        free(big);
        free(small);
        free(evict);
        return;
    }
    svcGetThreadPriority(&was, CUR_THREAD_HANDLE);
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x18);
    memset(big, 1, MEMB_BIG);
    memset(small, 1, MEMB_SMALL);
    memset(evict, 1, MEMB_EVICT);
    for (i = 0; i < 11; i++) {
        best[i] = ~0ull;
    }
#define MEMB_TIME(k, expr)                                                     \
    do {                                                                       \
        u64 t0_ = svcGetSystemTick();                                          \
        expr;                                                                  \
        u64 d_ = svcGetSystemTick() - t0_;                                     \
        if (d_ < best[k]) best[k] = d_;                                        \
    } while (0)
    for (round = 0; round < 3; round++) {
        int r;

        /* 0: hot whole-line writes (the small buffer read in first) */
        sink += MembRead8(small, MEMB_SMALL);
        MEMB_TIME(0, for (r = 0; r < 16; r++) MembWrite8(small, MEMB_SMALL, (u32)r));
        /* 1, 2: cold writes, whole lines and one word a line */
        sink += MembRead1(evict, MEMB_EVICT);
        MEMB_TIME(1, MembWrite8(big, MEMB_BIG, (u32)round));
        sink += MembRead1(evict, MEMB_EVICT);
        MEMB_TIME(2, MembWrite1(big, MEMB_BIG, (u32)round));
        /* 3: hot reads */
        sink += MembRead1(small, MEMB_SMALL);
        MEMB_TIME(3, for (r = 0; r < 16; r++) sink += MembRead1(small, MEMB_SMALL));
        /* 4, 5: cold reads */
        sink += MembRead1(evict, MEMB_EVICT);
        MEMB_TIME(4, sink += MembRead1(big, MEMB_BIG));
        sink += MembRead1(evict, MEMB_EVICT);
        MEMB_TIME(5, sink += MembRead8(big, MEMB_BIG));
        /* 6: write-allocate? The small buffer evicted, written (one word a
         * line), then read: hot-read times if the writes brought it in,
         * cold-read times if not. 7: the same without the writes. */
        sink += MembRead1(evict, MEMB_EVICT);
        MembWrite1(small, MEMB_SMALL, (u32)round);
        MEMB_TIME(6, sink += MembRead1(small, MEMB_SMALL));
        sink += MembRead1(evict, MEMB_EVICT);
        MEMB_TIME(7, sink += MembRead1(small, MEMB_SMALL));
        /* 8, 9: a field read and another written, cold and hot */
        sink += MembRead1(evict, MEMB_EVICT);
        MEMB_TIME(8, MembUpdate(big, MEMB_BIG));
        sink += MembRead8(small, MEMB_SMALL);
        MEMB_TIME(9, for (r = 0; r < 16; r++) MembUpdate(small, MEMB_SMALL));
        /* 10: cold whole-line writes of 32 KB (a short burst: the write
         * buffer's share) */
        sink += MembRead1(evict, MEMB_EVICT);
        MEMB_TIME(10, MembWrite8(big, 32u << 10, (u32)round));
    }
#undef MEMB_TIME
    svcSetThreadPriority(CUR_THREAD_HANDLE, was);
    lines[0] = lines[3] = lines[9] = 16u * MEMB_SMALL / 32u;
    lines[1] = lines[2] = lines[4] = lines[5] = lines[8] = MEMB_BIG / 32u;
    lines[6] = lines[7] = MEMB_SMALL / 32u;
    lines[10] = (32u << 10) / 32u;
    for (i = 0; i < 11; i++) {
        /* (svcGetSystemTick counts at 268 MHz, the Old 3DS's CPU clock: a
         * tick a cycle) */
        NitroPort_Log("[membench] %s: %lu tenths of a cycle a line (%lu lines, %lu ticks)", kNames[i],
                      (unsigned long)(best[i] * 10u / lines[i]), (unsigned long)lines[i], (unsigned long)best[i]);
    }
    NitroPort_Log("[membench] done (%lu)", (unsigned long)sink);
    free(big);
    free(small);
    free(evict);
}

/* PORT_2D_BENCH=<file>[,<file>...] (debug builds): engine A's 2D recordings
 * (PORT_2D_RECORD's 2drec-<frame>.bin, in the data folder) played through
 * the renderer at start, before the game, each PORT_2D_BENCH_LOOPS times
 * (default 3), timed: the [2dbench] lines, the same frames' times as the
 * PC's replay counts their instructions (port/tools/render2d_replay). The
 * game's 2D state put back after. */
static void Bench2D(void)
{
    extern unsigned char NitroPort_IoReg[], NitroPort_BgVram[], NitroPort_ObjVram[], NitroPort_LcdcVram[],
        NitroPort_Pltt[], NitroPort_Oam[];
    static const size_t kSave[6] = { 0x2000, 0x80000, 0x40000, 0xA4000, 0x800, 0x800 };
    unsigned char *const areas[6] = { NitroPort_IoReg, NitroPort_BgVram, NitroPort_ObjVram, NitroPort_LcdcVram,
                                      NitroPort_Pltt, NitroPort_Oam };
    unsigned char *saved[6];
    const char *list = getenv("PORT_2D_BENCH");
    int loops = getenv("PORT_2D_BENCH_LOOPS") != NULL ? atoi(getenv("PORT_2D_BENCH_LOOPS")) : 3;
    uint16_t *under, *over;
    uint8_t *alpha;
    NitroGpuObj *objs;
    uint16_t *atlas;
    char name[128];
    int k;

    if (list == NULL || list[0] == '\0') {
        return;
    }
    {
        /* (the console's own costs, for the times below: a loop of plain
         * instructions, reads in order and scattered over the BG VRAM, a
         * copy) */
        volatile u32 sink = 0;
        u32 acc = 1, i, sum = 0;
        u64 t;
        s32 was = 0;
        const u32 *v = (const u32 *)NitroPort_BgVram;
        static u8 copyTo[65536];

        svcGetThreadPriority(&was, CUR_THREAD_HANDLE);
        svcSetThreadPriority(CUR_THREAD_HANDLE, 0x18);
        t = svcGetSystemTick();
        for (i = 0; i < 1000000u; i++) {
            acc = acc * 1664525u + 1013904223u;
            acc ^= acc >> 7;
        }
        t = svcGetSystemTick() - t;
        sink = acc;
        NitroPort_Log("[2dbench] 1M turns of a 4-instruction loop: %lu cycles", (unsigned long)t);
        t = svcGetSystemTick();
        for (i = 0; i < 0x80000u / 4; i++) {
            sum += v[i];
        }
        t = svcGetSystemTick() - t;
        NitroPort_Log("[2dbench] 512 KB read in order (a word a turn): %lu cycles (16384 lines)", (unsigned long)t);
        t = svcGetSystemTick();
        for (i = 0; i < 16384u; i++) {
            sum += v[((i * 2654435761u) >> 13) & 0x1FFF8u];
        }
        t = svcGetSystemTick() - t;
        NitroPort_Log("[2dbench] 16384 scattered reads over 512 KB: %lu cycles", (unsigned long)t);
        t = svcGetSystemTick();
        for (i = 0; i < 16; i++) {
            memcpy(copyTo, NitroPort_BgVram + i * 4096 * 8, sizeof(copyTo));
        }
        t = svcGetSystemTick() - t;
        NitroPort_Log("[2dbench] 1 MB copied (64 KB at a time): %lu cycles", (unsigned long)t);
        t = svcGetSystemTick();
        for (i = 0; i < 16; i++) {
            memset(copyTo, (int)i, sizeof(copyTo));
        }
        t = svcGetSystemTick() - t;
        NitroPort_Log("[2dbench] 1 MB set (64 KB at a time): %lu cycles", (unsigned long)t);
        t = svcGetSystemTick();
        for (i = 0; i < 1000; i++) {
            sum += (u32)svcGetSystemTick();
        }
        t = svcGetSystemTick() - t;
        NitroPort_Log("[2dbench] 1000 clock reads: %lu cycles", (unsigned long)t);
        t = svcGetSystemTick();
        for (i = 0; i < 1000; i++) {
            sum += getenv("PORT_2D_DIFFLOG") != NULL;
        }
        t = svcGetSystemTick() - t;
        NitroPort_Log("[2dbench] 1000 getenv: %lu cycles", (unsigned long)t);
        sink += sum;
        svcSetThreadPriority(CUR_THREAD_HANDLE, was);
    }
    under = malloc(512 * 256 * 2);
    over = malloc(512 * 256 * 2);
    alpha = malloc(512 * 256);
    objs = malloc(NITRO_GPU_OBJ_MAX * sizeof(NitroGpuObj));
    atlas = malloc(NITRO_GPU_OBJ_ATLAS_W * NITRO_GPU_OBJ_ATLAS_H * 2);
    for (k = 0; k < 6; k++) {
        saved[k] = malloc(kSave[k]);
        if (saved[k] != NULL) {
            memcpy(saved[k], areas[k], kSave[k]);
        }
    }
    while (*list != '\0') {
        size_t len = strcspn(list, ",");
        FILE *f;
        long size;
        uint8_t *data = NULL;

        snprintf(name, sizeof(name), DATA_DIR "/%.*s", (int)len, list);
        list += len + (list[len] == ',');
        f = fopen(name, "rb");
        if (f != NULL) {
            fseek(f, 0, SEEK_END);
            size = ftell(f);
            fseek(f, 0, SEEK_SET);
            data = malloc((size_t)size);
            if (data != NULL && fread(data, 1, (size_t)size, f) != (size_t)size) {
                free(data);
                data = NULL;
            }
            fclose(f);
        }
        if (data == NULL || under == NULL || over == NULL || alpha == NULL || objs == NULL || atlas == NULL) {
            NitroPort_Log("[2dbench] %s: can't read it (or no memory)", name);
            free(data);
            continue;
        }
        for (k = 0; k < loops; k++) {
            uint64_t out[6];
            s32 was = 0;
            u64 t0;

            extern volatile int NitroPort_Render2DFast;

            /* (the 2D's shortcuts on, off, on...: an A/B) */
            NitroPort_Render2DFast = k % 2 == 0;
            memset(NitroPort_BgVram, 0, 0x80000);
            memset(NitroPort_ObjVram, 0, 0x40000);
            memset(NitroPort_LcdcVram, 0, 0xA4000);
            svcGetThreadPriority(&was, CUR_THREAD_HANDLE);
            svcSetThreadPriority(CUR_THREAD_HANDLE, 0x18);
            {
                extern int NitroPort_Render2DStageOn;
                extern uint64_t NitroPort_Render2DStage[8];

                extern int NitroPort_Render2DCheckPartOn;

                NitroPort_Render2DStageOn = 1;
                NitroPort_Render2DCheckPartOn = 1;
                memset(NitroPort_Render2DStage, 0, sizeof(NitroPort_Render2DStage));
            }
            t0 = svcGetSystemTick();
            NitroPort_Render2DRecPlay(data, (size_t)size, under, over, alpha, objs, atlas, out);
            t0 = svcGetSystemTick() - t0;
            {
                extern int NitroPort_Render2DStageOn;
                extern uint64_t NitroPort_Render2DStage[8];
                unsigned long n = NitroPort_Render2DStage[5] ? (unsigned long)NitroPort_Render2DStage[5] : 1ul;
                int j;
                char st[160];
                size_t at = 0;

                for (j = 0; j < 8; j++) {
                    if (j != 5) {
                        at += (size_t)snprintf(st + at, sizeof(st) - at, " %lu",
                                               (unsigned long)(NitroPort_Render2DStage[j] * 1000u / 268111u / n));
                    }
                }
                NitroPort_Log("[2dbench] %lu drawings, us each: setup, sprites, front of the 3D, blends, lines (all), "
                              "lines' starts, lines' ends:%s", (unsigned long)NitroPort_Render2DStage[5], st);
                NitroPort_Render2DStageOn = 0;
                {
                    extern int NitroPort_Render2DCheckPartOn;

                    NitroPort_Render2DCheckPartOn = 0;
                }
                memset(NitroPort_Render2DStage, 0, sizeof(NitroPort_Render2DStage));
            }
            svcSetThreadPriority(CUR_THREAD_HANDLE, was);
            {
                extern uint64_t NitroPort_Render2DCheckPart[8];
                unsigned long f = out[0] ? (unsigned long)out[0] : 1ul;
                int j;
                char parts[160];
                size_t at = 0;

                for (j = 0; j < 8; j++) {
                    at += (size_t)snprintf(parts + at, sizeof(parts) - at, " %lu",
                                           (unsigned long)(NitroPort_Render2DCheckPart[j] * 1000u / 268111u / f));
                    NitroPort_Render2DCheckPart[j] = 0;
                }
                NitroPort_Log("[2dbench] %s play %d (shortcuts %s): %lu frames, %lu drawn, %lu differing; us a frame: "
                              "take %lu check %lu draw %lu; check's parts%s; all %lu ms (the copies in)",
                              name, k + 1, k % 2 == 0 ? "on" : "off", (unsigned long)out[0], (unsigned long)out[1],
                              (unsigned long)out[2], (unsigned long)(out[3] * 1000u / 268111u / f),
                              (unsigned long)(out[4] * 1000u / 268111u / f), (unsigned long)(out[5] * 1000u / 268111u / f),
                              parts, (unsigned long)(t0 / 268111u));
            }
        }
        free(data);
    }
    {
        extern volatile int NitroPort_Render2DFast;

        NitroPort_Render2DFast = 1;
    }
    for (k = 0; k < 6; k++) {
        if (saved[k] != NULL) {
            memcpy(areas[k], saved[k], kSave[k]);
            free(saved[k]);
        }
    }
    free(under);
    free(over);
    free(alpha);
    free(objs);
    free(atlas);
    LogFlush();
}
#endif

static volatile int sGameTerminated;   /* (defined below, NitroPort_Terminate) */
/* (START+SELECT's close, debug builds: PORT_QUIT_LAUNCH's) */
volatile int Port_QuitByKeys;

void NitroPort_OnFrame(void)
{
    u16 held;
#if PORT_DEBUG
    u64 perfT0 = svcGetSystemTick();
#endif

    NITRO_WHERE(0, "game: the frame hook");
#if PORT_DEBUG
    /* (the game's own frame: from the hook's return to its next call, for
     * the [slow] lines) */
    if (sHookReturn != 0) {
        sGameWork = perfT0 - sHookReturn;
    }
    sTickHook = perfT0;
    sGpuBusyAtHook = GpuBusyNow();
#endif
    /* Closing (the HOME menu's Close): exit() is about to take the
     * services away (HID, the DSP, the GPU, the SD card); the game's
     * thread stops here rather than use them after. */
    if (__atomic_load_n(&sExiting, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&sGameParked, 1, __ATOMIC_SEQ_CST);
        for (;;) {
            svcSleepThread(1000000000LL);
        }
    }
    sFrame++;
#if PORT_DEBUG
    NITRO_WHERE(0, "game: frame hook: GxRecordFrame");
    if (DbgHarness()) {
        GxRecordFrame();
    }
#endif

    /* The stall pump's clock: this frame's stamp. */
    NITRO_WHERE(0, "game: frame hook: NitroPort_NoteFrame");
    NitroPort_NoteFrame();
    GxPlaceForScenes();
#if PORT_DEBUG
    NITRO_WHERE(0, "game: frame hook: Perf_Pre");
    Perf_Pre(svcGetSystemTick(), 1);
#endif

    /* The sound driver's alarm replies, queued for the game's thread. */
    NITRO_WHERE(0, "game: frame hook: NitroPort_SoundPumpReplies");
    NitroPort_SoundPumpReplies();
#if PORT_DEBUG
    Perf_Pre(svcGetSystemTick(), 0);
#endif
    /* The spin watchdog's count, from the frame before. */
    NITRO_WHERE(0, "game: frame hook: NitroPort_SpinCountFrame");
    NitroPort_SpinCountFrame();

    NITRO_WHERE(0, "game: frame hook: hidScanInput");
    hidScanInput();
    held = (u16)hidKeysHeld();
#if PORT_DEBUG
    {
        /* (START+SELECT held a second, debug builds: the game closed as from
         * the HOME menu's Close, for testing: the main thread's close, the
         * game's thread parked at its next hook. A second, not a press: the
         * game uses both buttons, and a player's build hasn't it at all) */
        static unsigned sQuitHeld;
        static int sPlayQuit;
        u16 quitKeys = held;

        if (!sPlayQuit && DbgHarness() && Debug_PlayQuitDue()) {
            /* (a scripted walk's end: closed the same way, the game's own
             * input untouched) */
            sPlayQuit = 1;
            sQuitHeld = 59;
            quitKeys = KEY_START | KEY_SELECT;
            NitroPort_Log("[pokebw2] the scripted walk is done: closing as by START+SELECT");
        }
        if ((quitKeys & (KEY_START | KEY_SELECT)) == (KEY_START | KEY_SELECT) &&
            !(quitKeys & (KEY_L | KEY_R | KEY_ZL | KEY_ZR))) {
            if (++sQuitHeld == 60) {
                extern volatile int Port_QuitByKeys;

                NitroPort_Log("[pokebw2] START+SELECT held: closing (debug builds)");
                Port_QuitByKeys = 1;
                LogFlush();
                __atomic_store_n(&sGameTerminated, 1, __ATOMIC_SEQ_CST);
            }
        } else {
            sQuitHeld = 0;
        }
    }
    {
        /* (an Old 3DS's GPU path, docs/gpu-vertex-plan.md: L+SELECT turns
         * it off and on as the game runs, R+SELECT tints its polygons
         * red; SELECT kept from the game while L or R is held) */
        extern volatile int NitroPort_PicaGpuTint;
        u32 down = hidKeysDown();

        if ((held & KEY_L) && (down & KEY_SELECT)) {
            sGpuPathUserOff = !sGpuPathUserOff;
            NitroPort_Log("[gpupath] L+SELECT: the GPU path %s", sGpuPathUserOff ? "off" : "on");
        }
        if ((held & KEY_R) && (down & KEY_SELECT)) {
            sGpuFirst = !sGpuFirst;
            GpuThreadPlace();
            NitroPort_Log("[gpupath] R+SELECT: the 3D's drawing thread %s the game's", sGpuFirst ? "above" : "below");
        }
        if ((hidKeysHeld() & KEY_ZR) && (down & KEY_SELECT)) {
            /* (ZR+SELECT: the 2D's shortcuts of 2026-12-14 off and on, an
             * A/B: NitroPort_Render2DFast) */
            extern volatile int NitroPort_Render2DFast;

            NitroPort_Render2DFast = !NitroPort_Render2DFast;
            NitroPort_Log("[probe] ZR+SELECT: the 2D's shortcuts %s", NitroPort_Render2DFast ? "on" : "off");
        }
        if ((hidKeysHeld() & KEY_ZR) && (down & KEY_Y)) {
            /* (ZR+Y, an Old 3DS: the 3D's vertex helper on core 1 below the
             * sound and the geometry's second stage as before, or back above
             * them: an A/B) */
            extern int NitroPort_PicaHelpBoost(int on);
            static int boosted = 1;
            int prio;

            boosted = !boosted;
            prio = NitroPort_PicaHelpBoost(boosted);
            NitroPort_Log("[probe] ZR+Y: the vertex helper %s (priority 0x%x)", boosted ? "raised" : "back", prio);
        }
        (void)NitroPort_PicaGpuTint;
        if ((held & (KEY_L | KEY_R)) || (hidKeysHeld() & KEY_ZR)) {
            held &= (u16)~(KEY_SELECT | ((hidKeysHeld() & KEY_ZR) ? KEY_Y : 0));
        }
    }
#endif
#if PORT_DEBUG
    Perf_Pre(svcGetSystemTick(), 0);
#endif

#ifdef __3DS__
    /* PORT_AUTO_START=<frames>: hold START from launch for that many frames,
     * skipping the boot logos and intro movie straight to the title screen.
     * Without it every test run replayed minutes of footage nobody scored. */
    {
        static int autoStartFrames = -1;

        if (autoStartFrames < 0) {
            const char *value = getenv("PORT_AUTO_START");

            autoStartFrames = value != NULL ? atoi(value) : 0;
            NitroPort_Log("[input] auto START for %d frames", autoStartFrames);
        }
        if ((long)sFrame < (long)autoStartFrames) {
            held |= KEY_START;
        }
    }
#endif

    /* The Circle Pad is the D-pad too. */
    {
        circlePosition circle;

        NITRO_WHERE(0, "game: frame hook: hidCircleRead");
        hidCircleRead(&circle);
        if (circle.dx > 40) held |= KEY_RIGHT;
        if (circle.dx < -40) held |= KEY_LEFT;
        /* (dy is positive upward) */
        if (circle.dy > 40) held |= KEY_UP;
        if (circle.dy < -40) held |= KEY_DOWN;
    }
    {
        int dbgTouch = 0;
        u16 dbgTx = 0, dbgTy = 0;

        /* The debug harness replaces the real input with a recording or a
         * script (PORT_DEBUG builds; nothing otherwise). */
        NITRO_WHERE(0, "game: frame hook: Debug_OverrideInput");
        if (DbgHarness()) {
            Debug_OverrideInput(&held, &dbgTouch, &dbgTx, &dbgTy);
        }
        NITRO_WHERE(0, "game: frame hook: NitroPort_SetButtons");
        NitroPort_SetButtons(DsButtons(held), 0);
        if (dbgTouch) {
            NitroPort_SetTouch(1, dbgTx, dbgTy);
        } else if (LowerMenu_On() && !Debug_GameFrameInputOwned()) {
            /* (the lower screen as a menu: the DS's screen in its panel, the
             * touch the game's only there) */
            touchPosition touch;
            int x = 0, y = 0, down = (hidKeysHeld() & KEY_TOUCH) != 0, press;

            if (down) {
                hidTouchRead(&touch);
            }
            if (LowerMenu_Touch(down, down ? touch.px : 0, down ? touch.py : 0, &x, &y)) {
                NitroPort_SetTouch(1, (u16)x, (u16)y);
                dbgTouch = 1;
                dbgTx = (u16)x;
                dbgTy = (u16)y;
            } else {
                NitroPort_SetTouch(0, 0, 0);
            }
            press = LowerMenu_TakePress();
            if (press >= 0) {
                NitroPort_Log("[lowermenu] button %d pressed", press);
            }
        } else if ((hidKeysHeld() & KEY_TOUCH) && !Debug_GameFrameInputOwned()) {
            /* (KEY_TOUCH is bit 20: tested on the whole 32-bit state, as
             * held, 16 bits, never had it and the touch screen did nothing) */
            touchPosition touch;
            int x, y;

            hidTouchRead(&touch);
            /* The lower screen's picture at 1.25 times its size: 320x240,
             * so the DS's 256x192 is three quarters of it. */
            x = touch.px * SCREEN_W / 320;
            y = touch.py * SCREEN_H / 240;
            if (x >= 0 && x < SCREEN_W && y >= 0 && y < SCREEN_H) {
                NitroPort_SetTouch(1, (u16)x, (u16)y);
                /* (recorded as the frame's touch) */
                dbgTouch = 1;
                dbgTx = (u16)x;
                dbgTy = (u16)y;
            } else {
                NitroPort_SetTouch(0, 0, 0);
            }
        } else {
            NitroPort_SetTouch(0, 0, 0);
        }
        NITRO_WHERE(0, "game: frame hook: Debug_OnFrame");
        if (DbgHarness()) {
            Debug_OnFrame(held, dbgTouch, dbgTx, dbgTy);
        }
#if PORT_DEBUG
        /* (the input recording kept on the SD card as it grows; and, with
         * PORT_GX3D_RECORD=LR, L+R pressed together records the next 30
         * frames' geometry: gxrec.bin) */
        if (sFrame % 1800u == 0) {
            Debug_SaveRecording();
        }
        {
            static int lr = -1, wasDown;
            int down = (held & (KEY_L | KEY_R)) == (KEY_L | KEY_R);

            if (lr < 0) {
                const char *v = getenv("PORT_GX3D_RECORD");

                lr = v != NULL && (v[0] == 'L' || v[0] == 'l');
            }
            if (lr && down && !wasDown) {
                NitroPort_Log("[gxrec] L+R at frame %lu", sFrame);
                Debug_GxRecordStart(30);
                Debug_SnapshotNow();
            }
            wasDown = down;
        }
        {
            /* (PORT_2D_RECORD=LR: L+R records engine A's 2D, its inputs
             * and results each time it's drawn, for the next 240 frames or
             * until 12 MB (8, 4) are full: 2drec-<frame>.bin, for
             * port/tools/render2d_replay --rec) */
            static int on2d = -1, wasDown2d;
            static unsigned long stopAt, startedAt, atFrame;
            int down = (held & (KEY_L | KEY_R)) == (KEY_L | KEY_R);

            if (on2d < 0) {
                const char *v = getenv("PORT_2D_RECORD");

                on2d = v != NULL && (v[0] == 'L' || v[0] == 'l');
                if (on2d) {
                    NitroPort_Log("[2drec] L+R records 240 frames of engine A's 2D (2drec-<frame>.bin)");
                } else if (v != NULL && atol(v) > 0) {
                    /* (PORT_2D_RECORD=<frame>: from that frame, once) */
                    atFrame = (unsigned long)atol(v);
                    on2d = 1;
                }
            }
            if (on2d && ((down && !wasDown2d) || (atFrame != 0 && sFrame >= atFrame)) && stopAt == 0) {
                atFrame = 0;
                /* (2 and 1 MB too: an Old 3DS's debug build with the network
                 * console has no 4 MB to spare, 2026-12-29) */
                static const size_t kBytes[] = { 12u << 20, 8u << 20, 4u << 20, 2u << 20, 1u << 20 };
                unsigned i;

                for (i = 0; i < 5 && !NitroPort_Render2DRecStart(kBytes[i]); i++) {
                }
                if (i < 5) {
                    startedAt = sFrame;
                    stopAt = sFrame + 240u;
                    NitroPort_Log("[2drec] recording from frame %lu (%u MB)", sFrame, (unsigned)(kBytes[i] >> 20));
                } else {
                    NitroPort_Log("[2drec] no memory for a recording");
                }
            }
            if (stopAt != 0 && (sFrame >= stopAt || !NitroPort_Render2DRecording())) {
                char path[96];
                long n;

                snprintf(path, sizeof(path), DATA_DIR "/2drec-%lu.bin", startedAt);
                n = NitroPort_Render2DRecStop(path);
                NitroPort_Log("[2drec] wrote %ld bytes to %s after %lu frames%s", n, path, sFrame - startedAt,
                              sFrame >= stopAt ? "" : " (full)");
                stopAt = 0;
            }
            wasDown2d = down;
        }
#endif
    }
#if PORT_DEBUG
    Perf_Pre(svcGetSystemTick(), 0);
#endif

    /* Fast-forward: while ZL is held (a New 3DS button the DS hadn't), three
     * frames of every four go on at once, without waiting for the screens
     * or being drawn: the game up to four times as fast, as far as the CPU
     * keeps up (the 3D leaves out the scenes it can't, as when the game is
     * ahead of it). The sound keeps its own pace. */
    {
        static u32 skipped;

        if ((hidKeysHeld() & KEY_ZL) && !Debug_GameFrameInputOwned() && skipped < FAST_FORWARD_SKIP) {
            skipped++;
            NITRO_WHERE(0, "game: fast-forward (a frame not drawn)");
            return;
        }
        skipped = 0;
    }

    /* The 3D slider's stereo, for the geometry thread's next scene: the
     * left eye's picture at the usual place, the right's after it. */
    {
        float strength;

#if PORT_DEBUG
        if (sSliderOverride == -2) {
            const char *value = getenv("PORT_SLIDER");

            sSliderOverride = value != NULL && value[0] != '\0' ? atoi(value) : -1;
            NitroPort_Log("[input] 3D slider override %d (PORT_SLIDER)", sSliderOverride);
        }
        strength = STEREO_STRENGTH * (sSliderOverride >= 0 ? sSliderOverride / 1000.0f : osGet3DSliderState());
#else
        strength = STEREO_STRENGTH * osGet3DSliderState();
#endif
        NITRO_WHERE(0, "game: frame hook: NitroPort_Gx3dSetStereoStrength");
        NitroPort_Gx3dSetStereoStrength(strength);
        {
            /* (an Old 3DS: the field's map transformed by the GPU itself,
             * docs/gpu-vertex-plan.md; not with the sun shadows, which
             * need every polygon on the CPU. PORT_GPU_VERTICES=0, debug
             * builds: off; =1: on, a New 3DS too) */
            extern int NitroPort_SunShadows(void);
            static int sGpuVertices = -1;

            if (sGpuVertices < 0) {
                sGpuVertices = sGpuOn && O3dsMode();
#if PORT_DEBUG
                if (getenv("PORT_GPU_VERTICES") != NULL) {
                    sGpuVertices = sGpuOn && atoi(getenv("PORT_GPU_VERTICES")) != 0;
                }
                if (getenv("PORT_GPU_SIDES") != NULL) {
                    extern int NitroPort_Gx3dGpuSides;

                    NitroPort_Gx3dGpuSides = atoi(getenv("PORT_GPU_SIDES")) != 0;
                    NitroPort_Log("[pokebw2] polygons crossing the view's sides on the GPU path: %s (PORT_GPU_SIDES)",
                                  NitroPort_Gx3dGpuSides ? "yes" : "no");
                }
#endif
                NitroPort_Log("[pokebw2] the field's map transformed by the GPU itself: %s",
                              sGpuVertices ? "on (PORT_GPU_VERTICES=0: off)" : "off");
            }
            NitroPort_Gx3dGpuVertices = sGpuVertices && !NitroPort_SunShadows() && !sGpuPathUserOff;
            {
                /* (the CPU path's triangles as the GPU path's: edges not
                 * moved out, port_gx3d_vertex.c) */
                extern volatile int NitroPort_Gx3dNoExpand;

                NitroPort_Gx3dNoExpand = sGpuVertices && !sGpuPathUserOff;
            }
        }
        /* (the in-between scenes with the slider down only, while on) */
        if (sGpuOn) {
            NitroPort_Gx3dSetInterpolation(sInterpOption == 2 || (sInterpOption && strength == 0.0f) ||
                                           (sInterpOption == 3 && InterpAuto(strength != 0.0f)));
        }
        if (sDisplayThread == NULL) {
            sJobStrength = strength;
            sJobAOnTop = NitroPort_EngineAOnTop() != 0;
#if PORT_DEBUG
            {
                /* (PORT_HOOK_FIRST=1, a measurement: the frame's drawing
                 * here above every other thread, the 3D's too, so that its
                 * parts' times ([probe], [perf], [2dsplit]) are their own and
                 * not the 3D threads' that would cut in: as an Old 3DS
                 * they're above the game's and took most of a battle's
                 * engine A time, 2026-12-14. The game runs differently so.) */
                static int hookFirst = -1;
                s32 was = 0;

                if (hookFirst < 0) {
                    const char *v = getenv("PORT_HOOK_FIRST");
                    const char *f = getenv("PORT_2D_FAST");
                    extern volatile int NitroPort_Render2DFast;

                    if (f != NULL) {
                        NitroPort_Render2DFast = atoi(f) != 0;
                    }
                    NitroPort_Log("[probe] the 2D's shortcuts (PORT_2D_FAST) %s", NitroPort_Render2DFast ? "on" : "off");

                    hookFirst = v != NULL && atoi(v) != 0;
                    if (hookFirst) {
                        NitroPort_Log("[probe] PORT_HOOK_FIRST: the frame's drawing above every thread (times its own)");
                    }
                }
                if (hookFirst) {
                    svcGetThreadPriority(&was, CUR_THREAD_HANDLE);
                    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x18);
                }
                DisplayFrame(perfT0);
                if (hookFirst) {
                    svcSetThreadPriority(CUR_THREAD_HANDLE, was);
                }
            }
#else
            DisplayFrame(0);
#endif
            /* (as at the hook's other end: the place until the next hook,
             * the [prof] lines' "game") */
            NITRO_WHERE(0, "game: in the game's code (after the frame hook)");
            return;
        }
        /* The display thread: once it has shown the frame before (and its
         * V-blank has come), the state this frame is drawn from, taken now,
         * then the thread draws it while the game goes on. */
#if PORT_DEBUG
        PROBE_BEGIN(5);
#endif
        NITRO_WHERE(0,"game: waits for the display thread");
#if PORT_DEBUG
        sPumpLoops = 0;
        sPumpMax = 0;
        sPumpLastEnd = 0;
        NitroPort_SoundPumpLockWaitMax = 0;
        NitroPort_SoundPumpReplyMax = 0;
#endif
        /* (in slices, the sound driver's replies passed on between them: a
         * music stream's refills are asked for by those replies, and once
         * a frame -- every 33 ms when the console runs at 30 -- let the
         * sound chip play parts of its ring not yet refilled) */
        while (LightEvent_WaitTimeout(&sDisplayIdle, 2000000LL) != 0) {
            /* (closing: the display is parked and won't signal; park here,
             * in a plain sleep, before exit() closes what these waits use) */
            if (__atomic_load_n(&sExiting, __ATOMIC_SEQ_CST)) {
                __atomic_store_n(&sGameParked, 1, __ATOMIC_SEQ_CST);
                for (;;) {
                    svcSleepThread(1000000000LL);
                }
            }
            NITRO_WHERE(0,"game: passes on sound replies while waiting for the display");
#if PORT_DEBUG
            {
                u64 p0 = svcGetSystemTick(), p1;

                NitroPort_SoundPumpReplies();
                p1 = svcGetSystemTick();
                sPumpLoops++;
                if (p1 - p0 > sPumpMax) {
                    sPumpMax = p1 - p0;
                }
                sPumpLastEnd = p1;
            }
#else
            NitroPort_SoundPumpReplies();
#endif
            NITRO_WHERE(0,"game: waits for the display thread");
        }
        NITRO_WHERE(0,"game");
#if PORT_DEBUG
        sTickWake = svcGetSystemTick();
        PROBE_END(5, "handoff");
#endif
        sJobStrength = strength;
        sJobAOnTop = NitroPort_EngineAOnTop() != 0;
#if PORT_DEBUG
        PROBE_BEGIN(8);
#endif
        NITRO_WHERE(0, "game: frame hook: NitroPort_Render2DTakeState");
        NitroPort_Render2DTakeState(0);
        NitroPort_Render2DTakeState(1);
        NITRO_WHERE(0, "game: frame hook: NitroPort_CaptureTake");
        NitroPort_CaptureTake();
#if PORT_DEBUG
        PROBE_END(8, "take");
#endif
#if PORT_DEBUG
        sLastIdle = sTickIdle;
        sLastHook = sTickHook;
        sLastWake = sTickWake;
        sLastPumpMax = sPumpMax;
        sLastPumpEnd = sPumpLastEnd;
        sLastPumpLoops = sPumpLoops;
        sLastLockWait = NitroPort_SoundPumpLockWaitMax;
        NitroPort_ThreadTurnMax((uint64_t *)&sLastTurn, (uint32_t *)&sLastTurnId, (uint32_t *)&sLastTurnPrio,
                                (uintptr_t *)&sLastTurnEntry);
        sLastReplyMax = NitroPort_SoundPumpReplyMax;
        sTickGo = svcGetSystemTick();
        sLastGo = sTickGo;
#endif
        LightEvent_Signal(&sDisplayGo);
    }
    NITRO_WHERE(0, "game: in the game's code (after the frame hook)");
#if PORT_DEBUG
    sHookReturn = svcGetSystemTick();
#endif
}

#if !PORT_DEBUG
/* The title's calls into the debug harness (src/ov162/title.c, its
 * PORT_TITLE_SNAP photographs and frame hook): nothing in a release
 * build, where the harness isn't built. */
void Frame_TitleOnFrame(void)
{
}

void NitroPort_TitleSnap(int frame)
{
    (void)frame;
}
#endif

/* What the debug harness reads (PORT_DEBUG builds). */
const uint16_t *Debug_Pixels(int engine)
{
    return sPixels[engine];
}

/* The layers the picture was composed from (PORT_DEBUG builds): what the
 * 2D drawer made, what it put in front of the 3D, and that layer's alpha,
 * for telling a fault in the drawer from one in the compositing. */
const uint16_t *Debug_Under(int engine)
{
    return sUnder[engine];
}

const uint16_t *Debug_Over(int engine)
{
    return sOver[engine];
}

const uint8_t *Debug_OverAlpha(int engine)
{
    return sOverAlpha[engine];
}

unsigned long Debug_Frame(void)
{
    return sFrame;
}

void Debug_FlushLog(void)
{
    LogFlush();
}

#if PORT_DEBUG
/* "slider N" (debug_remote.c): N the 3D slider's value 0-1000, or -1 the
 * real slider again. */
void Debug_SliderOverride(int value)
{
    sSliderOverride = value;
}
#endif

#if PORT_DEBUG
/* ------------------------------------------------------------------- the A/B
 * PORT_GPU_AB=1: each scene the PICA200 renderer draws is also rasterized
 * by the CPU rasterizer (the reference), and the two pictures are compared
 * pixel by pixel. The differences say what the GPU path is missing (or
 * adding): counted into [ab] log lines, and every 8th scene the CPU's,
 * the GPU's and a difference map (blue: only the CPU drew it, red: only
 * the GPU, yellow: both, differently, grey: the same) are written as BMPs
 * beside the log. The CPU rasterization takes up to a second a scene, so
 * this is for finding GPU-path faults, not for playing. */
static uint16_t sAbCpu[SCREEN_W * SCREEN_H];
static uint8_t sAbCpuAlpha[SCREEN_W * SCREEN_H];
static uint16_t sAbGpu[SCREEN_W * SCREEN_H];
static uint8_t sAbGpuAlpha[SCREEN_W * SCREEN_H];
static uint16_t sAbDiff[SCREEN_W * SCREEN_H];
static unsigned sAbCount;

int Snap_WriteBmp(const char *path, const u16 *pixels);

/* The GPU image's pixel, as publish() (port_gx3d_image.c) turns it into
 * the RGB555 the 2D drawer sees: premultiplied partial alphas undone. */
static void AbGpuPixel(uint32_t c, uint16_t *rgb, uint8_t *alpha)
{
    unsigned a = c & 255u;
    uint16_t straight = (uint16_t)(((c >> 27) & 0x1Fu) | (((c) >> 14) & 0x3E0u) | (((c) >> 1) & 0x7C00u));

    if (c == 0) {
        *rgb = 0;
        *alpha = 0;
    } else if (a == 255u) {
        *rgb = (uint16_t)(straight | 0x8000u);
        *alpha = 31;
    } else if (a >= 1u && a <= 254u) {
        unsigned r = (c >> 24) * 255u / a;
        unsigned g = ((c >> 16) & 255u) * 255u / a;
        unsigned b = ((c >> 8) & 255u) * 255u / a;

        if (r > 255u) r = 255u;
        if (g > 255u) g = 255u;
        if (b > 255u) b = 255u;
        *rgb = (uint16_t)(((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10)) | 0x8000u);
        *alpha = (uint8_t)(a >> 3);
    } else {
        *rgb = straight;
        *alpha = 0;
    }
}

void NitroPort_Gx3dGpuSceneAft(const NitroGx3dScene *scene, const uint32_t *image)
{
    unsigned missing = 0, extra = 0, differ = 0, same = 0;
    unsigned gpuLit = 0, cpuLit = 0;
    unsigned dr = 0, dg = 0, db = 0, maxd = 0;
    unsigned alphaDiff = 0, gpuTransparent = 0;
    unsigned i;

    if (!sGpuAb || image == NULL || scene == NULL) {
        return;
    }
    if ((sAbCount++ & 7u) != 0) {
        return;
    }
    /* The pixel probe: several pixels' winners logged once a scene, so the
     * offline analysis can check what the CPU drew there against the GPU's
     * pixel (the probe's raster into sAbCpu is drawn over below). */
    {
        static uint32_t sProbeSerial = 0xFFFFFFFFu;
        static int sProbePx[10][2] = {{110,98},{112,98},{114,98},{110,100},
                                      {112,100},{114,100},{110,102},{112,102},
                                      {100,60},{50,150}};
        static int probeInit;

        /* PORT_GPU_PROBE=a,b:c,d aims the probe where a picture needs it:
         * a handful of pixels in Kyurem's body rather than these crystals'. */
        if (!probeInit) {
            const char *spec;

            probeInit = 1;
            spec = getenv("PORT_GPU_PROBE");
            if (spec != NULL && spec[0] != '\0') {
                int n = 0;

                while (spec[0] != '\0' && n < 10) {
                    int px;
                    int py;

                    if (sscanf(spec, "%d,%d", &px, &py) == 2 &&
                        px >= 0 && px < SCREEN_W && py >= 0 && py < SCREEN_H) {
                        sProbePx[n][0] = px;
                        sProbePx[n][1] = py;
                        n++;
                    }
                    while (spec[0] != '\0' && spec[0] != ':') {
                        spec++;
                    }
                    if (spec[0] == ':') {
                        spec++;
                    }
                }
            }
        }

        if (sProbeSerial != scene->serial && scene->count != 0) {
            unsigned p;

            sProbeSerial = scene->serial;
            for (p = 0; p < 10; p++) {
                unsigned tri = 0xFFFFu, alpha = 0;
                uint16_t rgb = 0, vcol = 0, texel = 0, grgb = 0;
                uint8_t gal = 0;
                uint32_t depth = 0, probeParam = 0, probeBase = 0;

                NitroPort_Gx3dRasterProbe(sProbePx[p][0], sProbePx[p][1]);
                NitroPort_Gx3dRasterizeSceneAlpha(scene, sAbCpu, sAbCpuAlpha, NULL);
                NitroPort_Gx3dRasterProbeRead(&tri, &rgb, &vcol, &texel, &depth, &alpha);
                NitroPort_Gx3dRasterProbeTexture(&probeParam, &probeBase);
                AbGpuPixel(image[sProbePx[p][1] * SCREEN_W + sProbePx[p][0]], &grgb, &gal);
                {
                    const uint32_t *dwords = NitroPort_PicaLastDepth();
                    uint32_t dw = dwords != NULL ? dwords[sProbePx[p][1] * SCREEN_W + sProbePx[p][0]] : 0;

                    NitroPort_Log("[probe] %d,%d: cpu tri %u rgb %04x vcol %04x texel %04x "
                                  "tex %08lx pltt %08lx depth %08lx alpha %u | "
                                  "gpu raw %08lx -> %04x a%u | gpu depth %06lx st %02lx",
                                  sProbePx[p][0], sProbePx[p][1], tri, rgb, vcol, texel,
                                  (unsigned long)probeParam, (unsigned long)probeBase,
                                  (unsigned long)depth, alpha,
                                  (unsigned long)image[sProbePx[p][1] * SCREEN_W + sProbePx[p][0]],
                                  grgb, gal,
                                  (unsigned long)(dw & 0xFFFFFFu), (unsigned long)(dw >> 24));
                }
            }
            NitroPort_Gx3dRasterProbe(-1, -1);
            /* (the glow texture's raw bytes as the CPU rasterizer's bank
             * map sees them: the same as the [gt] log's, at the raster's
             * time) */
            {
                NitroGx3dTexBanks banks;
                const unsigned char *t, *pl;
                extern unsigned char NitroPort_IoReg[];

                NitroPort_Gx3dMapTextureBanks(&banks);
                t = banks.texture[1];
                pl = banks.palette[0];
                NitroPort_Log("[ct] tex %02x%02x%02x%02x%02x%02x%02x%02x pal %04x%04x%04x%04x%04x%04x%04x%04x "
                              "t%08lx p%08lx vramcnt %02x%02x%02x%02x%02x%02x%02x",
                              t ? t[0x18280] : 0, t ? t[0x18281] : 0, t ? t[0x18282] : 0, t ? t[0x18283] : 0,
                              t ? t[0x18284] : 0, t ? t[0x18285] : 0, t ? t[0x18286] : 0, t ? t[0x18287] : 0,
                              pl ? (unsigned)(pl[0x3D0] | (pl[0x3D1] << 8)) : 0,
                              pl ? (unsigned)(pl[0x3D2] | (pl[0x3D3] << 8)) : 0,
                              pl ? (unsigned)(pl[0x3D4] | (pl[0x3D5] << 8)) : 0,
                              pl ? (unsigned)(pl[0x3D6] | (pl[0x3D7] << 8)) : 0,
                              pl ? (unsigned)(pl[0x3D8] | (pl[0x3D9] << 8)) : 0,
                              pl ? (unsigned)(pl[0x3DA] | (pl[0x3DB] << 8)) : 0,
                              pl ? (unsigned)(pl[0x3DC] | (pl[0x3DD] << 8)) : 0,
                              pl ? (unsigned)(pl[0x3DE] | (pl[0x3DF] << 8)) : 0,
                              (unsigned long)(uintptr_t)t, (unsigned long)(uintptr_t)pl,
                              NitroPort_IoReg[0x240], NitroPort_IoReg[0x241], NitroPort_IoReg[0x242],
                              NitroPort_IoReg[0x243], NitroPort_IoReg[0x244], NitroPort_IoReg[0x245],
                              NitroPort_IoReg[0x246]);
            }
        }
    }
    NitroPort_Gx3dRasterizeSceneAlpha(scene, sAbCpu, sAbCpuAlpha, NULL);
    {
        static uint16_t sAbCpu2[SCREEN_W * SCREEN_H];
        static uint8_t sAbCpuAlpha2[SCREEN_W * SCREEN_H];
        unsigned sameCpu = 0;

        NitroPort_Gx3dRasterizeSceneAlpha(scene, sAbCpu2, sAbCpuAlpha2, NULL);
        for (i = 0; i < SCREEN_W * SCREEN_H; i++) {
            sameCpu += (sAbCpu2[i] == sAbCpu[i] && sAbCpuAlpha2[i] == sAbCpuAlpha[i]);
        }
        if (sameCpu != SCREEN_W * SCREEN_H) {
            NitroPort_Log("[ab] the CPU rasterizer itself differed between two runs of the same scene: %u pixels",
                          (unsigned)(SCREEN_W * SCREEN_H - sameCpu));
        }
    }
    for (i = 0; i < SCREEN_W * SCREEN_H; i++) {
        uint16_t grgb, crgb = sAbCpu[i];
        uint8_t gal, cal = sAbCpuAlpha[i];

        AbGpuPixel(image[i], &grgb, &gal);
        sAbGpu[i] = grgb;
        sAbGpuAlpha[i] = gal;
        if (gal == 0) {
            gpuTransparent++;
        }
        if (gal != cal) {
            alphaDiff++;
        }
        if (grgb != 0) {
            gpuLit++;
        }
        if (crgb != 0) {
            cpuLit++;
        }
        if (grgb == crgb && gal == cal) {
            same++;
            {
                unsigned lum = (((crgb & 31u) + ((crgb >> 5) & 31u) + ((crgb >> 10) & 31u))) / 3u;

                sAbDiff[i] = (uint16_t)(lum | (lum << 5) | (lum << 10));
            }
            continue;
        }
        if (grgb == 0 && crgb != 0) {
            missing++;
            sAbDiff[i] = 0x001Fu;   /* the CPU drew it, the GPU didn't: blue */
        } else if (grgb != 0 && crgb == 0) {
            extra++;
            sAbDiff[i] = 0xF800u;   /* the GPU drew it, the CPU didn't: red */
        } else {
            differ++;
            sAbDiff[i] = 0xFFE0u;   /* both, differently: yellow */
        }
        {
            int d;

            d = (int)(grgb & 31u) - (int)(crgb & 31u);
            if (d < 0) d = -d;
            dr += (unsigned)d;
            if ((unsigned)d > maxd) maxd = (unsigned)d;
            d = (int)((grgb >> 5) & 31u) - (int)((crgb >> 5) & 31u);
            if (d < 0) d = -d;
            dg += (unsigned)d;
            if ((unsigned)d > maxd) maxd = (unsigned)d;
            d = (int)((grgb >> 10) & 31u) - (int)((crgb >> 10) & 31u);
            if (d < 0) d = -d;
            db += (unsigned)d;
            if ((unsigned)d > maxd) maxd = (unsigned)d;
        }
    }
    /* The scene's polygons by mode (attribute bits 4-5), whether
     * translucent, and their alphas: what the GPU drew that the CPU's
     * picture hasn't is in here. */
    {
        unsigned modes[4] = {0, 0, 0, 0};
        unsigned translucent = 0, textured = 0;
        unsigned alphas[32] = {0};
        unsigned t;

        for (t = 0; t < scene->count && t < 4096; t++) {
            const NitroGx3dTriangle *tri = &scene->triangles[t];
            unsigned a = (tri->polygon_attr >> 16) & 31u;

            modes[(tri->polygon_attr >> 4) & 3u]++;
            translucent += NitroPort_Gx3dTriangleTranslucent(tri) != 0;
            textured += (tri->texture_param >> 26) != 0u;
            alphas[a]++;
        }
        /* (the scene's triangles, for offline study: written every time, so
         * the file ends with the frozen scene's) */
        {
            FILE *f = fopen(DATA_DIR "/ab-scene.txt", "w");

            if (f != NULL) {
                fprintf(f, "count %lu swap %lx\n", (unsigned long)scene->count,
                        (unsigned long)scene->swap_param);
                for (t = 0; t < scene->count && t < 4096; t++) {
                    const NitroGx3dTriangle *tri = &scene->triangles[t];
                    unsigned k;

                    fprintf(f, "%lu attr %08lx tex %08lx pltt %08lx",
                            (unsigned long)t, (unsigned long)tri->polygon_attr,
                            (unsigned long)tri->texture_param, (unsigned long)tri->palette_base);
                    for (k = 0; k < 3; k++) {
                        fprintf(f, " | %ld,%ld c%04x d%lu w%ld u%ld,%ld",
                                (long)tri->v[k].x, (long)tri->v[k].y, tri->v[k].color,
                                (unsigned long)tri->v[k].depth,
                                (long)tri->v[k].clip[3],
                                (long)tri->v[k].s, (long)tri->v[k].t);
                    }
                    fprintf(f, "\n");
                }
                fclose(f);
            }
        }
        /* The GPU's raw depth/stencil words, for offline study (the last
         * scene's; ab-depth.bin, the low 24 bits the depth, the stencil
         * above). */
        {
            const uint32_t *dwords = NitroPort_PicaLastDepth();
            FILE *f = fopen(DATA_DIR "/ab-depth.bin", "wb");

            if (f != NULL && dwords != NULL) {
                fwrite(dwords, 4, (size_t)SCREEN_W * SCREEN_H, f);
                fclose(f);
            }
        }
        NitroPort_Log("[ab] modes %u/%u/%u/%u transl %u tex %u; alphas 0:%u 1-30:%u 31:%u",
                      modes[0], modes[1], modes[2], modes[3], translucent, textured, alphas[0],
                      alphas[1] + alphas[2] + alphas[3] + alphas[4] + alphas[5] + alphas[6] + alphas[7] +
                      alphas[8] + alphas[9] + alphas[10] + alphas[11] + alphas[12] + alphas[13] +
                      alphas[14] + alphas[15] + alphas[16] + alphas[17] + alphas[18] + alphas[19] +
                      alphas[20] + alphas[21] + alphas[22] + alphas[23] + alphas[24] + alphas[25] +
                      alphas[26] + alphas[27] + alphas[28] + alphas[29] + alphas[30],
                      alphas[31]);
        /* The scene's distinct textures: their parameters (size, format),
         * palette, and how many triangles use each. */
        {
            uint32_t params[24], pals[24];
            unsigned uses[24], nparams = 0;
            unsigned t, u;
            extern unsigned char NitroPort_LcdcVram[];

            for (t = 0; t < scene->count && t < 4096; t++) {
                const NitroGx3dTriangle *tri = &scene->triangles[t];
                uint32_t p = tri->texture_param, pa = tri->palette_base;

                if (((p >> 26) & 7u) == 0u || ((p >> 26) & 7u) == 7u) {
                    continue;
                }
                for (u = 0; u < nparams; u++) {
                    if (params[u] == p && pals[u] == pa) {
                        uses[u]++;
                        break;
                    }
                }
                if (u == nparams && nparams < 24) {
                    params[nparams] = p;
                    pals[nparams] = pa;
                    uses[nparams] = 1;
                    nparams++;
                }
            }
            for (u = 0; u < nparams; u++) {
                NitroPort_Log("[ab] tex %08lx pltt %08lx: %ux%u fmt %lu, %u tris",
                              (unsigned long)params[u], (unsigned long)pals[u],
                              8u << ((params[u] >> 20) & 7u), 8u << ((params[u] >> 23) & 7u),
                              (unsigned long)((params[u] >> 26) & 7u), uses[u]);
            }
            /* The raw texel bytes and palettes for offline study: what the
             * game's VRAM held (through the mapped banks, as the rasterizer
             * reads them) when this scene was drawn. */
            {
                FILE *f = fopen(DATA_DIR "/ab-tex.txt", "w");

                if (f != NULL) {
                    NitroGx3dTexBanks banks;
                    unsigned t;

                    NitroPort_Gx3dMapTextureBanks(&banks);
                    for (t = 0; t < nparams; t++) {
                        unsigned fmt = (params[t] >> 26) & 7u;
                        unsigned w = 8u << ((params[t] >> 20) & 7u);
                        unsigned h = 8u << ((params[t] >> 23) & 7u);
                        unsigned base = (params[t] & 0xFFFFu) << 3;
                        const unsigned char *bank = banks.texture[(base >> 17) & 3u];
                        const unsigned char *palbank;
                        unsigned i, texels = w * h;

                        if (bank == NULL) bank = NitroPort_LcdcVram;
                        palbank = banks.palette[((pals[t] >> 4) & 0x1FFu) < 0x40 ? 0 : 0];
                        if (palbank == NULL) palbank = NitroPort_LcdcVram + 0x80000;
                        fprintf(f, "tex %08lx pltt %08lx %ux%u fmt %u base %x slot %u\n",
                                (unsigned long)params[t], (unsigned long)pals[t], w, h, fmt,
                                base, (base >> 17) & 3u);
                        if (fmt == 2) texels /= 4;
                        else if (fmt == 3) texels /= 2;
                        else if (fmt == 5) texels /= 4;
                        fprintf(f, "raw");
                        for (i = 0; i < texels && i < 65536; i++) {
                            if ((i & 31u) == 0) fprintf(f, "\n");
                            fprintf(f, " %02x", bank[(base + i) & 0x1FFFFu]);
                        }
                        fprintf(f, "\npal");
                        for (i = 0; i < (fmt == 4 ? 256u : 16u); i++) {
                            fprintf(f, " %04x",
                                    palbank[((pals[t] & 0x1FFFu) * 16u + i * 2u) & 0x3FFFu] |
                                    (palbank[((pals[t] & 0x1FFFu) * 16u + i * 2u + 1u) & 0x3FFFu] << 8));
                        }
                        fprintf(f, "\n");
                    }
                    fclose(f);
                }
            }
        }
    }
    {
        unsigned ri = 0, rawAt = 0;

        for (i = 0; i < SCREEN_W * SCREEN_H; i++) {
            if (sAbCpu[i] == 0) {
                rawAt = image[i];
                ri = i;
                break;
            }
        }
        /* (and one the CPU drew that the GPU left transparent) */
        {
            unsigned mi = 0, rawMiss = 0;

            for (i = 0; i < SCREEN_W * SCREEN_H; i++) {
                if (sAbCpu[i] != 0 && sAbGpuAlpha[i] == 0) {
                    rawMiss = image[i];
                    mi = i;
                    break;
                }
            }
            NitroPort_Log("[ab] scene %u tris (%u dropped): lit gpu %u cpu %u; missing %u extra %u differ %u same %u; "
                          "channels dr %u dg %u db %u, max delta %u; alpha diff %u, gpu transparent %u; "
                          "disp3dcnt %08lx clear %08lx serial %lu raw[%u]=%08lx miss[%u]=%08lx",
                          scene->count, scene->dropped, gpuLit, cpuLit, missing, extra, differ, same, dr, dg, db, maxd,
                          alphaDiff, gpuTransparent,
                          (unsigned long)scene->disp3dcnt,
                          (unsigned long)(scene->regs3d[0x30] | (scene->regs3d[0x31] << 8) | (scene->regs3d[0x32] << 16) |
                                          (scene->regs3d[0x33] << 24)),
                          (unsigned long)scene->serial,
                          ri, (unsigned long)rawAt, mi, (unsigned long)rawMiss);
        }
    }
    /* The GPU image's alpha, as greys (31 is white): where the GPU left
     * the picture transparent. */
    {
        unsigned j;

        for (j = 0; j < SCREEN_W * SCREEN_H; j++) {
            unsigned a = sAbGpuAlpha[j] * 255u / 31u;

            sAbDiff[j] = (uint16_t)((a >> 3) | ((a >> 3) << 5) | ((a >> 3) << 10));
        }
        Snap_WriteBmp(DATA_DIR "/ab-gpua-top.bmp", sAbDiff);
        for (j = 0; j < SCREEN_W * SCREEN_H; j++) {
            unsigned a = sAbCpuAlpha[j] * 255u / 31u;

            sAbDiff[j] = (uint16_t)((a >> 3) | ((a >> 3) << 5) | ((a >> 3) << 10));
        }
        Snap_WriteBmp(DATA_DIR "/ab-cpua-top.bmp", sAbDiff);
    }
    /* (put the difference map back for ab-diff-top.bmp) */
    {
        unsigned j;

        for (j = 0; j < SCREEN_W * SCREEN_H; j++) {
            uint16_t grgb = sAbGpu[j], crgb = sAbCpu[j];

            if (grgb == 0 && crgb != 0) {
                sAbDiff[j] = 0x001Fu;
            } else if (grgb != 0 && crgb == 0) {
                sAbDiff[j] = 0xF800u;
            } else if (grgb != crgb || sAbGpuAlpha[j] != sAbCpuAlpha[j]) {
                sAbDiff[j] = 0xFFE0u;
            } else {
                unsigned lum = (((crgb & 31u) + ((crgb >> 5) & 31u) + ((crgb >> 10) & 31u))) / 3u;

                sAbDiff[j] = (uint16_t)(lum | (lum << 5) | (lum << 10));
            }
        }
    }
    Snap_WriteBmp(DATA_DIR "/ab-cpu-top.bmp", sAbCpu);
    Snap_WriteBmp(DATA_DIR "/ab-gpu-top.bmp", sAbGpu);
    Snap_WriteBmp(DATA_DIR "/ab-diff-top.bmp", sAbDiff);
    /* Each compared scene's distinct textures rasterized alone by the CPU
     * rasterizer (once per scene serial): where each texture lands — the
     * lit-pixel count and the screen box. A pixel counts when its RGB
     * isn't 0 (the clear is 0x8000, so black drawn pixels are undercounted;
     * the white glow counts fully). */
    {
        static uint32_t sAbCoverSerial = 0xFFFFFFFFu;
        static NitroGx3dScene *sAbSceneCopy;
        uint32_t params[24], pals[24];
        unsigned uses[24], nparams = 0;
        unsigned t, u;

        if (sAbCoverSerial == scene->serial) {
            return;
        }
        if (sAbSceneCopy == NULL) {
            sAbSceneCopy = (NitroGx3dScene *)malloc(sizeof(NitroGx3dScene));
        }
        if (sAbSceneCopy == NULL) {
            NitroPort_Log("[ab] cover: no memory for the scene copy");
            return;
        }
        /* An empty scene (the pre-movie one) has no textures: cover the
         * next real scene instead. */
        if (scene->count == 0) {
            return;
        }
        sAbCoverSerial = scene->serial;
        for (t = 0; t < scene->count && t < 4096; t++) {
            const NitroGx3dTriangle *tri = &scene->triangles[t];
            uint32_t p = tri->texture_param, pa = tri->palette_base;

            if (((p >> 26) & 7u) == 0u || ((p >> 26) & 7u) == 7u) {
                continue;
            }
            for (u = 0; u < nparams; u++) {
                if (params[u] == p && pals[u] == pa) {
                    uses[u]++;
                    break;
                }
            }
            if (u == nparams && nparams < 24) {
                params[nparams] = p;
                pals[nparams] = pa;
                uses[nparams] = 1;
                nparams++;
            }
        }
        for (u = 0; u < nparams; u++) {
            unsigned kept = 0, lit = 0, i;
            int x0 = SCREEN_W, y0 = SCREEN_H, x1 = -1, y1 = -1;

            memcpy(sAbSceneCopy, scene, sizeof(*sAbSceneCopy));
            sAbSceneCopy->shadow_count = 0;
            for (t = 0; t < scene->count && t < 4096; t++) {
                if (scene->triangles[t].texture_param == params[u] &&
                    scene->triangles[t].palette_base == pals[u]) {
                    sAbSceneCopy->triangles[kept++] = scene->triangles[t];
                }
            }
            sAbSceneCopy->count = kept;
            sAbSceneCopy->dropped = 0;
            NitroPort_Gx3dRasterizeSceneAlpha(sAbSceneCopy, sAbCpu, sAbCpuAlpha, NULL);
            for (i = 0; i < SCREEN_W * SCREEN_H; i++) {
                if ((sAbCpu[i] & 0x7FFFu) != 0) {
                    int x = (int)(i % SCREEN_W), y = (int)(i / SCREEN_W);

                    lit++;
                    if (x < x0) x0 = x;
                    if (x > x1) x1 = x;
                    if (y < y0) y0 = y;
                    if (y > y1) y1 = y;
                }
            }
            NitroPort_Log("[ab] cover tex %08lx pltt %08lx: %u tris, %u px, box %d,%d..%d,%d",
                          (unsigned long)params[u], (unsigned long)pals[u], kept, lit,
                          x0, y0, x1, y1);
        }
    }
}
#endif

/* The game stopped itself (OS_Terminate, or the reset that isn't
 * implemented): write everything out and leave, as the DS would stop. */
void NitroPort_LogFlush(void)
{
    LogFlush();
}

/* (set by the game's thread, which then waits for good: the main thread
 * closes the program as from the HOME menu. exit() on the game's thread
 * closed the services under the other threads and took the console down,
 * 2026-12-05) */
static volatile int sGameTerminated;

void NitroPort_Terminate(void)
{
    extern void *NitroPort_TerminateCaller;
    uint32_t *sp = __builtin_frame_address(0);
    int i, found = 0;

    NitroPort_Log("[pokebw2] the game stopped (OS_Terminate from %p)", NitroPort_TerminateCaller);
    /* (the code addresses on the stack, the callers before it: addr2line
     * on the build's .elf names them) */
    for (i = 0; i < 512 && found < 24; i++) {
        uint32_t w = sp[i];

        if (w >= 0x00100000u && w < 0x01100000u && (w & 1u) == 0) {
            NitroPort_Log("[pokebw2]   stack +%03x: %08lx", i * 4, (unsigned long)w);
            found++;
        }
    }
    LogFlush();
    __atomic_store_n(&sGameTerminated, 1, __ATOMIC_SEQ_CST);
    for (;;) {
        svcSleepThread(1000000000LL);
    }
}

/* --------------------------------------------------------------- the sound */

/* The audio thread: 512 frames a buffer, four of them, as the DSP takes
 * them. It outranks the game, as it must keep up with the speaker. */
/* (62 ms queued, in steps of 7.8: the sound chip runs at most one step
 * ahead in a burst, which a music stream's refills have to keep up with;
 * 512-sample steps crackled on the console) */
#define AUDIO_FRAMES 256
/* (the output's samples a second: main sets it, before the sound starts) */
static int sSoundRateHz = 32768;
#define AUDIO_BUFFERS 8

static Thread sSoundThread;
static volatile int sSoundThreadRunning;

static int sNdspAvailable;
static int16_t *sSoundSamples;
static ndspWaveBuf sSoundBuf[AUDIO_BUFFERS];

static void SoundMain(void *arg)
{
    int16_t silent[AUDIO_FRAMES * 2];

    (void)arg;
    NitroPort_CrashHandlerHere();
    if (sNdspAvailable && NitroPortDsp_On()) {
        /* (an Old 3DS: the DS's channels on the DSP's voices, the driver
         * on its clock: port_sound_dsp.c) */
        NitroPortDsp_Run(&sSoundThreadRunning, sSoundBuf, AUDIO_BUFFERS, AUDIO_FRAMES);
        threadExit(0);
    }
    while (__atomic_load_n(&sSoundThreadRunning, __ATOMIC_ACQUIRE)) {
        if (sNdspAvailable) {
            int i, done = 0;

            for (i = 0; i < AUDIO_BUFFERS; i++) {
                done += sSoundBuf[i].status == NDSP_WBUF_DONE;
            }
            if (done == AUDIO_BUFFERS) {
                sAudioUnderruns++;
            }
            for (i = 0; i < AUDIO_BUFFERS; i++) {
                ndspWaveBuf *buf = &sSoundBuf[i];

                if (buf->status == NDSP_WBUF_FREE || buf->status == NDSP_WBUF_DONE) {
                    sAudioBuffers++;
#if PORT_DEBUG
                    u64 t = svcGetSystemTick();
#endif
                    NITRO_WHERE(6, "sound: renders");
                    NitroPort_SoundRender((int16_t *)buf->data_vaddr, AUDIO_FRAMES);
                    NITRO_WHERE(6, "sound: hands the buffer over");
#if PORT_DEBUG
                    sProbeSum[6] += svcGetSystemTick() - t;
                    sProbeName[6] = "sound";
#endif
                    DSP_FlushDataCache(buf->data_vaddr, AUDIO_FRAMES * 4);
                    ndspChnWaveBufAdd(0, buf);
                }
            }
            NITRO_WHERE(6, "sound: sleeps 1 ms");
            svcSleepThread(1000000LL);
        } else {
            /* Even without dspfirm.cdc, drive the sequencer and release its
             * commands from real audio time. */
#if PORT_DEBUG
            u64 t = svcGetSystemTick();
#endif
            NitroPort_SoundRender(silent, AUDIO_FRAMES);
#if PORT_DEBUG
            sProbeSum[6] += svcGetSystemTick() - t;
            sProbeName[6] = "sound";
#endif
            svcSleepThread((s64)AUDIO_FRAMES * 1000000000LL / sSoundRateHz);
        }
    }
    threadExit(0);
}

static void StartSound(s32 priority)
{
    /* (PORT_SOUND=0 in env.txt: no DSP at all, for testing) */
    Result result = getenv("PORT_SOUND") != NULL && atoi(getenv("PORT_SOUND")) == 0 ? -1 : ndspInit();
    int i;

    if (R_SUCCEEDED(result)) {
        sSoundSamples = linearAlloc(AUDIO_BUFFERS * AUDIO_FRAMES * 4);
        if (sSoundSamples == NULL) {
            NitroPort_Log("[audio] not enough linear memory for the DSP buffers; no output");
            ndspExit();
        } else {
            sNdspAvailable = 1;
            ndspSetOutputMode(NDSP_OUTPUT_STEREO);
            ndspChnReset(0);
            ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
            ndspChnSetRate(0, (float)sSoundRateHz);
            ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
            for (i = 0; i < AUDIO_BUFFERS; i++) {
                memset(&sSoundBuf[i], 0, sizeof(sSoundBuf[i]));
                sSoundBuf[i].data_vaddr = &sSoundSamples[i * AUDIO_FRAMES * 2];
                sSoundBuf[i].nsamples = AUDIO_FRAMES;
            }
            NitroPort_Log("[audio] NDSP stereo at %d Hz", sSoundRateHz);
            {
                /* The DS's channels on the DSP's voices as an Old 3DS,
                 * where the CPU's mixing was 6.5-12 ms a frame of core 1
                 * (2026-12-14). PORT_SND_DSP=0/1 (debug builds): off, or
                 * on as a New 3DS too. */
                const char *v = getenv("PORT_SND_DSP");
                int want = v != NULL ? atoi(v) != 0 : O3dsMode();

                if (want && !NitroPortDsp_Init()) {
                    NitroPort_Log("[snddsp] not enough linear memory: the CPU mixes the sound");
                }
            }
        }
    } else {
        NitroPort_Log("[audio] the DSP firmware is missing (sdmc:/3ds/dspfirm.cdc): the sequencer runs "
                      "without speaker output");
    }
    __atomic_store_n(&sSoundThreadRunning, 1, __ATOMIC_RELEASE);
    /* On the system core (core 1, a share of it granted), beside the game
     * rather than preempting it on core 0: the sound driver's mixing was
     * time taken out of the game's frame. Core 0 if the share is refused. */
    sSoundThread = NULL;
    if (Core1Allowed() && R_SUCCEEDED(APT_SetAppCpuTimeLimit(80))) {
        sSoundThread = threadCreate(SoundMain, NULL, 64 * 1024, priority - 2, 1, false);
    }
    if (sSoundThread == NULL) {
        sSoundThread = threadCreate(SoundMain, NULL, 64 * 1024, priority - 2, 0, false);
    } else {
        NitroPort_Log("[audio] the audio thread is on core 1");
    }
    if (sSoundThread == NULL) {
        __atomic_store_n(&sSoundThreadRunning, 0, __ATOMIC_RELEASE);
        NitroPort_Log("[audio] couldn't start the audio thread");
    }
}

/* ------------------------------------------------------- the geometry thread */

/* The DS's geometry engine on a core of its own (core 2, a New 3DS's, which
 * runs beside the game's on the console and in Azahar): the game's thread
 * decodes its commands, keeps the matrices it reads back, and hands the
 * rest on through the engine's ring (port_gx3d.c's threaded path); the
 * thread does the vertices, the polygons and the scenes. On core 0 with the
 * game it was most of the frame. PORT_GX3D_THREAD=0 in env.txt keeps it on
 * the game's thread (debug builds). */
static LightEvent sGxWakeWorker, sGxWakeProducer;
static volatile int sGxRunning;
static Thread sGxThread;

static void GxWaitWorker(void *context)
{
    (void)context;
    LightEvent_Wait(&sGxWakeWorker);
}

static void GxWakeWorker(void *context)
{
    (void)context;
    LightEvent_Signal(&sGxWakeWorker);
}

static void GxWaitProducer(void *context)
{
    (void)context;
    LightEvent_Wait(&sGxWakeProducer);
}

static void GxWakeProducer(void *context)
{
    (void)context;
    LightEvent_Signal(&sGxWakeProducer);
}

static uint64_t GxTicks(void *context)
{
    (void)context;
    return svcGetSystemTick();
}

static void GxThreadMain(void *arg)
{
    (void)arg;
    NitroPort_CrashHandlerHere();
#if PORT_DEBUG
    sProfGeoTls = ProfTls();
#endif
    NitroPort_Gx3dThreadMain(&sGxRunning);
}

/* The geometry thread's second stage (NitroPort_Gx3dStartStageB): each
 * polygon's clipping, screen positions, culling and triangles, behind the
 * vertices, on core 1 (beside the sound and the display's helper there). */
static LightEvent sGxStageBWake;
static Thread sGxStageBThread;

static void GxStageBWait(void)
{
    LightEvent_Wait(&sGxStageBWake);
}

static void GxStageBWake(void)
{
    LightEvent_Signal(&sGxStageBWake);
}

static void GxStageBMain(void *arg)
{
    (void)arg;
    NitroPort_CrashHandlerHere();
    NitroPort_Gx3dStageBMain(&sGxRunning);
}

static void StartGeometryStageB(s32 priority)
{
    /* (PORT_GX3D_STAGEB=0 in env.txt keeps it all on the geometry thread,
     * debug builds) */
#if PORT_DEBUG
    if (getenv("PORT_GX3D_STAGEB") != NULL && atoi(getenv("PORT_GX3D_STAGEB")) == 0) {
        NitroPort_Log("[gx3d] no second stage (PORT_GX3D_STAGEB=0)");
        return;
    }
#endif
    if (sGxThread == NULL) {
        return;
    }
    LightEvent_Init(&sGxStageBWake, RESET_ONESHOT);
    /* (core 3 by default, below the display thread there: it takes what
     * the display leaves; as an Old 3DS core 0, below the game's thread,
     * leaving core 1 to the geometry thread: walking in the field, the new
     * 3D pictures 14.1 -> 17.4 a second, the gaps of 5 V-blanks or more 31%
     * -> 14%, the game 44.5 -> 46.8 frames a second (the console, Old 3DS
     * mode, 2026-12-28; it was core 1). PORT_GX3D_STAGEB_CORE=N, debug
     * builds) */
    {
        int core = O3dsMode() ? 0 : 3;
        s32 prio = priority + 1;

#if PORT_DEBUG
        if (getenv("PORT_GX3D_STAGEB_CORE") != NULL) {
            core = atoi(getenv("PORT_GX3D_STAGEB_CORE"));
        }
#endif
        if (core == 1) {
            prio = priority - 1;
        }
        sGxStageBThread = threadCreate(GxStageBMain, NULL, 64 * 1024, prio, core, false);
    }
    if (sGxStageBThread != NULL) {
        NitroPort_Gx3dStartStageB(GxStageBWait, GxStageBWake);
        NitroPort_Log("[gx3d] the geometry's second stage is on its own thread");
    }
}

/* (the program's close, the game's thread parked and the GPU's parked
 * between frames) The worker threads ended before exit(): the geometry
 * and its second stage, engine B's background drawing, the 3D's helpers.
 * As an Old 3DS most are on core 1. Left running into exit(), now and then
 * one never ended, and the process with it: its image (code, data and the
 * 32 MB of statics, 39.5 MB) stayed taken, the next launch had 23.9 + 23.9
 * MB instead of 54.6 + 32 and its graphics were garbled, until the console
 * restarted (three times in one evening, 2026-12-28; no network used). Each
 * is told to end, woken and waited for; one that doesn't is logged. */
static void StopWorkerThreads(void)
{
    extern int NitroPort_PicaStopHelpers(int timeoutMs);
    const char *geo = "none", *stageB = "none", *lower = "none";
    int helpers;

    if (sGxThread != NULL) {
        __atomic_store_n(&sGxRunning, 0, __ATOMIC_SEQ_CST);
        GxWakeWorker(NULL);
        if (sGxStageBThread != NULL) {
            GxStageBWake();
        }
        if (R_SUCCEEDED(threadJoin(sGxThread, 500000000ULL))) {
            threadFree(sGxThread);
            sGxThread = NULL;
            geo = "ended";
        } else {
            geo = "STILL RUNNING";
        }
        if (sGxStageBThread != NULL) {
            GxStageBWake();
            if (R_SUCCEEDED(threadJoin(sGxStageBThread, 500000000ULL))) {
                threadFree(sGxStageBThread);
                sGxStageBThread = NULL;
                stageB = "ended";
            } else {
                stageB = "STILL RUNNING";
            }
        }
    }
    if (sSubAsync != NULL) {
        __atomic_store_n(&sSubAsyncQuit, 1, __ATOMIC_SEQ_CST);
        LightEvent_Signal(&sSubAsyncGo);
        if (R_SUCCEEDED(threadJoin(sSubAsync, 500000000ULL))) {
            threadFree(sSubAsync);
            sSubAsync = NULL;
            lower = "ended";
        } else {
            lower = "STILL RUNNING";
        }
    }
    helpers = NitroPort_PicaStopHelpers(500);
    NitroPort_Log("[pokebw2] closing: the worker threads: geometry %s, its second stage %s, the lower screen's %s, "
                  "the 3D's helpers %s",
                  geo, stageB, lower, helpers <= 0 ? "ended" : "STILL RUNNING");
}

/* ---------------------------------------------------------- the read-ahead
 * The music streams' refills (the sound driver's replies, on the game's
 * thread) read the sound archive a piece at a time; a piece the pack's
 * memory doesn't have was a read of the SD card, 14-21 ms in the frame's
 * handoff wait (2026-11-27, the Kyurem benchmark: the late frames). After
 * each read of a big file this thread reads the next part into the pack's
 * memory, so the game's next read finds it. */
/* (nitro_port_fs.h needs the SDK's headers; its read-ahead part) */
void NitroPort_PakPrefetch(uint32_t id, uint32_t offset, uint32_t size);
int NitroPort_PakKeepFill(void);
static volatile int sKeepWanted;
int NitroPort_PakResidentFill(void);
/* (port_fs.c's resident set: the heap's free bytes) */
uint64_t NitroPort_HeapFree(void)
{
    extern u32 __ctru_heap_size;
    struct mallinfo mi = mallinfo();

    return mi.uordblks < __ctru_heap_size ? (uint64_t)(__ctru_heap_size - mi.uordblks) : 0;
}
static volatile int sResidentWanted;


enum { PREFETCH_BYTES = 32 * 1024, PREFETCH_MIN_FILE = 8 * 1024 * 1024 };
static LightLock sPakLock;
static LightEvent sPrefetchGo;
static volatile uint32_t sPrefetchId, sPrefetchAt, sPrefetchLastId, sPrefetchLastEnd;
static volatile int sPrefetchOn, sPrefetchWanted;
/* (nitro_port_fs.h) A stream to keep whole: filled by this thread. */
void NitroPort_PakKeepStart(void)
{
    if (sPrefetchOn) {
        sKeepWanted = 1;
        LightEvent_Signal(&sPrefetchGo);
    }
}

/* (nitro_port_fs.h) The resident set planned: filled by this thread, after
 * a stream to keep and between read-aheads. */
void NitroPort_PakResidentStart(void)
{
    if (sPrefetchOn) {
        sResidentWanted = 1;
        LightEvent_Signal(&sPrefetchGo);
    }
}

static Thread sPrefetchThread;

void NitroPort_PakLock(void)
{
    if (!sPrefetchOn) {
        return;
    }
    if (threadGetCurrent() != sPrefetchThread) {
        /* (another thread, the game's mostly: the fill backs off while
         * it reads, and its wait counted) */
        u64 t0 = svcGetSystemTick(), d;

        sPakGameWanted = t0;
        LightLock_Lock(&sPakLock);
        d = svcGetSystemTick() - t0;
        sPakGameWaitTicks += d;
        if (d > sPakGameWaitMax) {
            sPakGameWaitMax = d;
        }
        return;
    }
    LightLock_Lock(&sPakLock);
}

/* (port_fs.c) The kept stream's own lock: see there. */
static LightLock sKeepLock;
void NitroPort_KeepLock(void)
{
    if (sPrefetchOn) {
        LightLock_Lock(&sKeepLock);
    }
}

void NitroPort_KeepUnlock(void)
{
    if (sPrefetchOn) {
        LightLock_Unlock(&sKeepLock);
    }
}

/* (port_fs.c) A read of the game's outside the kept stream: when. */
static volatile u64 sPakOtherWanted;
void NitroPort_PakNoteRead(int stream)
{
    if (!stream) {
        sPakOtherWanted = svcGetSystemTick();
    }
}

/* (the read-ahead thread) While the game has read the pack in the last
 * 100 ms (a load: its reads come in bursts), the fill waits: a piece is
 * ~8 ms on the SD card, and the game's reads, even those from memory,
 * would wait for it under the lock. FALSE if more urgent work came. A
 * stream's fill doesn't wait for the stream's own reads, which it serves:
 * the stream player reads ~270 times a second while it plays, and waiting
 * for those the title's 14 MB took 115 s to fill, not 4, every refill read
 * from the card meanwhile (~10 ms each, 2026-12-03). */
static int PakFillWaitQuiet(int forStream)
{
    int backed = 0;

    while (svcGetSystemTick() - (forStream ? sPakOtherWanted : sPakGameWanted) < SYSCLOCK_ARM11 / 10) {
        if (sKeepWanted || (!forStream && sPrefetchWanted)) {
            return 0;
        }
        if (!backed) {
            backed = 1;
            sPakBackoffs++;
        }
        svcSleepThread(10 * 1000 * 1000);
    }
    return 1;
}

void NitroPort_PakUnlock(void)
{
    if (sPrefetchOn) {
        LightLock_Unlock(&sPakLock);
    }
}

void NitroPort_PakReadDone(uint32_t id, uint32_t end, uint32_t fileSize)
{
    if (!sPrefetchOn || fileSize < PREFETCH_MIN_FILE) {
        return;
    }
    /* (the part after it, once: a read inside what was read ahead asks
     * for nothing new until it passes the half) */
    if (id == sPrefetchLastId && end + PREFETCH_BYTES / 2 <= sPrefetchLastEnd) {
        return;
    }
    sPrefetchId = id;
    sPrefetchAt = end;
    sPrefetchLastId = id;
    sPrefetchLastEnd = end + PREFETCH_BYTES;
    sPrefetchWanted = 1;
    LightEvent_Signal(&sPrefetchGo);
}

static void PrefetchMain(void *arg)
{
    (void)arg;
    NitroPort_CrashHandlerHere();
    for (;;) {
        uint32_t id, at;

        LightEvent_Wait(&sPrefetchGo);
        /* (a stream to keep: a piece at a time, the lock let go between
         * them, so a read of the game's waits at most for one) */
        if (sKeepWanted) {
            u64 t0 = svcGetSystemTick();
            unsigned pieces = 0;

            sKeepWanted = 0;
            /* (backing off while the game reads, as the resident set's) */
            while (PakFillWaitQuiet(1) && NitroPort_PakKeepFill()) {
                pieces++;
                if (sKeepWanted) {
                    break;   /* (another stream since: its turn) */
                }
            }
            NitroPort_Log("[pak] the stream kept in memory: %u pieces in %lu ms", pieces + 1,
                          (unsigned long)((svcGetSystemTick() - t0) / (SYSCLOCK_ARM11 / 1000)));
            if (sKeepWanted) {
                LightEvent_Signal(&sPrefetchGo);
            }
        }
        if (sResidentWanted && !sKeepWanted) {
            /* (a piece at a time; a stream to keep or a read-ahead the
             * game asked for since goes first, then this goes on) */
            static u64 resT0;
            static unsigned resPieces;

            if (resT0 == 0) {
                resT0 = svcGetSystemTick();
            }
            while (!sKeepWanted && !sPrefetchWanted && PakFillWaitQuiet(0) && NitroPort_PakResidentFill()) {
                resPieces++;
            }
            if (!sKeepWanted && !sPrefetchWanted) {
                sResidentWanted = 0;
                NitroPort_Log("[pak] the resident set read: %u pieces, %lu ms after it started", resPieces,
                              (unsigned long)((svcGetSystemTick() - resT0) / (SYSCLOCK_ARM11 / 1000)));
            } else {
                LightEvent_Signal(&sPrefetchGo);   /* (back to it after) */
            }
        }
        if (!sPrefetchWanted) {
            continue;
        }
        sPrefetchWanted = 0;
        id = sPrefetchId;
        at = sPrefetchAt;
        NitroPort_PakPrefetch(id, at, PREFETCH_BYTES);
        sPrefetchDone++;
    }
}

#if PORT_DEBUG
/* PORT_STALL_WATCH (debug builds, on unless 0): a thread above every other
 * on core 0 wakes every 4 ms. When the display has finished a frame and
 * the game, waiting for it, hasn't woken 20 ms later, it logs where each of
 * the port's threads is ([stall]); when it wakes late itself, the core was
 * held by something above it (the system), and it says so. */
/* (stopped and joined when the program closes: left running, it woke after
 * exit() had freed its stack and took the console down, closing from the
 * HOME menu, 2026-12-03) */
extern void NitroPort_SoundAlarmDump(void);
static Thread sStallWatch;
static volatile int sStallWatchStop;

/* (debug builds) A thread on each of cores 1-3 at the watch's priority,
 * waking every 10 ms: how late each woke at most, and when, for the
 * [stall] lines: whether a stall of core 0 held the other cores too (the
 * 0.9 s freeze at the replay's frame ~2205, the watch on core 0 late by 0.8
 * s, 2026-12-03) */
static Thread sCoreWatch[4];
static volatile u64 sCoreLateMax[4], sCoreLateAt[4];
static void CoreWatchMain(void *arg)
{
    int core = (int)(uintptr_t)arg;
    u64 prev = svcGetSystemTick();

    while (!sStallWatchStop) {
        u64 now, late;

        svcSleepThread(10000000LL);
        now = svcGetSystemTick();
        late = now - prev > SYSCLOCK_ARM11 / 100 ? now - prev - SYSCLOCK_ARM11 / 100 : 0;
        if (late > sCoreLateMax[core]) {
            sCoreLateMax[core] = late;
            sCoreLateAt[core] = now;
        }
        prev = now;
    }
}

static void CoreWatchReport(const char *why)
{
    int c;

    for (c = 1; c < 4; c++) {
        if (sCoreWatch[c] != NULL) {
            u64 now = svcGetSystemTick();

            NitroPort_Log("[stall]   core %d's watch (%s): at most %lu us late, %lu ms ago", c, why,
                          (unsigned long)(sCoreLateMax[c] / (SYSCLOCK_ARM11 / 1000000)),
                          (unsigned long)(sCoreLateAt[c] != 0 ? (now - sCoreLateAt[c]) / (SYSCLOCK_ARM11 / 1000) : 0));
            sCoreLateMax[c] = 0;
        }
    }
}

static void StallWatchMain(void *arg)
{
    static int logged;
    u64 lastIdle = 0, prev = svcGetSystemTick();

    (void)arg;
    while (!sStallWatchStop) {
        u64 now, idle, wake, hook;

        /* (its sleep alone measured: the time it logged in before, a log
         * waiting on the SD card, read as the core held, 2026-12-03) */
        prev = svcGetSystemTick();
        svcSleepThread(4000000LL);
        now = svcGetSystemTick();
        if (now - prev > SYSCLOCK_ARM11 / 50 && logged < 40) {
            logged++;
            NitroPort_Log("[stall] the watch woke %lu us late (core 0 held above priority 0x18)",
                          (unsigned long)((now - prev) / (SYSCLOCK_ARM11 / 1000000)) - 4000u);
            CoreWatchReport("since the last report");
        }
        prev = now;
        idle = sTickIdle;
        wake = sTickWake;
        hook = sTickHook;
        {
            /* (the game inside one frame for 100 ms, waiting on something:
             * where each thread is, once a frame that long, and the sound's
             * alarms) */
            static u64 toldHook;
            static int toldLong;

            if (hook != 0 && hook != toldHook && now - hook > SYSCLOCK_ARM11 / 10 && toldLong < 30) {
                int w;

                toldHook = hook;
                toldLong++;
                NitroPort_Log("[stall] the game 100 ms in one frame (frame %lu); the threads:", (unsigned long)sFrame);
                for (w = 0; w < 8; w++) {
                    if (NitroPort_Where[w] != NULL) {
                        NitroPort_Log("[stall]   %d: %s", w, NitroPort_Where[w]);
                    }
                }
                NitroPort_SoundAlarmDump();
                CoreWatchReport("the stall's");
            }
            {
                /* (300 ms: the threads' stacks scanned too, where the game's
                 * code is; a loop in it starved the console before the 3 s
                 * report, the C-Gear's help screen, 2026-12-05) */
                static u64 toldDump;
                static int dumps;

                if (hook != 0 && hook != toldDump && now - hook > SYSCLOCK_ARM11 / 3 && dumps < 10) {
                    toldDump = hook;
                    dumps++;
                    NitroPort_Log("[stall] 300 ms in one frame (frame %lu): the stacks", (unsigned long)sFrame);
                    NitroPort_ThreadDump();
                    LogFlush();
                }
            }
        }
        {
            /* (the game inside one frame for 3 s: frozen. Where its threads
             * are, their stacks scanned, and the log written out from here:
             * a game thread spinning on core 0 starves the main loop, which
             * writes it otherwise, and the network console) */
            static u64 dumpedHook;
            static u64 lastFlush;
            extern void NitroPort_ThreadDump(void);

            if (hook != 0 && now - hook > 3 * SYSCLOCK_ARM11) {
                if (hook != dumpedHook) {
                    dumpedHook = hook;
                    NitroPort_Log("[stall] the game frozen 3 s in frame %lu: its threads and stacks", (unsigned long)sFrame);
                    NitroPort_ThreadDump();
                }
                if (now - lastFlush > 2 * SYSCLOCK_ARM11) {
                    lastFlush = now;
                    LogFlush();
                }
            }
        }
        if (idle > wake && hook > wake && idle != lastIdle && now - idle > SYSCLOCK_ARM11 / 50 && logged < 40) {
            int w;

            lastIdle = idle;
            logged++;
            NitroPort_Log("[stall] the game not woken %lu us after the display's frame (frame %lu); the threads:",
                          (unsigned long)((now - idle) / (SYSCLOCK_ARM11 / 1000000)), (unsigned long)sFrame);
            for (w = 0; w < 8; w++) {
                if (NitroPort_Where[w] != NULL) {
                    NitroPort_Log("[stall]   %d: %s", w, NitroPort_Where[w]);
                }
            }
        }
    }
}

static void StartStallWatch(void)
{
    if (getenv("PORT_STALL_WATCH") != NULL && atoi(getenv("PORT_STALL_WATCH")) == 0) {
        return;
    }
    sStallWatch = threadCreate(StallWatchMain, NULL, 8 * 1024, 0x18, 0, false);
    /* (the cores' watches, CoreWatchMain, on with PORT_CORE_WATCH=1 only:
     * two threads more, and the process's threads ran out at the title,
     * 2026-12-03) */
    if (getenv("PORT_CORE_WATCH") != NULL && atoi(getenv("PORT_CORE_WATCH")) != 0) {
        int c;

        for (c = 1; c < 4; c++) {
            sCoreWatch[c] = threadCreate(CoreWatchMain, (void *)(uintptr_t)c, 4 * 1024, 0x18, c, false);
        }
    }
    if (sStallWatch == NULL) {
        NitroPort_Log("[stall] no watch");
    }
}

static void StopStallWatch(void)
{
    if (sStallWatch != NULL) {
        sStallWatchStop = 1;
        threadJoin(sStallWatch, 100000000ULL);
        threadFree(sStallWatch);
        sStallWatch = NULL;
    }
    {
        int c;

        for (c = 1; c < 4; c++) {
            if (sCoreWatch[c] != NULL) {
                threadJoin(sCoreWatch[c], 100000000ULL);
                threadFree(sCoreWatch[c]);
                sCoreWatch[c] = NULL;
            }
        }
    }
}
#endif

static void StartPrefetch(s32 priority)
{
#if PORT_DEBUG
    if (getenv("PORT_PAK_PREFETCH") != NULL && atoi(getenv("PORT_PAK_PREFETCH")) == 0) {
        NitroPort_Log("[pak] no read-ahead (PORT_PAK_PREFETCH=0)");
        return;
    }
#endif
    LightLock_Init(&sPakLock);
    LightLock_Init(&sKeepLock);
    LightEvent_Init(&sPrefetchGo, RESET_ONESHOT);
    /* (below the game's and the GPU's on core 0: it mostly waits for the
     * card) */
    sPrefetchThread = threadCreate(PrefetchMain, NULL, 16 * 1024, priority + 2, 0, true);
    if (sPrefetchThread == NULL) {
        NitroPort_Log("[pak] couldn't start the read-ahead");
        return;
    }
    sPrefetchOn = 1;
    NitroPort_Log("[pak] the sound archive's reads are read ahead (32 KB)");
}

/* (StartGeometryThread: the geometry thread below the game's, an Old 3DS;
 * sGxBelowNow: as it is now, GxPlaceForScenes) */
static int sGxBelow, sGxBelowNow;
static s32 sGxBasePriority;
static Thread sGpuThread;

/* (the frame hook, an Old 3DS) The geometry thread below the game's while
 * the game makes a scene every other frame (the field), above it while it
 * makes one every frame (a battle): there the game reads matrices back 8
 * times a frame (its skinning), each waiting for the geometry to catch up,
 * 575 ms of waits in 60 frames with it below, and the 3D's drawing thread,
 * below both, hardly ran: the battle's 3D a picture every few seconds
 * (2026-12-11). With it above, a battle as it was. */
/* (and above it for 2 s after a scene was left out for its being behind:
 * below the game's, it got no time at all in Floccesy Town, whose drifting
 * sprites had engine A drawn again every other frame, 27 ms each, and the
 * 3D stayed frozen until the player left, 2026-12-11) */
static void GxPlaceForScenes(void)
{
    extern int NitroPort_Gx3dScenesEveryFrame(void);
    extern uint32_t NitroPort_Gx3dBehindLeftOut(void);
    static uint32_t sLastBehind;
    static unsigned sAboveFor, sHold = 120, sBelowFrames;
    uint32_t behind;
    int below;

    if (!sGxBelow || sGxThread == NULL) {
        return;
    }
    behind = NitroPort_Gx3dBehindLeftOut();
    if (behind != sLastBehind) {
        sLastBehind = behind;
        /* (behind again soon after it went back below: twice as long
         * above, up to a minute, rather than a hitch every 2 s; 10 s below
         * without it, back to 2 s) */
        if (sGxBelowNow && sBelowFrames < 600 && sHold < 3600) {
            sHold *= 2;
        }
        sAboveFor = sHold;
    } else if (sAboveFor > 0) {
        sAboveFor--;
    }
    if (sGxBelowNow && ++sBelowFrames >= 600) {
        sHold = 120;
    }
    below = !NitroPort_Gx3dScenesEveryFrame() && sAboveFor == 0;
    if (below == sGxBelowNow) {
        return;
    }
    sGxBelowNow = below;
    sBelowFrames = 0;
    svcSetThreadPriority(threadGetHandle(sGxThread), below ? sGxBasePriority + 1 : sGxBasePriority - 1);
    GpuThreadPlace();
    NitroPort_Log("[gx3d] the geometry thread %s the game's (scenes every %s frame%s)", below ? "below" : "above",
                  NitroPort_Gx3dScenesEveryFrame() ? "" : "other", sAboveFor > 0 ? "; behind, a scene left out" : "");
}

/* The 3D's drawing thread's priority: below the geometry thread, whose
 * scenes it draws (and so below the game's while that one is); or, with
 * sGpuFirst (an Old 3DS), above both: there, the lowest on core 0, it had
 * what the game and the geometry left, ~8% of the core, and drew 23% of
 * the field's scenes, the game at 52 frames a second; above them, 98%, the
 * game at 45, the walk much smoother (the user, Route 19, 2026-12-11). */
static void GpuThreadPlace(void)
{
    if (sGpuThread == NULL || sGxBasePriority == 0) {
        return;
    }
    svcSetThreadPriority(threadGetHandle(sGpuThread), sGpuFirst ? sGxBasePriority - 2
                                                    : sGxBelowNow ? sGxBasePriority + 2 : sGxBasePriority + 1);
}

static void StartGeometryThread(s32 priority)
{
    NitroGx3dThreadOps ops;
    int core;

#if PORT_DEBUG
    if (getenv("PORT_GX3D_THREAD") != NULL && atoi(getenv("PORT_GX3D_THREAD")) == 0) {
        NitroPort_Log("[gx3d] the geometry stays on the game's thread (PORT_GX3D_THREAD=0)");
        return;
    }
#endif
    LightEvent_Init(&sGxWakeWorker, RESET_ONESHOT);
    LightEvent_Init(&sGxWakeProducer, RESET_ONESHOT);
    memset(&ops, 0, sizeof(ops));
    ops.wait_worker = GxWaitWorker;
    ops.wake_worker = GxWakeWorker;
    ops.wait_producer = GxWaitProducer;
    ops.wake_producer = GxWakeProducer;
    ops.ticks = GxTicks;
    ops.keep_every_scene = 0;
#if PORT_DEBUG
    /* PORT_GX3D_KEEP=1: the game waits for the thread rather than a scene
     * being left out (every scene drawn; the frame rate the thread's) */
    if (getenv("PORT_GX3D_KEEP") != NULL && atoi(getenv("PORT_GX3D_KEEP")) != 0) {
        ops.keep_every_scene = 1;
    }
    if (getenv("PORT_GX3D_BEHIND") != NULL) {
        extern int NitroPort_Gx3dSkipBehind;

        NitroPort_Gx3dSkipBehind = atoi(getenv("PORT_GX3D_BEHIND"));
    }
    /* PORT_GX3D_GROUPS=0: the draw groups' cache off (port_gx3d.c), an A/B */
    if (getenv("PORT_GX3D_GROUPS") != NULL && atoi(getenv("PORT_GX3D_GROUPS")) == 0) {
        extern int NitroPort_Gx3dGroupCache;

        NitroPort_Gx3dGroupCache = 0;
        NitroPort_Log("[gx3d] the draw groups' cache off (PORT_GX3D_GROUPS=0)");
    }
    /* PORT_GPU_WBUFFER=0: the GPU path left out of W-buffered scenes again
     * (port_gx3d.c), an A/B */
    if (getenv("PORT_GPU_WBUFFER") != NULL && atoi(getenv("PORT_GPU_WBUFFER")) == 0) {
        extern int NitroPort_Gx3dGpuWBuffer;

        NitroPort_Gx3dGpuWBuffer = 0;
        NitroPort_Log("[gx3d] the GPU path left out of W-buffered scenes (PORT_GPU_WBUFFER=0)");
    }
    /* PORT_GX3D_SEEN=N: a draw group in view tested again every N scenes
     * (1 every scene, as before; port_gx3d.c), an A/B */
    if (getenv("PORT_GX3D_SEEN") != NULL) {
        extern int NitroPort_Gx3dSeenRetest;

        NitroPort_Gx3dSeenRetest = atoi(getenv("PORT_GX3D_SEEN"));
        NitroPort_Log("[gx3d] groups in view tested every %d scenes (PORT_GX3D_SEEN)", NitroPort_Gx3dSeenRetest);
    }
    /* PORT_GX3D_RBDRAIN=1: the game's matrix read-backs wait for the
     * geometry thread again (port_gx3d.c), an A/B */
    if (getenv("PORT_GX3D_RBDRAIN") != NULL && atoi(getenv("PORT_GX3D_RBDRAIN")) == 1) {
        extern int NitroPort_Gx3dReadbackDrain;

        NitroPort_Gx3dReadbackDrain = 1;
        NitroPort_Log("[gx3d] matrix read-backs drain the geometry thread (PORT_GX3D_RBDRAIN=1)");
    }
#endif
    sGxRunning = 1;
    NitroPort_Gx3dStartThread(&ops);
    {
        /* An Old 3DS: below the game's thread, which it shares core 0 with.
         * Above it, it worked out each scene (about 15 ms in the field) in
         * the frame the game made it in: that frame took 24-33 ms, the next
         * under 8, the pictures came unevenly and every few seconds the two
         * ran past two V-blanks, the walk hitching (2026-12-11). Below it,
         * it works in the game's waits for the V-blank, the game's frames
         * even, the 3D a frame later; and the game still waits for it where
         * it must (room in the ring, a read-back). PORT_GX3D_BELOW=0, debug
         * builds: above it, as on a New 3DS. */
        int below = O3dsMode();

#if PORT_DEBUG
        if (getenv("PORT_GX3D_BELOW") != NULL) {
            below = atoi(getenv("PORT_GX3D_BELOW")) != 0;
        }
#endif
        sGxBelow = below;
        sGxBasePriority = priority;
        sGxBelowNow = below;
        if (below) {
            priority += 2;   /* (the thread at the game's + 1; the 3D's drawing one below it, StartGpuThread) */
        }
        NitroPort_Log("[gx3d] the geometry thread %s the game's%s", below ? "below" : "above",
                      below ? " while scenes come every other frame (a battle's every frame: above)" : "");
    }
    if (getenv("PORT_GX3D_CORE") != NULL) {
        int want = atoi(getenv("PORT_GX3D_CORE"));

        sGxThread = threadCreate(GxThreadMain, NULL, 64 * 1024, priority - 1, want, false);
        if (sGxThread != NULL) {
            NitroPort_Log("[gx3d] the geometry thread is on core %d (PORT_GX3D_CORE)", want);
            return;
        }
    }
    /* An Old 3DS: core 1, beside the game's core 0, now that the sound
     * there is the DSP's (port_sound_dsp.c: its mix was 8 ms a frame of
     * core 1, and with it the geometry on core 1 dropped scenes,
     * 2026-12-10). On the console: the field 37.6 -> 52-54 frames a
     * second (frames over 33 ms 45% -> 15-17%), battles 27.4 -> 31
     * (2026-12-16). PORT_GX3D_CORE=0 (debug builds): core 0, as before. */
    if (O3dsMode() && Core1Allowed()) {
        sGxThread = threadCreate(GxThreadMain, NULL, 64 * 1024, priority - 1, 1, false);
        if (sGxThread != NULL) {
#if PORT_DEBUG
            sProfGeoElsewhere = 1;
#endif
            NitroPort_Log("[gx3d] the geometry thread is on core 1");
            return;
        }
    }
    /* (core 3 first, which the display thread leaves for core 2: the
     * geometry waits out the system's holds of core 3 with scenes to
     * spare; the swap halved the missed frames, 2026-12-03) */
    static const int cores[] = {3, 2, 0};

    for (unsigned i = 0; i < sizeof(cores) / sizeof(cores[0]); i++) {
        core = cores[i];
        sGxThread = threadCreate(GxThreadMain, NULL, 64 * 1024, priority - 1, core, false);
        if (sGxThread != NULL) {
            NitroPort_Log("[gx3d] the geometry thread is on core %d", core);
            return;
        }
    }
    /* No thread: back to the game's. */
    NitroPort_Gx3dStopThread();
    NitroPort_Log("[gx3d] couldn't start the geometry thread; it stays on the game's");
}

/* The 3D's drawing (the PICA200 renderer: each scene's batches, textures
 * and draw calls) on a thread of its own, woken by each published scene
 * (NitroPort_Gx3dSetSceneHook), instead of on the geometry thread after
 * each scene: on core 0 below the game's priority, it takes the time the
 * game's thread spends waiting for the display thread. PORT_GPU_THREAD=0
 * keeps it on the geometry thread; PORT_GPU_THREAD_CORE=N chooses the core
 * (debug builds). (sGpuThread: declared above, GxPlaceForScenes) */
/* (sGpuDraws, above: the scenes the 3D's thread drew, for [probe]) */

static void GpuSceneHook(void)
{
    LightEvent_Signal(&sGpuGo);
}

/* (any thread but the GPU's) A 3D image handed over unread, its pixels
 * read back by the GPU's thread now, for the CPU to convert
 * (NitroPort_Gx3dSetReadBack's hook): asked for, the thread woken, waited
 * for (a fifth of a second at most). */
static const u32 *volatile sReadReq;
static volatile int sReadOk;
static LightEvent sReadDone;
static LightLock sReadLock;

static int ReadBackHook(const uint32_t *image)
{
    int ok;

    LightLock_Lock(&sReadLock);
    sReadOk = 0;
    sReadReq = image;
    LightEvent_Signal(&sGpuGo);
    ok = LightEvent_WaitTimeout(&sReadDone, 200000000LL) == 0 && sReadOk;
    sReadReq = NULL;
    LightLock_Unlock(&sReadLock);
    return ok;
}

static void GpuServeReadBack(void)
{
    const u32 *image = sReadReq;

    if (image != NULL) {
        extern int NitroPort_PicaReadBackImage(const u32 *image);

        sReadOk = NitroPort_PicaReadBackImage(image);
        sReadReq = NULL;
        LightEvent_Signal(&sReadDone);
    }
}

/* (the GPU's thread, between an in-between scene and its scene) */
static void GpuBetweenScenes(void)
{
    if (sPresentGpu) {
        u64 t = svcGetSystemTick();

        PresentRun();
        sPresentTicks += svcGetSystemTick() - t;
    }
}

/* (the GPU's thread, in the middle of a scene's preparing: a present
 * waiting, run now; port_gx3d_pica.c's present_poll) */
static void GpuPresentPoll(void)
{
    if (sPresentGpu && __atomic_load_n(&sPresentWaiting, __ATOMIC_RELAXED) >= 0) {
        u64 t = svcGetSystemTick();

        PresentRun();
        sPresentTicks += svcGetSystemTick() - t;
    }
}

static void GpuThreadMain(void *arg)
{
    (void)arg;
    NitroPort_CrashHandlerHere();
    for (;;) {
        NITRO_WHERE(3,"gpu thread: idle");
        {
            u64 w0 = svcGetSystemTick();
            u64 start = __atomic_load_n(&sGpuBusyStart, __ATOMIC_ACQUIRE);

            if (start != 0) {
                __atomic_store_n(&sGpuBusyAcc, sGpuBusyAcc + (w0 - start), __ATOMIC_RELEASE);
                __atomic_store_n(&sGpuBusyStart, 0, __ATOMIC_RELEASE);
            }
            LightEvent_Wait(&sGpuGo);
            sGpuIdleTicks += svcGetSystemTick() - w0;
            __atomic_store_n(&sGpuBusyStart, svcGetSystemTick() | 1u, __ATOMIC_RELEASE);
        }
        SuspendGate_Enter(GATE_GPU);
        sGpuWakes++;
        GpuServeReadBack();
        if (sPresentGpu) {
            u64 t = svcGetSystemTick();

            PresentRun();
            sPresentTicks += svcGetSystemTick() - t;
        }
        NITRO_WHERE(3,"gpu thread: drawing");
#if PORT_DEBUG
        {
            u64 t = svcGetSystemTick();
            uint32_t before = NitroPort_Gx3dImageCount();

            NitroPort_Gx3dDrawPublished();
            sProbeSum[10] += svcGetSystemTick() - t;
            sProbeName[10] = "gputhread";
            sGpuDraws += NitroPort_Gx3dImageCount() != before;
            if (NitroPort_Gx3dImageCount() != before) {
                /* (the V-blanks since the last new 3D picture: the [cadence]
                 * lines; 2 apart is the field's even 30 a second) */
                extern u32 C3D_FrameCounter(int id);
                static u32 lastVb;
                u32 vb = C3D_FrameCounter(0);

                if (lastVb != 0) {
                    u32 d = vb - lastVb;

                    __atomic_fetch_add(&sCadence[d > 5 ? 5 : d], 1u, __ATOMIC_RELAXED);
                    __atomic_fetch_add(&sCadenceFine[d > 12 ? 12 : d], 1u, __ATOMIC_RELAXED);
                }
                lastVb = vb;
            }
        }
#else
        NitroPort_Gx3dDrawPublished();
#endif
        GpuServeReadBack();
        SuspendGate_Leave(GATE_GPU);
    }
}

/* (the main thread, once a second) A GPU frame given to the PICA that
 * hasn't come back for 3 seconds: the GPU hung on it. What that frame had,
 * logged once (NitroPort_PicaHangNote), to find what the console's GPU
 * refuses that Azahar draws. */
static void GpuHangWatch(void)
{
    extern unsigned NitroPort_Gx3dFlow[8];
    const char *NitroPort_PicaHangNote(void);
    static unsigned lastOk, stuck;
    static int told;
    unsigned sent = __atomic_load_n(&NitroPort_Gx3dFlow[5], __ATOMIC_RELAXED);
    unsigned ok = __atomic_load_n(&NitroPort_Gx3dFlow[6], __ATOMIC_RELAXED);

    if (ok != lastOk || sent == ok) {
        lastOk = ok;
        stuck = 0;
        return;
    }
    if (++stuck == 3 && !told) {
        told = 1;
        NitroPort_Log("[gpuhang] the GPU hasn't finished frame %u for 3 s (%s); that frame: %s", sent,
                      NitroPort_Where[3] != NULL ? NitroPort_Where[3] : "?", NitroPort_PicaHangNote());
    }
}

static void StartGpuThread(s32 priority)
{
    int core = 0;
    /* (below the geometry thread, whose scenes it draws: with that one
     * below the game's, one further down; or above both, GpuThreadPlace) */
    s32 gpuPriority;

    sGpuFirst = O3dsMode();
#if PORT_DEBUG
    if (getenv("PORT_GPU_FIRST") != NULL) {
        sGpuFirst = atoi(getenv("PORT_GPU_FIRST")) != 0;
    }
#endif
    gpuPriority = sGpuFirst ? priority - 2 : priority + (sGxBelow ? 2 : 1);
    {
        extern volatile int NitroPort_PicaGpuFirst;

        NitroPort_PicaGpuFirst = sGpuFirst;   /* (its helper on core 1 kept low) */
    }
    if (sGpuFirst) {
        NitroPort_Log("[gpu] the 3D's drawing thread above the game's (PORT_GPU_FIRST=0: below it)");
    }

    if (!sGpuOn || sGxThread == NULL) {
        return;
    }
#if PORT_DEBUG
    if (getenv("PORT_GPU_THREAD") != NULL && atoi(getenv("PORT_GPU_THREAD")) == 0) {
        NitroPort_Log("[gpu] the 3D is drawn on the geometry thread (PORT_GPU_THREAD=0)");
        return;
    }
    if (getenv("PORT_GPU_THREAD_CORE") != NULL) {
        core = atoi(getenv("PORT_GPU_THREAD_CORE"));
    }
    if (getenv("PORT_GPU_THREAD_PRIO") != NULL) {
        gpuPriority = priority + atoi(getenv("PORT_GPU_THREAD_PRIO"));
    }
#endif
    LightEvent_Init(&sGpuGo, RESET_ONESHOT);
    LightEvent_Init(&sReadDone, RESET_ONESHOT);
    LightLock_Init(&sReadLock);
    sGpuThread = threadCreate(GpuThreadMain, NULL, 64 * 1024, gpuPriority, core, false);
    if (sGpuThread == NULL) {
        NitroPort_Log("[gpu] couldn't start the 3D's drawing thread; the geometry thread draws");
        return;
    }
    NitroPort_Gx3dSetSceneHook(GpuSceneHook);
    NitroPort_Gx3dSetReadBack(ReadBackHook);
    NitroPort_Gx3dSetBetweenScenes(GpuBetweenScenes);
    {
        extern void NitroPort_PicaSetPresentPoll(void (*poll)(void));

        NitroPort_PicaSetPresentPoll(GpuPresentPoll);
    }
    NitroPort_Log("[gpu] the 3D's drawing thread is on core %d", core);
    /* the upper screen presented by the GPU, on this thread */
    {
        int on = 1;

#if PORT_DEBUG
        if (getenv("PORT_GPU_PRESENT") != NULL) {
            on = atoi(getenv("PORT_GPU_PRESENT")) != 0;
        }
#endif
#if PORT_DEBUG
        if (getenv("PORT_GPU_PRESENT_BOTTOM") != NULL) {
            sPresentBottomGpu = atoi(getenv("PORT_GPU_PRESENT_BOTTOM")) != 0;
        }
#endif
#if PORT_DEBUG
        if (getenv("PORT_PRESENT_TILED") != NULL) {
            sPresentTiled = atoi(getenv("PORT_PRESENT_TILED")) != 0;
        }
#endif
        NitroPort_PicaPresentSetTiled(sPresentTiled);
        if (on && PresentInit()) {
            __atomic_store_n(&sPresentGpu, 1, __ATOMIC_RELEASE);
            NitroPort_Log("[present] the upper screen goes to the GPU's thread");
            StartPacer();
        }
    }
}

/* --------------------------------------------------------------- the start */

/* The game's thread. Its stack was 16 KB on the DS; GCC's code and the
 * port's own want more. */
static void GameMain(void *arg)
{
    uintptr_t here = (uintptr_t)&arg;
    uintptr_t top = (here + 0x1000u) & ~(uintptr_t)0xFFFu;

    (void)arg;
    NitroPort_CrashHandlerHere();
#if PORT_DEBUG
    sProfGameTls = ProfTls();
#endif
    /* (the stall detector's stack walk needs this thread's bounds too) */
    NitroPort_NoteAdoptedStack(top, top - 2u * 1024u * 1024u);
    NitroPort_Start(PAK_PATH, MANIFEST_PATH, SAVE_PATH);
    NitroPort_Log("[pokebw2] the game's main returned");
    LogFlush();
    NitroPort_CardFlush();
    exit(0);
}

/* PORT_CLOCKTEST=8's fixed work (debug builds). */
static void CoreTestSpin(void *arg)
{
    volatile u32 acc = 0;
    volatile u32 i;

    (void)arg;
    for (i = 0; i < 20000000u; i++) {
        acc += i & 7u;
    }
}

/* The game run again when it exits: the network console's restart
 * (debug_net.c) and the game's own soft reset (OS_ResetSystem, which the
 * DS does in ITCM). */
/* Rosalina's hb:ldr service, which hbmenu uses to launch a 3dsx: the 3dsx
 * at path (on the SD card, from its root, with the leading slash) becomes
 * its target, and the loader runs it when this app exits. Without Rosalina
 * the port connect fails and the exit just returns to the menu. */
static void HbLoaderTarget(const char *target)
{
    {
        /* The target as the Homebrew Launcher gives it: the path on the SD
         * card from its root, with the leading slash (without it the
         * loader's file open fails, "invalid path", and the loader panics:
         * Luma's dump of "loader", the whole console down, 2026-11-27);
         * then the arguments, argv[0] the full path, as it passes them (a
         * 0x400-byte block: the count, then the strings one after another). */
        static char path[256];
        static char arg0[256 + 8];
        static u32 argv[0x400 / 4];
        Handle hbldr;
        Result rc;

        if (target == NULL || target[0] != '/' || strlen(target) >= sizeof(path)) {
            NitroPort_Log("[pokebw2] hb:ldr: not a target: %s", target != NULL ? target : "(none)");
            return;
        }
        snprintf(path, sizeof(path), "%s", target);
        snprintf(arg0, sizeof(arg0), "sdmc:%s", target);
        rc = svcConnectToPort(&hbldr, "hb:ldr");
        if (R_SUCCEEDED(rc)) {
            u32 *cmdbuf = getThreadCommandBuffer();

            cmdbuf[0] = IPC_MakeHeader(2, 0, 2); /* HBLDR_SetTarget */
            cmdbuf[1] = IPC_Desc_StaticBuffer(strlen(path) + 1, 0);
            cmdbuf[2] = (uintptr_t)path;
            rc = svcSendSyncRequest(hbldr);
            if (R_SUCCEEDED(rc)) {
                rc = (Result)cmdbuf[1];
            }
            NitroPort_Log("[pokebw2] hb:ldr target %s: %08lx", path, (unsigned long)rc);
            memset(argv, 0, sizeof(argv));
            argv[0] = 1;
            memcpy(&argv[1], arg0, strlen(arg0) + 1);
            cmdbuf = getThreadCommandBuffer();
            cmdbuf[0] = IPC_MakeHeader(3, 0, 2); /* HBLDR_SetArgv */
            cmdbuf[1] = IPC_Desc_StaticBuffer(sizeof(argv), 1);
            cmdbuf[2] = (uintptr_t)argv;
            rc = svcSendSyncRequest(hbldr);
            if (R_SUCCEEDED(rc)) {
                rc = (Result)cmdbuf[1];
            }
            NitroPort_Log("[pokebw2] hb:ldr arguments: %08lx", (unsigned long)rc);
            svcCloseHandle(hbldr);
        } else {
            NitroPort_Log("[pokebw2] hb:ldr connect failed (%08lx): plain exit", (unsigned long)rc);
        }
    }
}

void Port_RelaunchSelf(void)
{
    HbLoaderTarget("/3ds/Black-And-White-2-3DS/Black-And-White-2-3DS.3dsx");
}

/* The game's soft reset (L+R+Start+Select, or the game after an error):
 * the DS restarts the program. Here the game's thread parks as at closing
 * and the main loop relaunches the app (Port_RelaunchSelf) and exits. */
static int sResetRequested;

__attribute__((noreturn)) void NitroPort_ResetSystem(u32 parameter)
{
    NitroPort_Log("[pokebw2] the game reset itself (OS_ResetSystem %lu): relaunching",
                  (unsigned long)parameter);
    __atomic_store_n(&sResetRequested, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&sGameParked, 1, __ATOMIC_SEQ_CST);
    for (;;) {
        svcSleepThread(1000000000LL);
    }
}

Handle Port_MainThreadHandle;

/* (PORT_STOP_AT=N in env.txt, for finding what Rosalina's menu can't
 * resume: start-up stops at stage N and the program only waits there,
 * the HOME Menu still working. 1: the screens set up; 4: and the prefetch
 * and the stall watch; 5: and the geometry's threads; 6: and the GPU's
 * thread; 2: and the display's and the pacer's; 3: and the game's) */
static void StopAt(int stage)
{
    const char *v = getenv("PORT_STOP_AT");

    if (v == NULL || atoi(v) != stage) {
        return;
    }
    NitroPort_Log("[pokebw2] stopped at stage %d (PORT_STOP_AT)", stage);
    LogFlush();
    while (aptMainLoop()) {
        svcSleepThread(100000000LL);
    }
    gfxExit();
    exit(0);
}

/* The console's memory, as the system counts it: the application's region
 * (where the game's heaps come from), the system's and the base region. A
 * launch that got less than the one before shows here what still held it
 * (the "leftovers" seen when the game starts again without a restart). */
static void LogMemoryRegions(const char *when)
{
    extern u32 __ctru_heap_size, __ctru_linear_heap_size;

    NitroPort_Log("[memory] %s: application %lu KB used of %lu (%lu free); system %lu of %lu; base %lu of %lu; "
                  "this program's heaps %lu + %lu KB linear; %s",
                  when, (unsigned long)(osGetMemRegionUsed(MEMREGION_APPLICATION) / 1024),
                  (unsigned long)(osGetMemRegionSize(MEMREGION_APPLICATION) / 1024),
                  (unsigned long)(osGetMemRegionFree(MEMREGION_APPLICATION) / 1024),
                  (unsigned long)(osGetMemRegionUsed(MEMREGION_SYSTEM) / 1024),
                  (unsigned long)(osGetMemRegionSize(MEMREGION_SYSTEM) / 1024),
                  (unsigned long)(osGetMemRegionUsed(MEMREGION_BASE) / 1024),
                  (unsigned long)(osGetMemRegionSize(MEMREGION_BASE) / 1024),
                  (unsigned long)(__ctru_heap_size / 1024), (unsigned long)(__ctru_linear_heap_size / 1024),
                  envIsHomebrew() ? "a 3dsx (the Homebrew Launcher)" : "the CIA");
}

int main(int argc, char **argv)
{
    bool isNew3ds = false;
    Thread game;
    s32 priority = 0x30;
    unsigned long lastFrame = 0;
    int stalledSeconds = 0;
    int restarting = 0;   /* (the network console asked for a restart) */

    (void)argc;
    (void)argv;
    {
        /* The heaps libctru took at launch from the memory the system had
         * free: a few MB when something before the game still held it (a run
         * on 2026-12-10 started with 3 MB of each, ran out of a thread's
         * stack and crashed the console). Say so and go back instead. */
        extern u32 __ctru_heap_size, __ctru_linear_heap_size;

        if (__ctru_heap_size < 16u * 1024 * 1024 || __ctru_linear_heap_size < 4u * 1024 * 1024) {
            gfxInitDefault();
            consoleInit(GFX_TOP, NULL);
            printf("\n  Black and White 2 3DS\n\n"
                   "  Not enough memory: the console gave\n"
                   "  the game %lu KB (it needs ~40 MB).\n\n"
                   "  Something that ran before is still\n"
                   "  holding memory. Restart the console\n"
                   "  (or the Homebrew Launcher) and try\n"
                   "  again.\n\n"
                   "  Press START to go back.\n",
                   (unsigned long)((__ctru_heap_size + __ctru_linear_heap_size) / 1024u));
            while (aptMainLoop()) {
                hidScanInput();
                if (hidKeysDown() & (KEY_START | KEY_B | KEY_A)) {
                    break;
                }
                gfxFlushBuffers();
                gfxSwapBuffers();
                gspWaitForVBlank();
            }
            gfxExit();
            return 0;
        }
    }
    /* The game's folder, made if it isn't there: the save, settings, log and
     * crash report all go in it, and a game started from elsewhere (the 3dsx
     * not copied into it, or the CIA) found none and showed a white screen,
     * as players reported on 2026-12-08. */
    mkdir("sdmc:/3ds", 0777);
    mkdir(DATA_DIR, 0777);
    NitroPort_CrashHandlerHere();
    /* (the main thread's handle, for the network console's restart
     * watchdog: it raises this thread's priority when the game spins) */
    svcDuplicateHandle(&Port_MainThreadHandle, CUR_THREAD_HANDLE);

    LightLock_Init(&sLogLock);
    LightLock_Init(&sLogFlushLock);
    /* (abort(), the C library's or the port's: the reason in the log, which
     * stops in memory otherwise; a run that went back to the Homebrew
     * Launcher at second 22 left no line why, 2026-12-03) */
    signal(SIGABRT, OnAbort);
    /* (the run before's log kept as log-prev.txt: a run that froze or
     * crashed is then still there to read after the game is started
     * again, GET /log.prev on the network console) */
    remove(DATA_DIR "/log-prev.txt");
    rename(LOG_PATH, DATA_DIR "/log-prev.txt");
    sLog = fopen(LOG_PATH, "w");
    remove(DATA_DIR "/log-stall.txt");
    sLogStall = fopen(DATA_DIR "/log-stall.txt", "w");
    if (sLog != NULL) {
        setvbuf(sLog, NULL, _IOFBF, 64 * 1024);
    }
    NitroPort_Log("[pokebw2] main (build 2026-12-05-perf)");
    LogMemoryRegions("at start");

    /* env.txt's switches, before the parts that read them at start-up
     * (PORT_GPU, PORT_GPU_AB). Debug_Init does this too. */
    Debug_EnvLoad();
    /* (the player's settings, settings.txt beside the save: written with the
     * defaults when there's none) */
    NitroPort_OptionsLoad(DATA_DIR "/settings.txt");
    /* (a save pushed over the network console, PUT /black2.sav: put in
     * place before the game opens the save; the one it replaces kept as
     * black2.sav.prev) */
    {
        FILE *next = fopen(SAVE_PATH ".next", "rb");

        if (next != NULL) {
            fclose(next);
            remove(SAVE_PATH ".prev");
            rename(SAVE_PATH, SAVE_PATH ".prev");
            if (rename(SAVE_PATH ".next", SAVE_PATH) == 0) {
                NitroPort_Log("[pokebw2] a new save put in place (the old one: black2.sav.prev)");
            } else {
                rename(SAVE_PATH ".prev", SAVE_PATH);
            }
        }
    }
    /* The game's Wi-Fi settings, in the firmware's flash (port_nvram.c):
     * kept beside the save, the DNS server from settings.txt (wfc_dns) */
    {
        extern void NitroPort_SetNvramPath(const char *path);
        extern void NitroPort_SetWifiDns(const uint8_t dns[4]);
        extern void NitroPort_SetWifiPortShift(uint16_t shift);
        unsigned a, b, c, d;

        NitroPort_SetNvramPath(DATA_DIR "/nvram.bin");
        {
            extern void NitroPort_LoadWfcCa(const char *path);

            NitroPort_LoadWfcCa(DATA_DIR "/wfc-ca.txt");
        }
        if (sscanf(NitroPort_WfcDns(), "%u.%u.%u.%u", &a, &b, &c, &d) == 4 && a < 256 && b < 256 && c < 256 &&
            d < 256) {
            const uint8_t dns[4] = { (uint8_t)a, (uint8_t)b, (uint8_t)c, (uint8_t)d };

            NitroPort_SetWifiDns(dns);
            NitroPort_SetWifiPortShift((uint16_t)NitroPort_Option(NITRO_OPT_WFC_PORT_SHIFT));
        } else {
            NitroPort_Log("[options] wfc_dns %s isn't an address: Kaeru WFC's", NitroPort_WfcDns());
        }
    }
    if (NitroPort_Option(NITRO_OPT_LOWER_MENU)) {
        LowerMenu_SetOn(1);
        NitroPort_Log("[options] the lower screen as a menu");
    }
    if (NitroPort_Option(NITRO_OPT_FPS_COUNTER)) {
        PortOsd_SetFps(0);   /* (shown, 0 until its first second) */
        NitroPort_Log("[options] the FPS counter on");
    }
    NitroPort_Log("[env] PORT_GPU=%s PORT_GPU_AB=%s PORT_GPU_BATCHLOG=%s PORT_GPU_SKIPTEX=%s",
                  getenv("PORT_GPU") != NULL ? getenv("PORT_GPU") : "(unset)",
                  getenv("PORT_GPU_AB") != NULL ? getenv("PORT_GPU_AB") : "(unset)",
                  getenv("PORT_GPU_BATCHLOG") != NULL ? getenv("PORT_GPU_BATCHLOG") : "(unset)",
                  getenv("PORT_GPU_SKIPTEX") != NULL ? getenv("PORT_GPU_SKIPTEX") : "(unset)");

#if PORT_DEBUG
    /* (PORT_GPU_RESET=1 in env.txt: the GPU's core reset before the screens
     * and citro3d start, with the GSP opened for it alone. A GPU queue hung
     * by an earlier run outlives the program: the next one's first frame
     * never ended, until the console was turned off; this is the way back
     * from afar, the network console still up. After gfxInit, the reset
     * nearly stopped the game in the emulator) */
    if (getenv("PORT_GPU_RESET") != NULL && atoi(getenv("PORT_GPU_RESET")) != 0) {
        Result rr = gspInit();

        if (R_SUCCEEDED(rr)) {
            rr = GSPGPU_AcquireRight(0);
            if (R_SUCCEEDED(rr)) {
                rr = GSPGPU_ResetGpuCore();
                GSPGPU_ReleaseRight();
            }
            gspExit();
        }
        NitroPort_Log("[pokebw2] the GPU's core reset (PORT_GPU_RESET): %08lx", (unsigned long)rr);
    }
#endif
    {
        /* (PORT_FB_VRAM=1, debug builds: the screens' framebuffers in VRAM:
         * the GPU's copies into them from its targets measured that way) */
        const char *v = getenv("PORT_FB_VRAM");

        if (v != NULL && atoi(v) != 0) {
            gfxInit(GSP_RGB565_OES, GSP_RGB565_OES, true);
            NitroPort_Log("[pokebw2] the framebuffers in VRAM (PORT_FB_VRAM)");
        } else {
            gfxInitDefault();
        }
    }
    NitroPort_Log("[pokebw2] gfx");
    gfxSet3D(true);
    gfxSetScreenFormat(GFX_TOP, GSP_RGB565_OES);
    gfxSetScreenFormat(GFX_BOTTOM, GSP_RGB565_OES);
    gfxSetDoubleBuffering(GFX_TOP, true);
    gfxSetDoubleBuffering(GFX_BOTTOM, true);
    /* The player's own game file (settings.txt's game_file): chosen in the
     * file browser when there's none yet, or it's gone or not the game.
     * (A data pack built on the PC, PAK_PATH, still plays when no game file
     * is set: the old way.) */
    if (!RomPick_QuickCheck(NitroPort_GameFile())) {
        FILE *pak = NitroPort_GameFile()[0] == '\0' ? fopen(PAK_PATH, "rb") : NULL;

        if (pak != NULL) {
            fclose(pak);
            NitroPort_Log("[pokebw2] no game file set: the data pack %s", PAK_PATH);
        } else {
            static char chosen[512];

            if (NitroPort_GameFile()[0] != '\0') {
                NitroPort_Log("[pokebw2] the game file %s is gone or isn't the game: choosing again",
                              NitroPort_GameFile());
            }
            if (!RomPick_Run(chosen, sizeof(chosen))) {
                NitroPort_Log("[pokebw2] no game file chosen: closing");
                LogFlush();
                gfxExit();
                return 0;
            }
            NitroPort_SetGameFile(chosen);
            NitroPort_OptionsSave();
            NitroPort_Log("[pokebw2] the game file: %s", chosen);
        }
    }
    /* A newer save from TWiLight Menu++ beside the game file: asked about
     * once a save, before the game opens black2.sav (Quick Start: not asked) */
    RomPick_OfferTwilightSave(NitroPort_GameFile(), SAVE_PATH, DATA_DIR "/twilight-save-seen.txt",
                              NitroPort_Option(NITRO_OPT_QUICK_START));
    /* The PICA200 renderer (the reference port's classic path,
     * port_gx3d_pica.c): the 3D scenes then go to the GPU. It doesn't draw
     * the in-between scenes yet, so the interpolation is off with it.
     * PORT_GPU=0 in env.txt keeps the CPU rasterizer (debug builds). */
#if PORT_DEBUG
    sGpuOn = getenv("PORT_GPU") == NULL || atoi(getenv("PORT_GPU")) != 0;
    sGpuAb = getenv("PORT_GPU_AB") != NULL && atoi(getenv("PORT_GPU_AB")) != 0;
#else
    sGpuOn = 1;
#endif
    NitroPort_Gx3dSetGpu(sGpuOn);
    if (sGpuOn && NitroPort_PicaInit()) {
        NitroPort_Log("[pokebw2] PICA200 renderer up");
        SuspendGate_Init();
        /* (the in-between scenes drawn by the GPU too: 60 frames a second of
         * the field's 30, with the slider down (DisplayInterpFollowSlider):
         * ~56 different 3D pictures a second in the city against 30. With
         * it up, drawn into the ring and composed, two scenes a step and a
         * compose every frame were too much (2026-11-27: 36 frames a second
         * on the screen against 59.6). PORT_INTERP=0, debug builds, or
         * "interp 0": off) */
        if (getenv("PORT_WIDE") != NULL) {
            sWideOn = atoi(getenv("PORT_WIDE")) != 0;
        }
        NitroPort_Log("[pokebw2] wider screen %s", sWideOn ? "on (PORT_WIDE=0: off)" : "off");
        /* (off as an Old 3DS: it never shows 60 frames a second, and making
         * them was 8% of its geometry thread's time in the field, the
         * profiler's, 2026-12-10) */
        if (O3dsMode()) {
            sInterpOption = 0;
        }
        {
            /* (an Old 3DS: a battle's scene every frame, every other one
             * left out, port_gx3d.c's NitroPort_Gx3dHalfRate; PORT_GX3D_HALF
             * says otherwise, debug builds) */
            extern int NitroPort_Gx3dHalfRate;

            NitroPort_Gx3dHalfRate = O3dsMode();
#if PORT_DEBUG
            if (getenv("PORT_GX3D_HALF") != NULL) {
                NitroPort_Gx3dHalfRate = atoi(getenv("PORT_GX3D_HALF")) != 0;
            }
#endif
            NitroPort_Log("[pokebw2] scenes a frame apart: %s", NitroPort_Gx3dHalfRate
                          ? "every other one left out (PORT_GX3D_HALF=0: all drawn)" : "all drawn");
        }
        {
            /* (the screen's V-blanks for port_gx3d_image.c's [shown] line) */
            extern uint32_t (*NitroPort_ScreenVBlanks)(void);

            NitroPort_ScreenVBlanks = ScreenVBlanks;
        }
#if PORT_DEBUG
        if (getenv("PORT_INTERP") != NULL) {
            sInterpOption = atoi(getenv("PORT_INTERP"));
        }
#endif
        NitroPort_Log("[pokebw2] in-between scenes %s", sInterpOption == 3 ? "on, slider up while they keep up (PORT_INTERP=0: off, 1: slider down only)"
                                                       : sInterpOption ? "on, slider down (PORT_INTERP=0: off)" : "off");
    } else {
        sGpuOn = 0;
        NitroPort_Log("[pokebw2] no PICA200 renderer: the CPU rasterizer draws the 3D");
    }
#if PORT_DEBUG
    /* PORT_TEX_LOG=1: each texture the GPU path converts, logged ([tex]:
     * its parameters and first texels), without the A/B comparison */
    if (getenv("PORT_TEX_LOG") != NULL && atoi(getenv("PORT_TEX_LOG")) != 0) {
        NitroPort_PicaTexLog(1);
        NitroPort_Log("[pokebw2] texture log on (PORT_TEX_LOG)");
    }
    if (sGpuAb) {
        NitroPort_Log("[pokebw2] GPU/CPU scene comparison on (PORT_GPU_AB)");
        NitroPort_PicaTexLog(1);
        NitroPort_PicaAbDepth(1);
        if (getenv("PORT_GPU_FREEZE") != NULL && atoi(getenv("PORT_GPU_FREEZE")) != 0) {
            NitroPort_Log("[pokebw2] freezing the first scene (PORT_GPU_FREEZE)");
            NitroPort_Gx3dFreezeScene(1);
        }
    }
    {
        const char *batchlog = getenv("PORT_GPU_BATCHLOG");
        const char *skiptex = getenv("PORT_GPU_SKIPTEX");

        if (batchlog != NULL && batchlog[0] != '\0') {
            unsigned long tex = strtoul(batchlog, NULL, 16);

            NitroPort_PicaBatchLog(tex == 1u ? 0xFFFFFFFFu : (uint32_t)tex);
            NitroPort_Log("[pokebw2] batch log on: %s (PORT_GPU_BATCHLOG)",
                          tex == 1u ? "every batch" : batchlog);
        }
        if (skiptex != NULL && skiptex[0] != '\0') {
            uint32_t tex = (uint32_t)strtoul(skiptex, NULL, 16);

            NitroPort_PicaSkipTex(tex);
            NitroPort_Log("[pokebw2] skipping texture %08lx (PORT_GPU_SKIPTEX)", (unsigned long)tex);
        }
    }
#endif
    MakeColorTable();
    NitroPort_Log("[pokebw2] screens");
    /* The 2D renderer's own clock (its check/draw/sprites split, for the
     * [perf] line's 2D numbers). */
    NitroPort_Render2DSetClock(svcGetSystemTick);

    ClearScreens();
    NitroPort_Log("[pokebw2] cleared");
    StopAt(1);

    /* A New 3DS's faster clock (804 MHz and the L2 cache); not as an Old
     * 3DS (O3dsMode) */
    if (R_SUCCEEDED(APT_CheckNew3DS(&isNew3ds)) && isNew3ds && !O3dsMode() &&
        (getenv("PORT_SPEEDUP") == NULL || atoi(getenv("PORT_SPEEDUP")) != 0)) {
        osSetSpeedupEnable(true);
    }
    NitroPort_Log("[pokebw2] speed%s", O3dsMode() ? (isNew3ds ? ": as an Old 3DS (PORT_O3DS), 268 MHz, cores 0 and 1"
                                                              : ": an Old 3DS, 268 MHz, cores 0 and 1")
                                                  : ": a New 3DS, 804 MHz");
#if PORT_DEBUG
    Bench2D();
    MemBench();
    if (getenv("PORT_SND_BENCH") != NULL) {
        /* (PORT_SND_BENCH=1: the mixer alone, NitroSound_Bench's made-up
         * load, 2 s of 16 channels at 16384 frames a second, here above
         * every thread: the old way and the new, each format) */
        extern volatile int NitroSound_Fast;
        static NitroSoundChip chip;
        uint8_t *data = malloc(65536);
        unsigned format;
        int fast;

        if (data != NULL) {
            s32 was = 0;

            svcGetThreadPriority(&was, CUR_THREAD_HANDLE);
            svcSetThreadPriority(CUR_THREAD_HANDLE, 0x18);
            static const unsigned kFormats[4] = { 2u | 16u, 2u, 1u | 16u, 0u | 16u };   /* (16: no rewrites) */
            unsigned f;

            for (f = 0; f < 4; f++) {
                format = kFormats[f];
                for (fast = 1; fast >= 0; fast--) {
                    u32 x = 12345u, i, h;
                    u64 t;

                    for (i = 0; i < 65536; i++) {
                        x = x * 1664525u + 1013904223u;
                        data[i] = (uint8_t)(x >> 24);
                    }
                    NitroSound_Fast = fast;
                    t = svcGetSystemTick();
                    h = NitroSound_Bench(&chip, format, data, 65536, 16384u, 16384u * 2u, 1);
                    t = svcGetSystemTick() - t;
                    NitroPort_Log("[sndbench] format %u%s (%s): %lu us for 2 s of 16 channels (checksum %08lx)",
                                  format & 3u, (format & 16u) ? "" : " with its data written again now and then",
                                  fast ? "new" : "old", (unsigned long)(t / (SYSCLOCK_ARM11 / 1000000)),
                                  (unsigned long)h);
                }
            }
            NitroSound_Fast = 1;
            svcSetThreadPriority(CUR_THREAD_HANDLE, was);
            free(data);
            LogFlush();
        }
    }
#endif
    /* The sound's output rate: half as an Old 3DS, where the mixing took
     * 22 ms of core 1's in a 56 ms frame in the field (2026-12-09);
     * PORT_SOUND_RATE=N, debug builds */
    sSoundRateHz = O3dsMode() ? 16384 : 32768;
#if PORT_DEBUG
    if (getenv("PORT_SOUND_RATE") != NULL && atoi(getenv("PORT_SOUND_RATE")) >= 8000) {
        sSoundRateHz = atoi(getenv("PORT_SOUND_RATE"));
    }
#endif
    NitroPort_SetSoundRate((uint32_t)sSoundRateHz);

    /* PORT_CLOCKTEST: how fine each clock is, once, at start-up. Azahar's
     * svcGetSystemTick is coarse (it advances with the host's clock), so
     * per-command timing sums measure wall time, not guest work; the
     * process's used-time (svcGetProcessInfo type 1) may tick with the
     * emulated CPU instead, which is what the engine's phase profiling
     * needs. A busy loop is timed both ways.
     * PORT_CLOCKTEST=2: the tick's granularity (4096 back-to-back reads).
     * PORT_CLOCKTEST=4: the ARM11 PMU cycle counter (real hardware leaves
     * it off; an emulator may count). Debug builds only. */
    {
        const char *ct = getenv("PORT_CLOCKTEST");
        int mode = ct != NULL ? atoi(ct) : 0;

        if (mode & 1) {
            s64 a = 0, b = 0, a2 = 0, b2 = 0;
            u64 t0, t1;
            volatile u32 acc = 0;
            volatile u32 i;

            svcGetProcessInfo(&a, CUR_PROCESS_HANDLE, 1);
            svcGetProcessInfo(&b, CUR_PROCESS_HANDLE, 0x10001);
            t0 = svcGetSystemTick();
            for (i = 0; i < 50000000u; i++) {
                acc += i & 7u;
            }
            t1 = svcGetSystemTick();
            svcGetProcessInfo(&a2, CUR_PROCESS_HANDLE, 1);
            svcGetProcessInfo(&b2, CUR_PROCESS_HANDLE, 0x10001);
            NitroPort_Log("[clocktest] 50M-iteration loop: tick %llu, info1 %lld -> %lld (dt %lld), info10001 %lld -> %lld (dt %lld); acc %08lx",
                          (unsigned long long)(t1 - t0),
                          (long long)a, (long long)a2, (long long)(a2 - a),
                          (long long)b, (long long)b2, (long long)(b2 - b),
                          (unsigned long)acc);
        }
        if (mode & 2) {
            static u64 reads[4096];
            u64 minNonzero = ~0ULL, maxNonzero = 0;
            unsigned zeros = 0, transitions = 0, first = 0;
            int i;

            for (i = 0; i < 4096; i++) {
                reads[i] = svcGetSystemTick();
            }
            for (i = 1; i < 4096; i++) {
                u64 d = reads[i] - reads[i - 1];

                if (d == 0) {
                    zeros++;
                } else {
                    transitions++;
                    if (d < minNonzero) {
                        minNonzero = d;
                    }
                    if (d > maxNonzero) {
                        maxNonzero = d;
                    }
                    if (first < 8) {
                        NitroPort_Log("[clocktest] delta[%d] = %llu", i, (unsigned long long)d);
                        first++;
                    }
                }
            }
            NitroPort_Log("[clocktest] 4096 reads: zeros %u, transitions %u, min nonzero %llu, max nonzero %llu (span %llu ticks)",
                          zeros, transitions,
                          (unsigned long long)(minNonzero == ~0ULL ? 0 : minNonzero),
                          (unsigned long long)maxNonzero,
                          (unsigned long long)(reads[4095] - reads[0]));
        }
        if (mode & 8) {
            /* Whether the other cores run beside core 0 (in the emulator's
             * time too): the same busy loop on core 0 alone, then with a
             * twin on core 2 (a New 3DS's), then on core 1 (the system
             * core, 80% of it granted), then on core 3 (the New 3DS's
             * second extra core). */
            static const int cores[3] = {2, 1, 3};
            u64 t0, t1;
            int k;

            t0 = svcGetSystemTick();
            CoreTestSpin(NULL);
            t1 = svcGetSystemTick();
            NitroPort_Log("[coretest] core 0 alone: %.1f ms", (double)(t1 - t0) / CPU_TICKS_PER_MSEC);
            APT_SetAppCpuTimeLimit(80);
            for (k = 0; k < 3; k++) {
                Thread twin = threadCreate(CoreTestSpin, NULL, 16 * 1024, 0x30, cores[k], false);

                t0 = svcGetSystemTick();
                CoreTestSpin(NULL);
                t1 = svcGetSystemTick();
                if (twin != NULL) {
                    threadJoin(twin, U64_MAX);
                    NitroPort_Log("[coretest] core 0 with a twin on core %d: %.1f ms (both done %.1f ms)",
                                  cores[k], (double)(t1 - t0) / CPU_TICKS_PER_MSEC,
                                  (double)(svcGetSystemTick() - t0) / CPU_TICKS_PER_MSEC);
                    threadFree(twin);
                } else {
                    NitroPort_Log("[coretest] no thread on core %d", cores[k]);
                }
            }
        }
        if (mode & 4) {
            u32 pmu0, pmu1, en;
            volatile u32 acc = 0;
            volatile u32 i;

            asm volatile("mrc p15, 0, %0, c9, c14, 0" : "=r"(en));
            asm volatile("mrc p15, 0, %0, c9, c13, 0" : "=r"(pmu0));
            for (i = 0; i < 10000000u; i++) {
                acc += i & 7u;
            }
            asm volatile("mrc p15, 0, %0, c9, c13, 0" : "=r"(pmu1));
            NitroPort_Log("[clocktest] PMU user enable %08lx, cycle counter %lu -> %lu (dt %lu); acc %08lx",
                          (unsigned long)en, (unsigned long)pmu0, (unsigned long)pmu1,
                          (unsigned long)(pmu1 - pmu0), (unsigned long)acc);
        }
    }

    svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
    StartPrefetch(priority);
#if PORT_DEBUG
    if (Lean()) {
        NitroPort_Log("[debug] lean (PORT_LEAN=1): the per-frame diagnostics off");
    } else {
        StartStallWatch();
    }
    StopAt(4);
    {
        extern int NitroPort_Render2DStageOn;

        /* (PORT_2D_STAGE=1: on with PORT_LEAN too) */
        NitroPort_Render2DStageOn = !Lean() || (getenv("PORT_2D_STAGE") != NULL && atoi(getenv("PORT_2D_STAGE")) != 0);
    }
#endif
    /* (core 1's share asked for before the geometry's threads, not when
     * the sound starts: before it, their threads on core 1 weren't made,
     * and as an Old 3DS the second stage never ran, 2026-12-09) */
    if (Core1Allowed()) {
        APT_SetAppCpuTimeLimit(80);
    }
    StartGeometryThread(priority);
    StartGeometryStageB(priority);
    StopAt(5);
    StartGpuThread(priority);
    StopAt(6);
    StartDisplayThread(priority);
    StopAt(2);
#if PORT_DEBUG
    IdleMeterStart();
    ProfStart();
    if (getenv("PORT_CONV_KEEP") != NULL) {
        NitroPort_Gx3dConvertSplitKeep = atoi(getenv("PORT_CONV_KEEP"));
        NitroPort_Log("[display] the display thread converts %d/16 of the 3D image (PORT_CONV_KEEP)",
                      NitroPort_Gx3dConvertSplitKeep);
    }
#endif
    /* (before the game's thread: a playback and its fixed seeds are set up
     * before the game's first key read and its first seed) */
    if (DbgHarness()) {
        Debug_Init();
    } else {
        NitroPort_Log("[debug] the harness left out (PORT_DBG_HARNESS=0)");
    }
    game = threadCreate(GameMain, NULL, 2 * 1024 * 1024, priority, -2, false);
    if (game == NULL) {
        NitroPort_Log("[pokebw2] cannot start the game's thread");
        return 1;
    }
    NitroPort_Log("[pokebw2] thread");
#if PORT_DEBUG
    {
        const char *bars = getenv("PORT_FBTEST_BARS");

        sFbBars = bars != NULL && atoi(bars) != 0 ? atoi(bars) : 0;
        if (sFbBars) {
            NitroPort_Log("[pokebw2] framebuffer test %d (PORT_FBTEST_BARS)", sFbBars);
        }
    }
#endif
    StartSound(priority);
    StopAt(3);

    /* The main thread only watches: the game's own threads do the work.
     * A game that stops making frames may be waiting for a part of the
     * port that isn't done yet, and then the HOME menu must still work. */
    while (aptMainLoop()) {
        svcSleepThread(1000000000LL);
#if PORT_DEBUG
        {
            /* (the threads' census every 30 s: a thread left over each time
             * something runs shows as a count that grows) */
            extern void NitroPort_ThreadCensus(const char *why);
            static int censusTick;

            /* (only with PORT_CENSUS=1: with it every 30 s, the closed
             * program's process stayed behind on the console (a zombie
             * "3dsx_app" in Rosalina's process list), its image still
             * taking 39.5 MB: the next launch had 23.9 + 23.9 MB instead
             * of 54.6 + 32 and its graphics and sound were garbled, until
             * the console restarted. Found by bisection on 2026-12-28: a
             * zombie after every close of the debug build, none with the
             * census off or in the release build, which never had it.
             * Its svcOpenThread / svcGetThreadIdealProcessor /
             * svcGetResourceLimit calls close what they open; which of
             * them keeps the process isn't known) */
            if (censusTick++ % 30 == 0 && getenv("PORT_CENSUS") != NULL && atoi(getenv("PORT_CENSUS")) != 0) {
                NitroPort_ThreadCensus("every 30 s");
            }
        }
#endif
        GpuHangWatch();
        LogFlush();
        if (sFrame != lastFrame) {
            lastFrame = sFrame;
            stalledSeconds = 0;
        } else if (++stalledSeconds == 10) {
            NitroPort_Log("[pokebw2] no frame for 10 seconds (frame %lu): the game is waiting for "
                          "a part of the port that isn't done yet", sFrame);
            for (int w = 0; w < 8; w++) {
                if (NitroPort_Where[w] != NULL) {
                    NitroPort_Log("[where] %d: %s", w, NitroPort_Where[w]);
                }
            }
            NitroPort_Gx3dStateDump();
            /* What the game last asked for, to say which part: the sound
             * driver's commands, and how it read V-count between frames
             * (a spin-poll would show thousands of reads). */
            NitroPort_SoundRingDump();
            NitroPort_VCountReadDump();
            NitroPort_SpinDump();
            NitroPort_SoundAlarmDump();
            NitroPort_ThreadDump();
            LogFlush();
        }
        if (__atomic_load_n(&sGameTerminated, __ATOMIC_SEQ_CST)) {
#if PORT_DEBUG
            /* (PORT_QUIT_LAUNCH=/3ds/ftpd.3dsx, debug builds: after
             * START+SELECT's close, that 3dsx launched by Rosalina's loader,
             * as the Homebrew Launcher would: ftpd at once, for testing) */
            if (Port_QuitByKeys && getenv("PORT_QUIT_LAUNCH") != NULL) {
                HbLoaderTarget(getenv("PORT_QUIT_LAUNCH"));
            }
#endif
            /* (the game stopped itself: closed as from the HOME menu) */
            SuspendHook(APTHOOK_ONEXIT, NULL);
            break;
        }
        if (Debug_RestartRequested() || __atomic_load_n(&sResetRequested, __ATOMIC_SEQ_CST)) {
            /* (the network console's restart or the game's soft reset: the
             * game set to run again, then the threads parked as for the HOME
             * menu's Close and out through the same exit below) */
            if (sResetRequested) {
                LogFlush();
                Port_RelaunchSelf();
            } else {
                Debug_RelaunchApp();
            }
            SuspendHook(APTHOOK_ONEXIT, NULL);
            restarting = 1;
            break;
        }
    }

    /* Everything that uses a service stopped before exit() closes them:
     * the GPU's and the display's threads are parked (SuspendHook, at
     * APTHOOK_ONEXIT), the game's in its frame hook (or waiting there for
     * the display), the sound's thread ended. */
    __atomic_store_n(&sExiting, 1, __ATOMIC_SEQ_CST);
    if (sPacerThread != NULL) {
        /* (it stops at its next V-blank) */
        threadJoin(sPacerThread, 100000000ULL);
    }
#if PORT_DEBUG
    StopStallWatch();
    NitroPort_Log("[pokebw2] closing: the stall watch stopped");
#endif
    {
        int waited;

        for (waited = 0; waited < 500 && !__atomic_load_n(&sGameParked, __ATOMIC_SEQ_CST); waited++) {
            svcSleepThread(1000000LL);
        }
        NitroPort_Log("[pokebw2] closing: the game's thread %s after %d ms",
                      sGameParked ? "parked" : "waiting (not parked)", waited);
    }
    if (sSoundThread != NULL) {
        __atomic_store_n(&sSoundThreadRunning, 0, __ATOMIC_RELEASE);
        if (R_FAILED(threadJoin(sSoundThread, 500000000ULL))) {
            NitroPort_Log("[pokebw2] closing: the sound's thread STILL RUNNING");
        }
    }
    StopWorkerThreads();
    LogFlush();
    {
        /* (the pack's read log, for the next start: the game parked, the
         * sound ended, nothing reads the pack) */
        extern void NitroPort_PakWarmSave(void);

        NitroPort_PakWarmSave();
    }
    /* (each step logged and written as it goes: a close that hangs shows
     * where) */
    NitroPort_Log("[pokebw2] closing: the network");
    LogFlush();
    {
        extern void NitroPort_NetShutdown(void);

        NitroPort_NetShutdown();
    }
    NitroPort_Log("[pokebw2] closing: the network console");
    LogFlush();
    /* (the debug server's thread wakes every second in select()) */
    if (DbgHarness()) {
        Debug_Shutdown();
    }
    /* The system's own threads, which exit() doesn't stop: the DSP's, and
     * the GSP's event thread, which wakes at every V-blank and signals
     * through the address arbiter exit() closes (it crashed there, Luma
     * dumps 11 and 12). The GPU's and the display's threads are parked
     * between frames, so the GPU is idle. */
    NitroPort_Log("[pokebw2] closing: the DSP");
    LogFlush();
    if (sNdspAvailable) {
        ndspExit();
    }
    if (sGpuOn) {
        /* (citro3d's close waits for the GPU: with the GPU's thread still in
         * its work, the GPU is stuck, and the close would wait for good --
         * the console frozen, 2026-11-27. Left open then: the system frees
         * it with the program.) */
        if (__atomic_load_n(&sGateBusy[GATE_GPU], __ATOMIC_SEQ_CST)) {
            NitroPort_Log("[pokebw2] closing: the GPU's thread didn't park (the GPU stuck?): citro3d left open");
        } else {
            NitroPort_Log("[pokebw2] closing: citro3d");
            LogFlush();
            NitroPort_PicaExit();
        }
    }
    NitroPort_Log("[pokebw2] closing: the screens");
    LogFlush();
    gfxExit();
    LogMemoryRegions("closing");
    NitroPort_Log("[pokebw2] closed %s", restarting ? "to restart" : "from the HOME menu");
    LogFlush();
    NitroPort_CardFlush();
    exit(0);
}
