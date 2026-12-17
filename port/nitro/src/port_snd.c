/*
 * The sound driver: the real NitroSDK ARM7 sequencer, running on the 3DS's
 * CPU on an audio clock of its own.
 *
 * Black 2's sound is Nintendo's ARM7 sound driver: the sequencer, envelopes,
 * channel allocation and mixer. It is not in the game's code; it is the
 * NitroSDK's ARM7 library. `port/nitro/arm7/` holds the original C (pret's
 * decompilation of it), compiled with SDK_ARM7 and its every global renamed
 * N7_* so that it doesn't collide with the ARM9 library's. This file gives
 * it what the ARM7 gave it:
 *
 *   - the ARM9's command packets, queued by NitroPort_HandleSound (the PXI
 *     sender) and popped by the patched snd_command.c;
 *   - an alarm clock (NitroPort_SoundAlarmStart/Stop), its replies queued
 *     for the game's thread (NitroPort_SoundPumpReplies);
 *   - a lock around the shared work (NitroPort_SoundSharedLock/Unlock);
 *   - channel key-ons, on a real audio clock (NitroPort_SoundChannelStart);
 *   - the speaker: NitroPort_SoundRender, called by the 3DS program's audio
 *     thread.
 *
 * The arm7 sources' patches are the reference port's NitroSDK patches
 * 0018-0023 (docs/3ds-port.md).
 *
 * The host build has no ARM7 driver (the DS's 32-bit pointers and the
 * platform's clock): there, the driver is the silent stub that answers the
 * command protocol so that the game keeps running.
 */
#include <nitro.h>
#include <nitro_port.h>
#include <nitro_port_sound_chip.h>
#include <nitro/snd.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __3DS__
#include <nitro_port_snd.h>
#include "port_platform.h"

#define SND_PROC_INTERVAL 0xAA8u

#define SOUND_QUEUE_CAPACITY 32u
#define SOUND_ALARM_CAPACITY 128u
/* In samples: 2728 * 64 * 32768 / 33513982 = 170.7. The phase below counts
 * in 1/33513982ths of a sample. (It was taken for 2728 microseconds once,
 * and music played 1.9 times too fast.) */
#define SOUND_BUS_CLOCK 33513982ull
#define SOUND_TICK_SAMPLES ((uint64_t)SND_PROC_INTERVAL * 64u * sSoundRate)

/* The output's samples a second: NITRO_SOUND_RATE, or another set by
 * NitroPort_SetSoundRate before the sound starts (half as an Old 3DS: the
 * mixing is most of the sound's time) */
static uint32_t sSoundRate = NITRO_SOUND_RATE;

void NitroPort_SetSoundRate(uint32_t rate)
{
    sSoundRate = rate ? rate : NITRO_SOUND_RATE;
}

/* The ARM7 copy of the SDK's own functions and shared globals (the port's
 * arm7 build, its globals renamed N7_*; see the Makefile). */
static NitroSoundChip sChip;
static volatile unsigned int sLock;   /* (taken by the game's thread and the audio thread) */
static volatile int sReady;           /* (set by NitroPort_ResetSoundState) */
static const SNDCommand *sPending[SOUND_QUEUE_CAPACITY];
static unsigned sHead, sCount;
static u32 sAlarmReplies[SOUND_ALARM_CAPACITY];
/* (the [audio] line) The sound clock each reply was queued at, and how far
 * the sound ran on before the game's thread got it: a music stream is
 * asked for its refills by these, and one that comes too late lets the
 * sound chip play part of its ring not yet refilled (a crackle). */
static uint64_t sAlarmQueued[SOUND_ALARM_CAPACITY];
static uint64_t sReplyLagMax;
static unsigned sReplyLate, sReplies;
static unsigned sAlarmHead, sAlarmCount;
static uint64_t sClock, sTickPhase;

typedef struct PortSoundAlarm {
    uint64_t due;
    uint64_t period;
    u32 message;
    int active;
} PortSoundAlarm;
static PortSoundAlarm sAlarms[16];

/* (for the [slow] lines: the longest wait for the lock in a pump, the
 * longest a reply took, and the longest the sound thread held it mixing) */
uint64_t NitroPort_SoundPumpLockWaitMax, NitroPort_SoundPumpReplyMax, NitroPort_SoundHoldMax;

static void sound_lock(void)
{
    unsigned spins = 0;

    while (__sync_lock_test_and_set(&sLock, 1u)) {
        while (__atomic_load_n(&sLock, __ATOMIC_RELAXED)) {
            /* Short critical sections, so spin a little; then sleep, never
             * the ARM9 OS scheduler. The sound thread outranks the game's,
             * so on the same core a lock the game holds is only let go if
             * the sound thread stops spinning. */
            if (++spins >= 64u) {
                NitroPortPlatform_Sleep(50);
                spins = 0;
            }
        }
    }
}
static void sound_unlock(void)
{
    __sync_lock_release(&sLock);
}

/* ARM9 SDK status getters share this lock with the real ARM7 driver. */
void NitroPort_SoundSharedLock(void)
{
    sound_lock();
}
void NitroPort_SoundSharedUnlock(void)
{
    sound_unlock();
}

void NitroPort_ResetSoundState(void)
{
    sound_lock();
    sHead = sCount = 0;
    sAlarmHead = sAlarmCount = 0;
    sClock = sTickPhase = 0;
    memset(sAlarms, 0, sizeof(sAlarms));
    NitroSound_Reset(&sChip, sSoundRate);
    /* Smooth sampled sounds, as the DS's own output (and emulators) give
     * them: held samples sound harsh, with a hiss above the music. */
    sChip.interpolate = 1;
    /* Executes Nintendo's ARM7 init, but not its OS/CreateThread path. */
    N7_SND_Init(0);
    __atomic_store_n(&sReady, 1, __ATOMIC_RELEASE);
    sound_unlock();
}

/* Called only while the audio lock is held, from the patched ARM7
 * snd_command.c's original SND_CommandProc. */
const SNDCommand *NitroPort_SoundPopCommand(void)
{
    const SNDCommand *result;

    if (!sCount) {
        return NULL;
    }
    result = sPending[sHead];
    sHead = (sHead + 1u) % SOUND_QUEUE_CAPACITY;
    --sCount;
    return result;
}

/* The PXI sender's packet: a chain of commands in the game's memory. The
 * patched snd_command.c walks it. */
void NitroPort_HandleSound(int tag, u32 data, BOOL err)
{
    const SNDCommand *command;

    (void)tag;
    if (err || data == 0u) {
        return; /* request-command-proc wakeup */
    }
    for (command = (const SNDCommand *)(uptr)data; command != NULL; command = command->next) {
        NitroPort_SoundRingCommand(command->id);
    }
    sound_lock();
    if (sCount == SOUND_QUEUE_CAPACITY) {
        sound_unlock();
        NitroPort_Log("[nitro] ARM7 sound queue overrun");
        return;
    }
    sPending[(sHead + sCount) % SOUND_QUEUE_CAPACITY] = (const SNDCommand *)(uptr)data;
    ++sCount;
    /* Taken at once, as the DS's ARM7 takes them within a tick: left for
     * the sound thread, they waited for its next buffer (15.6 ms on the
     * 3DS), and the game waits for some (SND_WaitForCommandProc: starting
     * a field's music, three times, the game standing still meanwhile). */
    if (__atomic_load_n(&sReady, __ATOMIC_ACQUIRE)) {
        N7_SND_CommandProc();
        N7_SND_UpdateSharedWork();
    }
    sound_unlock();
}

/* Called by the ARM7 driver's SND_StartChannel (its patch), under the audio
 * lock, before it sets the channel's enable bit. */
void NitroPort_SoundChannelStart(int channel)
{
    NitroSound_KeyOn(&sChip, (unsigned)channel);
}

/* Called by the patched ARM7 snd_alarm.c under the audio lock. Values are
 * in OS ticks (1/64 of the original DS CPU clock), as in the SDK. */
void NitroPort_SoundAlarmStart(int no, u64 tick, u64 period, u32 message)
{
    if ((unsigned)no >= 16u) {
        return;
    }
    sAlarms[no].due = sClock + tick;
    sAlarms[no].period = period;
    sAlarms[no].message = message;
    sAlarms[no].active = 1;
}
void NitroPort_SoundAlarmStop(int no)
{
    if ((unsigned)no < 16u) {
        sAlarms[no].active = 0;
    }
}

/* (the [sndparts] line) NitroPort_SoundRender's time by its parts, in
 * ticks: waiting for the lock, the driver's commands, the mix, the
 * sequencer's ticks; and the mixes' frames and channels */
extern uint64_t NitroPort_SoundParts[12];   /* (port_sound_chip.c's) */

static void sound_tick(void)
{
    unsigned i;

    /* One original SND_Main iteration, precisely the driver's order. */
    N7_SND_UpdateExChannel();
    N7_SND_CommandProc();
    N7_SND_SeqMain(TRUE);
    N7_SND_ExChannelMain(TRUE);
    N7_SND_UpdateSharedWork();
    (void)N7_SND_CalcRandom();

    sClock += SND_PROC_INTERVAL;
    for (i = 0; i < 16u; ++i) {
        PortSoundAlarm *a = &sAlarms[i];

        if (!a->active || sClock < a->due) {
            continue;
        }
        if (sAlarmCount < SOUND_ALARM_CAPACITY) {
            sAlarmReplies[(sAlarmHead + sAlarmCount) % SOUND_ALARM_CAPACITY] = a->message;
            sAlarmQueued[(sAlarmHead + sAlarmCount) % SOUND_ALARM_CAPACITY] = sClock;
            ++sAlarmCount;
        }
        if (a->period) {
            a->due += a->period;
        } else {
            a->active = 0;
        }
    }
}

/* Audio-side clock, completely independent of game frames and OS_Halt.
 * Exactly sSoundRate output samples (32768) correspond to one second; an original
 * sequencer tick fires every 5.2095 ms (SOUND_TICK_SAMPLES), including
 * fractional sample timing.
 *
 * Mixed a stretch at a time: up to the next tick (about 171 samples), with
 * the lock held for one stretch only, so the game never waits for long. */
void NitroPort_SoundRender(int16_t *stereo, size_t frames)
{
    size_t done = 0;

    if (!stereo) {
        return;
    }
    if (!__atomic_load_n(&sReady, __ATOMIC_ACQUIRE)) {
        memset(stereo, 0, frames * 4u);
        return;
    }
    while (done < frames) {
        uint64_t toTick;
        size_t n;

        uint64_t h0;

        {
            uint64_t w0 = NitroPortPlatform_Ticks();

            sound_lock();
            h0 = NitroPortPlatform_Ticks();
            NitroPort_SoundParts[0] += h0 - w0;
        }
        if (sCount) {
            N7_SND_CommandProc();
            N7_SND_UpdateSharedWork();
        }
        {
            uint64_t t1 = NitroPortPlatform_Ticks();

            NitroPort_SoundParts[1] += t1 - h0;
            h0 = t1;
        }
        /* Samples until the one that reaches the next tick, included. */
        toTick = (SOUND_TICK_SAMPLES - sTickPhase + SOUND_BUS_CLOCK - 1u) / SOUND_BUS_CLOCK;
        n = frames - done;
        if (toTick < n) {
            n = (size_t)toTick;
        }
        NitroSound_Mix(&sChip, stereo + 2u * done, n);
        {
            uint64_t t2 = NitroPortPlatform_Ticks();

            NitroPort_SoundParts[2] += t2 - h0;
            NitroPort_SoundParts[4] += n;
            h0 = t2;
        }
        sTickPhase += SOUND_BUS_CLOCK * (uint64_t)n;
        if (sTickPhase >= SOUND_TICK_SAMPLES) {
            sTickPhase -= SOUND_TICK_SAMPLES;
            sound_tick();
            NitroPort_SoundParts[3] += NitroPortPlatform_Ticks() - h0;
            NitroPort_SoundParts[5]++;
        }
        {
            uint64_t h = NitroPortPlatform_Ticks() - h0;

            if (h > NitroPort_SoundHoldMax) {
                NitroPort_SoundHoldMax = h;
            }
        }
        sound_unlock();
        done += n;
    }
    /* The game stopped halting: the port's clock drives its V-blanks,
     * timers and alarm replies (nitro_port.h), as the DS's hardware would. */
    if (NitroPort_FrameStalled()) {
        NitroPort_StallPump();
    }
}

/* (an Old 3DS, the DSP's voices: port_sound_dsp.c, main_3ds.c's sound
 * thread) The sound driver a tick at a time, on the DSP's clock instead of
 * the mixed samples': the driver's commands, the CPU's channels (those not
 * in sChip.dspMask, the streams) mixed up to the next tick into stereo
 * (room for capacity frames), the tick, then sync (under the lock, the
 * registers as the tick left them: the DSP's voices made to follow them).
 * Returns the frames mixed; *ticked, whether the tick came (capacity can
 * stop short of it). */
size_t NitroPort_SoundStep(int16_t *stereo, size_t capacity, int *ticked, void (*sync)(NitroSoundChip *, void *),
                           void *arg)
{
    uint64_t toTick, h0;
    size_t n;

    *ticked = 0;
    if (!__atomic_load_n(&sReady, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    {
        uint64_t w0 = NitroPortPlatform_Ticks();
        sound_lock();
        h0 = NitroPortPlatform_Ticks();
        NitroPort_SoundParts[0] += h0 - w0;
    }
    if (sCount) {
        N7_SND_CommandProc();
        N7_SND_UpdateSharedWork();
    }
    {
        uint64_t t1 = NitroPortPlatform_Ticks();
        NitroPort_SoundParts[1] += t1 - h0;
        h0 = t1;
    }
    toTick = (SOUND_TICK_SAMPLES - sTickPhase + SOUND_BUS_CLOCK - 1u) / SOUND_BUS_CLOCK;
    n = toTick < capacity ? (size_t)toTick : capacity;
    if (n) {
        NitroSound_Mix(&sChip, stereo, n);
    }
    {
        uint64_t t2 = NitroPortPlatform_Ticks();
        NitroPort_SoundParts[2] += t2 - h0;
        NitroPort_SoundParts[4] += n;
        h0 = t2;
    }
    sTickPhase += SOUND_BUS_CLOCK * (uint64_t)n;
    if (sTickPhase >= SOUND_TICK_SAMPLES) {
        sTickPhase -= SOUND_TICK_SAMPLES;
        sound_tick();
        NitroPort_SoundParts[3] += NitroPortPlatform_Ticks() - h0;
        NitroPort_SoundParts[5]++;
        *ticked = 1;
        if (sync) {
            sync(&sChip, arg);
        }
    }
    {
        uint64_t h = NitroPortPlatform_Ticks() - h0;
        if (h > NitroPort_SoundHoldMax) {
            NitroPort_SoundHoldMax = h;
        }
    }
    sound_unlock();
    if (NitroPort_FrameStalled()) {
        NitroPort_StallPump();
    }
    return n;
}
/* (under the lock: the sync's) The channels the game's side drives itself
 * (streams, cries: NNS_SndStrm, NNS_SndWaveOut), not the sequencer's. */
uint32_t NitroPort_SoundLockedChannels(void)
{
    return N7_SND_GetLockedChannel(0) | N7_SND_GetLockedChannel(1u /* SND_LOCK_IMPLIED_ALLOC_CHANNEL */);
}
/* Called by the game thread (the frame hook), NOT the audio thread: the
 * alarms' replies go back through the virtual ARM9 FIFO. */

void NitroPort_SoundPumpReplies(void)
{
    for (;;) {
        u32 msg;
        uint64_t w0 = NitroPortPlatform_Ticks(), w1;

        sound_lock();
        w1 = NitroPortPlatform_Ticks();
        if (w1 - w0 > NitroPort_SoundPumpLockWaitMax) {
            NitroPort_SoundPumpLockWaitMax = w1 - w0;
        }
        if (!sAlarmCount) {
            sound_unlock();
            break;
        }
        msg = sAlarmReplies[sAlarmHead];
        {
            uint64_t lag = sClock - sAlarmQueued[sAlarmHead];

            sReplies++;
            if (lag > sReplyLagMax) {
                sReplyLagMax = lag;
            }
            if (lag >= 2u * SND_PROC_INTERVAL) {
                sReplyLate++;
            }
        }
        sAlarmHead = (sAlarmHead + 1u) % SOUND_ALARM_CAPACITY;
        --sAlarmCount;
        sound_unlock();
        w0 = NitroPortPlatform_Ticks();
        NitroPort_Arm7Reply(PXI_FIFO_TAG_SOUND, msg, FALSE);
        w1 = NitroPortPlatform_Ticks();
        if (w1 - w0 > NitroPort_SoundPumpReplyMax) {
            NitroPort_SoundPumpReplyMax = w1 - w0;
        }
    }
}

/* (the [audio] line) The replies passed on since the last call, how many of
 * them two sound ticks (10.4 ms of sound) or more after they were due, and
 * the longest wait, in ms of sound. */
void NitroPort_SoundReplyLag(unsigned *replies, unsigned *late, float *maxMs)
{
    sound_lock();
    *replies = sReplies;
    *late = sReplyLate;
    *maxMs = (float)sReplyLagMax * 64.0f / 33513.982f;
    sReplies = sReplyLate = 0;
    sReplyLagMax = 0;
    sound_unlock();
}

/* The stall detector's alarm tell-all: replies waiting to reach the game's
 * thread, and how many alarms are armed. */
void NitroPort_SoundAlarmDump(void)
{
    unsigned i;
    int armed = 0;

    sound_lock();
    NitroPort_Log("[alarm] %u replies queued; clock %llu", sAlarmCount,
                  (unsigned long long)sClock);
    for (i = 0; i < 16u; i++) {
        if (sAlarms[i].active) {
            armed++;
        }
    }
    sound_unlock();
    NitroPort_Log("[alarm] %d alarms armed", armed);
}
#else
/* The host build: the game's command protocol is answered, but no sequencer
 * runs (the ARM7 sources are built for the 3DS only). */
static SNDSharedWork *sSharedWork;
static u32 sFinishTag;
static BOOL sReported;

void NitroPort_ResetSoundState(void)
{
    sSharedWork = NULL;
    sFinishTag = 0;
    sReported = FALSE;
}

void NitroPort_HandleSound(int tag, u32 data, BOOL err)
{
    SNDCommand *command;

    (void)tag;
    if (err || data == 0) {
        return;
    }
    command = (SNDCommand *)(uptr)data;
    while (command != NULL) {
        NitroPort_SoundRingCommand(command->id);
        if (command->id == SND_COMMAND_SHARED_WORK) {
            sSharedWork = (SNDSharedWork *)(uptr)command->arg[0];
        }
        command = command->next;
    }
    sFinishTag++;
    if (sSharedWork != NULL) {
        sSharedWork->finishCommandTag = sFinishTag;
    }
    if (!sReported) {
        sReported = TRUE;
        NitroPort_Log("[nitro] the host build has no ARM7 sound driver");
    }
}

void NitroPort_SoundSharedLock(void) {}
void NitroPort_SoundSharedUnlock(void) {}
const SNDCommand *NitroPort_SoundPopCommand(void) { return NULL; }
void NitroPort_SoundChannelStart(int channel) { (void)channel; }
void NitroPort_SoundAlarmStart(int no, u64 tick, u64 period, u32 message)
{
    (void)no; (void)tick; (void)period; (void)message;
}
void NitroPort_SoundAlarmStop(int no) { (void)no; }
void NitroPort_SoundRender(int16_t *stereo, size_t frames)
{
    if (stereo != NULL) {
        memset(stereo, 0, frames * 4u);
    }
}
void NitroPort_SoundPumpReplies(void) {}
#endif

/* The last sound commands, for the stall detector: when the game freezes
 * waiting on the driver, the ring says what it last asked for. */
#define SND_RING 32
static u32 sRing[SND_RING];
static u32 sRingNext;

void NitroPort_SoundRingCommand(u32 id)
{
    sRing[sRingNext % SND_RING] = id;
    sRingNext++;
}

void NitroPort_SoundRingDump(void)
{
    u32 i, n = sRingNext < SND_RING ? sRingNext : SND_RING;
    char line[8 * 9 + 1];   /* (a line: 8 commands, " %08lx" each) */

    NitroPort_Log("[sndring] the last %lu sound commands:", (unsigned long)n);
    line[0] = '\0';
    for (i = 0; i < n; i++) {
        u32 id = sRing[(sRingNext - n + i) % SND_RING];
        char item[12];

        snprintf(item, sizeof(item), " %08lx", (unsigned long)id);
        strcat(line, item);
        if ((i & 7u) == 7u || i + 1 == n) {
            NitroPort_Log("[sndring]%s", line);
            line[0] = '\0';
        }
    }
}

