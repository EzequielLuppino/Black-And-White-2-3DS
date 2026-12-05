/*
 * The periodic frame captures (debug_frame.c): a BMP of each screen every
 * 600 frames, forty pairs, so the console's picture can be followed over a
 * test run. Off with PORT_FRAME_DUMP=0 in env.txt. The capture itself is
 * Snap_WriteBmp's; the snapshot command's pair goes with the state.
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>

#include "debug_debug.h"
#include "debug_internal.h"

#define DUMP_EVERY 360
#define DUMP_MAX 80

static int s_on = 1;
static unsigned long s_next = DUMP_EVERY;
static int s_count;

/* (the DS's display registers, for the capture line) */
extern unsigned char NitroPort_IoReg[];

void Frame_SetDump(int on)
{
    s_on = on;
}

/* One pair now: "mark" the current picture in the log and on the SD card. */
void Frame_WriteNow(void)
{
    char path[96];

    if (s_count >= DUMP_MAX) {
        return;
    }
    snprintf(path, sizeof(path), DEBUG_DATA_DIR "/frame%02d-top.bmp", s_count);
    Snap_WriteBmp(path, Debug_Pixels(0));
    snprintf(path, sizeof(path), DEBUG_DATA_DIR "/frame%02d-bottom.bmp", s_count);
    Snap_WriteBmp(path, Debug_Pixels(1));
    NitroPort_Log("[debug] captured frame%02d at frame %lu dispcnt %02x%02x%02x%02x disp3d %04x%04x",
                  s_count, Debug_Frame(),
                  NitroPort_IoReg[0], NitroPort_IoReg[1], NitroPort_IoReg[2], NitroPort_IoReg[3],
                  NitroPort_IoReg[0x60] | (NitroPort_IoReg[0x61] << 8),
                  NitroPort_IoReg[0x1000 + 0x60] | (NitroPort_IoReg[0x1000 + 0x61] << 8));
    s_count++;
}

void Frame_OnFrame(void)
{
    if (!s_on) {
        return;
    }
    if (Debug_Frame() < s_next) {
        return;
    }
    s_next = Debug_Frame() + DUMP_EVERY;
    Frame_WriteNow();
}

/* A command-free look at the title's sub screen (PORT_SNAP_TITLE): after
 * that many title frames, write one state snapshot and log the sub engine's
 * OBJ state (the OAM the ClAct Kyurem should be in). The cmd.txt console is
 * not always polled while the title runs, so this does not use it. */
extern void NitroPort_Render2dDebugObj(void);

void Frame_TitleOnFrame(void)
{
    static long s_at = -2;
    static long s_frame;
    static int s_done;

    if (s_done) {
        return;
    }
    if (s_at == -2) {
        const char *value = getenv("PORT_SNAP_TITLE");

        s_at = value != NULL ? atol(value) : -1;
    }
    if (s_at < 0 || s_frame++ < s_at) {
        return;
    }
    s_done = 1;
    NitroPort_Log("[debug] title snapshot at title frame %ld", s_frame);
    Snap_Write(SNAPSHOT_PATH);
    NitroPort_Render2dDebugObj();
}

/* The title's two engine pictures at an animation frame, from inside the
 * title's update (PORT_TITLE_SNAP): no window crop and no hold frame, so
 * the pose is the one the natural title shows at that frame. */
void NitroPort_TitleSnap(int frame)
{
    char path[96];

    snprintf(path, sizeof(path), DEBUG_DATA_DIR "/snap-%04d-top.bmp", frame);
    Snap_WriteBmp(path, Debug_Pixels(0));
    snprintf(path, sizeof(path), DEBUG_DATA_DIR "/snap-%04d-bottom.bmp", frame);
    Snap_WriteBmp(path, Debug_Pixels(1));
    NitroPort_Log("[title] snap %d", frame);
}

/* The framebuffers the frame was blitted into (main_3ds.c, after the
 * swap): what the console's screen should be showing. Dumped as raw
 * RGB565 (240x400 top, 240x320 bottom, column runs bottom-up) beside the
 * BMPs, with three pixel samples in the log: the DS picture's top left,
 * middle, bottom right (the 320x240 at x 40 on the top screen). */
void Debug_FrameFb(const void *fbTop, const void *fbBottom, const void *fbTopRight)
{
    static unsigned long s_nextFb = DUMP_EVERY;
    static int s_fbCount;
    char path[96];
    FILE *f;

    if (!s_on || s_fbCount >= DUMP_MAX || Debug_Frame() < s_nextFb) {
        return;
    }
    s_nextFb = Debug_Frame() + DUMP_EVERY;
    if (fbTop != NULL) {
        const u16 *p = (const u16 *)fbTop;

        snprintf(path, sizeof(path), DEBUG_DATA_DIR "/frame%02d-fbtop.raw", s_fbCount);
        f = fopen(path, "wb");
        if (f != NULL) {
            fwrite(p, 1, 240 * 400 * 2, f);
            fclose(f);
        }
        NitroPort_Log("[fb] frame%02d top %p: %04x %04x %04x (frame %lu)", s_fbCount, fbTop,
                      p[40 * 240 + 239], p[200 * 240 + 119], p[359 * 240 + 0], Debug_Frame());
    }
    if (fbTopRight != NULL) {
        const u16 *p = (const u16 *)fbTopRight;

        snprintf(path, sizeof(path), DEBUG_DATA_DIR "/frame%02d-fbright.raw", s_fbCount);
        f = fopen(path, "wb");
        if (f != NULL) {
            fwrite(p, 1, 240 * 400 * 2, f);
            fclose(f);
        }
        NitroPort_Log("[fb] frame%02d right %p: %04x %04x %04x", s_fbCount, fbTopRight,
                      p[40 * 240 + 239], p[200 * 240 + 119], p[359 * 240 + 0]);
    }
    if (fbBottom != NULL) {
        const u16 *p = (const u16 *)fbBottom;

        snprintf(path, sizeof(path), DEBUG_DATA_DIR "/frame%02d-fbbottom.raw", s_fbCount);
        f = fopen(path, "wb");
        if (f != NULL) {
            fwrite(p, 1, 240 * 320 * 2, f);
            fclose(f);
        }
        NitroPort_Log("[fb] frame%02d bottom %p: %04x %04x %04x", s_fbCount, fbBottom,
                      p[0 * 240 + 239], p[160 * 240 + 119], p[319 * 240 + 0]);
    }
    s_fbCount++;
}
