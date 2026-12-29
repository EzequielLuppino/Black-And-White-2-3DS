#ifndef POKEBW2_DEBUG_INTERNAL_H
#define POKEBW2_DEBUG_INTERNAL_H

/*
 * What the debug harness' files share (debug_internal.h). The harness is
 * compiled apart from the SDK's headers, like main_3ds.c, so the port's
 * memory areas are declared here instead of including nitro/hw.h.
 */
#include <3ds.h>

/* main_3ds.c: the log file, flushed before the console reads it */
void NitroPort_Log(const char *fmt, ...);
void Debug_FlushLog(void);
/* main_3ds.c: the two screen pictures (256x192 RGB555) and the frame count */
const u16 *Debug_Pixels(int engine);
unsigned long Debug_Frame(void);
/* the layers the picture was composed from: the 2D drawer's, the layer in
 * front of the 3D and its alpha (for telling a drawer fault from a
 * compositing one) */
const u16 *Debug_Under(int engine);
const u16 *Debug_Over(int engine);
const u8 *Debug_OverAlpha(int engine);
/* port/nitro: a GX3D command trace (see nitro_port_gx3d.h) */
void NitroPort_Gx3dTrace(unsigned n);

#define DEBUG_DATA_DIR "sdmc:/3ds/Black-And-White-2-3DS"
#define DEBUG_APP_PATH DEBUG_DATA_DIR "/Black-And-White-2-3DS.3dsx"
#define DEBUG_CMD_PATH DEBUG_DATA_DIR "/cmd.txt"
#define DEBUG_ENV_PATH DEBUG_DATA_DIR "/env.txt"
#define DEBUG_LOG_PATH DEBUG_DATA_DIR "/log.txt"
#define DEBUG_LOG_PREV_PATH DEBUG_DATA_DIR "/log-prev.txt"
#define INPUT_REC_PATH DEBUG_DATA_DIR "/input.bin"
#define INPUT_PLAY_PATH DEBUG_DATA_DIR "/input-play.bin"
#define SNAPSHOT_PATH DEBUG_DATA_DIR "/snapshot.bin"
#define DEBUG_CIA_PATH DEBUG_DATA_DIR "/update.cia"

/* The screen the DS pictures fill */
#define DS_SCREEN_W 256
#define DS_SCREEN_H 192

int Debug_EnvInt(const char *name, int fallback);

/* debug_net.c: the HTTP console */
void Net_Start(int port);
void Net_Shutdown(void);
void Net_RequestRestart(void);
int Net_RestartRequested(void);
/* A cmd.txt was uploaded: read it on this frame. Net_TakeCmdPending clears
 * the flag and says whether one is waiting. */
void Net_NoteCmd(void);
int Net_TakeCmdPending(void);
/* Whether the network console runs (PORT_NET builds with PORT_NET_SERVER=1). */
int Net_On(void);
u64 Net_LastRequestTick(void);
u64 Net_LogFetchTick(void);

/* debug_frame.c: the state snapshot taken at a title frame (PORT_SNAP_TITLE),
 * and the sub engine's OBJ state logged with it */
void Frame_TitleOnFrame(void);

/* debug_pad.c: input recording and playback */
void Pad_Record(void);
void Pad_StopRecord(void);
int Pad_Recording(void);
void Pad_Play(const char *path);
void Pad_StopPlay(void);
int Pad_PlayDone(void);
int Pad_PlayState(u32 *index, u32 *count);   /* 0 off, 1 playing, 2 done */
/* The frame's input is what the game will see: record it */
void Pad_OnFrame(u16 held, int touchDown, u16 tx, u16 ty);
/* The recording, when playing, replaces the frame's real input */
void Pad_Input(u16 *held, int *touchDown, u16 *tx, u16 *ty);
/* The game reads its keys (once a game frame): a recording's record taken,
 * or a game-frame playback's given (1, with the input) */
int Pad_GameFrame(u16 *held, int *touchDown, u16 *tx, u16 *ty);
u32 Pad_GameFrames(void);
/* Fixed random seeds and a clock on game frames (recording, or playing a
 * game-frame recording, from launch) */
void Pad_SetDeterministic(int on);
int Pad_Deterministic(void);
int Pad_PlayingGameFrames(void);
u64 Pad_NextSeed(void);
/* Writes the recording to the SD card */
int Pad_WriteRecord(const char *path);

/* debug_remote.c: the cmd.txt scripts */
void Remote_Poll(void);
void Remote_Input(u16 *held, int *touchDown, u16 *tx, u16 *ty);

/* debug_snap.c: state snapshots and the BMP writer */
int Snap_Write(const char *path);
int Snap_WriteBmp(const char *path, const u16 *pixels);

/* debug_frame.c: the periodic frame captures */
void Frame_SetDump(int on);
void Frame_OnFrame(void);
void Frame_WriteNow(void);
/* debug_frame.c: the title's engine pictures at an animation frame */
void NitroPort_TitleSnap(int frame);

#endif /* POKEBW2_DEBUG_INTERNAL_H */
