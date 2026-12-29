/*
 * Input recording and playback (debug_pad.c): the frame's effective input
 * (real buttons, the recording, and the scripts combined) is what the game
 * sees; a recording captures it one record per game frame, and playing one
 * replaces the real input frame by frame, looping at the end.
 *
 * The recording stays in RAM while the game runs (at most PADREC_MAX_BYTES)
 * and is written to input.bin when recording stops or the game exits; the
 * console's GET /input.bin fetches it. A playback file is uploaded as
 * input-play.bin (PUT /input-play.bin), or played from launch with
 * PORT_PAD_PLAY=1 in env.txt.
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "debug_debug.h"
#include "debug_internal.h"

#define PADREC_MAX_BYTES (12u * 1024 * 1024)

/* One game frame's input. The frame number is kept so a recording can be
 * checked against the run that made it.
 *
 * A record is taken when the game reads the keys (NitroPort_GameFrameInput,
 * from GFL_HIDUpdate: once a frame of the game's), and played back there:
 * `kind` PADREC_GAME_FRAME. Older recordings (kind 0) have a record per
 * frame hook, which is every halt of the game's CPU: while it loads it
 * halts more often, or the port raises its V-blanks by the clock, so their
 * playback slipped against the game at map changes (2026-12-03). They
 * still play as they were made.
 *
 * While a recording is made or a game-frame one is played from launch, the
 * game's random seeds are fixed and its clock runs on its frames
 * (Pad_Deterministic): the replay then meets the same people walking, the
 * same encounters and the same time of day. */
#define PADREC_GAME_FRAME 1u

typedef struct {
    u32 frame;
    u16 held;
    u8 tx, ty;   /* touch position on the DS screen */
    u8 touch;    /* the touch is down */
    u8 kind;     /* PADREC_GAME_FRAME, or 0 (a record per frame hook) */
    u8 pad[2];   /* "GF" with PADREC_GAME_FRAME */
} PadRecFrame; /* 12 bytes */

static PadRecFrame *s_rec;
static u32 s_rec_count, s_rec_cap;
static int s_recording;
/* (the recording grows on the game's thread, once a frame, and is written
 * from the network console's: its count, and the buffer that realloc may
 * move, under this lock; 1 is LightLock_Init's unlocked state) */
static LightLock s_rec_lock = 1;

static PadRecFrame *s_play;
static u32 s_play_count, s_play_index;
static int s_playing;
static int s_play_game;          /* the playback is a record per game frame */
static PadRecFrame s_play_last;  /* the record the game read last */
static PadRecFrame s_cur;        /* the input of the latest frame hook */
static u32 s_game_frames;        /* the game's key reads since launch */
static int s_deterministic;
static u32 s_seeds;
/* (PORT_PAD_PLAY_ONCE=1: the playback played once, not looped, and ended
 * early at its first START+SELECT, the recording's close: then the real
 * input again and "[debug] pad playback done" in the log, where a scripted
 * walk's measuring ends; port/tools/scripted_run.sh waits for it) */
static int s_play_once;
static int s_play_done;
static void play_done(const char *why)
{
    s_playing = 0;
    s_play_done = 1;
    NitroPort_Log("[debug] pad playback done (%s: record %lu of %lu, game frame %lu)", why,
                  (unsigned long)s_play_index, (unsigned long)s_play_count, (unsigned long)s_game_frames);
    Debug_FlushLog();
}
int Pad_PlayDone(void)
{
    return s_play_done;
}
int Pad_PlayState(u32 *index, u32 *count)
{
    if (index) {
        *index = s_play_index;
    }
    if (count) {
        *count = s_play_count;
    }
    return s_play_done ? 2 : s_playing ? 1 : 0;
}

static void Pad_PlayAdvance(void);

static void reserve(u32 need)
{
    u32 cap;

    if (need <= s_rec_cap) {
        return;
    }
    cap = s_rec_cap != 0 ? s_rec_cap : 65536;
    while (cap < need) {
        cap *= 2;
    }
    if ((u64)cap * sizeof(PadRecFrame) > PADREC_MAX_BYTES) {
        cap = PADREC_MAX_BYTES / sizeof(PadRecFrame);
    }
    if (cap <= s_rec_cap) {
        return;
    }
    s_rec = (PadRecFrame *)realloc(s_rec, (size_t)cap * sizeof(PadRecFrame));
    if (s_rec != NULL) {
        s_rec_cap = cap;
    }
}

void Pad_Record(void)
{
    if (s_recording) {
        return;
    }
    if (s_rec == NULL) {
        LightLock_Lock(&s_rec_lock);
        s_rec_count = 0;
        reserve(65536);
        LightLock_Unlock(&s_rec_lock);
        if (s_rec == NULL) {
            NitroPort_Log("[debug] pad record: no memory");
            return;
        }
    }
    s_recording = 1;
    NitroPort_Log("[debug] pad recording (frame %lu)", Debug_Frame());
}

void Pad_StopRecord(void)
{
    if (!s_recording) {
        return;
    }
    s_recording = 0;
    NitroPort_Log("[debug] pad recording stopped: %lu frames", (unsigned long)s_rec_count);
}

int Pad_Recording(void)
{
    return s_recording;
}

int Pad_WriteRecord(const char *path)
{
    FILE *file;
    PadRecFrame *copy;
    u32 count;
    size_t n;

    /* (a copy as it is now, written after: the game's thread isn't held
     * for the SD card) */
    LightLock_Lock(&s_rec_lock);
    count = s_rec_count;
    copy = count != 0 ? (PadRecFrame *)malloc((size_t)count * sizeof(PadRecFrame)) : NULL;
    if (copy != NULL) {
        memcpy(copy, s_rec, (size_t)count * sizeof(PadRecFrame));
    }
    LightLock_Unlock(&s_rec_lock);
    if (copy == NULL) {
        return 0;
    }
    file = fopen(path, "wb");
    if (file == NULL) {
        free(copy);
        return 0;
    }
    n = fwrite(copy, sizeof(PadRecFrame), count, file);
    fclose(file);
    free(copy);
    NitroPort_Log("[debug] pad wrote %u frames to %s", (unsigned)n, path);
    return n == count;
}

void Pad_OnFrame(u16 held, int touchDown, u16 tx, u16 ty)
{
    /* An old recording's record advances once a frame hook, after the game
     * has had this one's input. */
    if (!s_play_game) {
        Pad_PlayAdvance();
    }
    s_cur.held = held;
    s_cur.tx = (u8)tx;
    s_cur.ty = (u8)ty;
    s_cur.touch = touchDown ? 1 : 0;
}

int Pad_GameFrame(u16 *held, int *touchDown, u16 *tx, u16 *ty)
{
    int played = 0;

    s_game_frames++;
    if (s_playing && s_play_game && s_play_count != 0 && s_play_once &&
        (s_play[s_play_index].held & (KEY_START | KEY_SELECT)) == (KEY_START | KEY_SELECT)) {
        play_done("the recording's START+SELECT");
        memset(&s_play_last, 0, sizeof(s_play_last));
    }
    if (s_playing && s_play_game && s_play_count != 0) {
        s_play_last = s_play[s_play_index];
        *held = s_play_last.held;
        *touchDown = s_play_last.touch != 0;
        *tx = s_play_last.tx;
        *ty = s_play_last.ty;
        Pad_PlayAdvance();
        played = 1;
    }
    if (!s_recording) {
        return played;
    }
    LightLock_Lock(&s_rec_lock);
    if (s_rec_count == s_rec_cap) {
        reserve(s_rec_cap * 2);
    }
    if (s_rec_count == s_rec_cap) {
        /* The limit: stop rather than drop frames. */
        LightLock_Unlock(&s_rec_lock);
        Pad_StopRecord();
        return played;
    }
    s_rec[s_rec_count] = played ? s_play_last : s_cur;
    s_rec[s_rec_count].frame = s_game_frames;
    s_rec[s_rec_count].kind = PADREC_GAME_FRAME;
    s_rec[s_rec_count].pad[0] = 'G';   /* (with kind: the old ones' bytes here were whatever) */
    s_rec[s_rec_count].pad[1] = 'F';
    s_rec_count++;
    LightLock_Unlock(&s_rec_lock);
    return played;
}

u32 Pad_GameFrames(void)
{
    return s_game_frames;
}

void Pad_SetDeterministic(int on)
{
    s_deterministic = on;
    NitroPort_Log("[debug] pad: fixed random seeds and a clock on game frames %s", on ? "on" : "off");
}

int Pad_Deterministic(void)
{
    return s_deterministic;
}

int Pad_PlayingGameFrames(void)
{
    return s_playing && s_play_game;
}

u64 Pad_NextSeed(void)
{
    s_seeds++;
    return 0x0123456789ABCDEFull ^ (0x9E3779B97F4A7C15ull * s_seeds);
}

void Pad_Input(u16 *held, int *touchDown, u16 *tx, u16 *ty)
{
    if (!s_playing) {
        return;
    }
    if (s_play_count == 0) {
        return;
    }
    {
        /* (a game-frame playback: the record the game read last, which the
         * frame hook then leaves as it is) */
        PadRecFrame *f = s_play_game ? &s_play_last : &s_play[s_play_index];

        *held = f->held;
        *touchDown = f->touch != 0;
        *tx = f->tx;
        *ty = f->ty;
    }
}

/* Advances the playback one record per frame; loops at the end. */
void Pad_PlayAdvance(void)
{
    if (!s_playing || s_play_count == 0) {
        return;
    }
    s_play_index++;
    if (s_play_index >= s_play_count) {
        if (s_play_once) {
            play_done("its end");
            return;
        }
        s_play_index = 0;
    }
}

void Pad_Play(const char *path)
{
    FILE *file = fopen(path, "rb");
    long size;
    u32 count;

    if (file == NULL) {
        NitroPort_Log("[debug] pad play: %s not found", path);
        return;
    }
    fseek(file, 0, SEEK_END);
    size = ftell(file);
    fseek(file, 0, SEEK_SET);
    count = (u32)(size / sizeof(PadRecFrame));
    if (count == 0) {
        fclose(file);
        NitroPort_Log("[debug] pad play: %s is empty", path);
        return;
    }
    free(s_play);
    s_play = (PadRecFrame *)malloc((size_t)count * sizeof(PadRecFrame));
    if (s_play == NULL || fread(s_play, sizeof(PadRecFrame), count, file) != count) {
        fclose(file);
        free(s_play);
        s_play = NULL;
        NitroPort_Log("[debug] pad play: cannot load %s", path);
        return;
    }
    fclose(file);
    s_play_count = count;
    s_play_index = 0;
    s_play_game = s_play[0].kind == PADREC_GAME_FRAME && s_play[0].pad[0] == 'G' && s_play[0].pad[1] == 'F';
    memset(&s_play_last, 0, sizeof(s_play_last));
    s_play_once = Debug_EnvInt("PORT_PAD_PLAY_ONCE", 0) != 0;
    s_play_done = 0;
    s_playing = 1;
    NitroPort_Log("[debug] pad playing %lu frames from %s (%s, a record per %s)", (unsigned long)count, path,
                  s_play_once ? "once" : "looping", s_play_game ? "game frame" : "frame hook");
}

void Pad_StopPlay(void)
{
    s_playing = 0;
}

