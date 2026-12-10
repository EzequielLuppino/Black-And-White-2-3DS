/*
 * The remote scripts (debug_remote.c): the PC uploads cmd.txt (PUT /cmd.txt
 * on the HTTP console) and the game runs its commands, one line each, in
 * order, deleting the file. Scripts drive a running game on the console:
 * presses and taps that go through the same path as recorded input, waits,
 * snapshots and log marks.
 *
 * Commands:
 *   press KEYS [N]  hold DS buttons for N frames (default 6). KEYS: A B X Y
 *                   S(tart) C(select) L R U D < >, e.g. "press AS 10"
 *   tap X Y [N]     touch the DS screen at (X, Y) for N frames (default 6)
 *   wait N          do nothing for N frames
 *   warp ZONE       fly to zone ZONE's landing place (generated/zones.txt's
 *                   line number - 2), the next idle field frame
 *   snapshot        write snapshot.bin and the screen BMPs
 *   snapshot NAME   the screen BMPs only, as snap-NAME-top/bottom.bmp
 *   layers          the picture's parts as BMPs: the 2D drawer's picture,
 *                   the layer in front of the 3D and its alpha, each engine
 *   line Y [X]      log 16 pixels of engine A's line Y (from X, default 32):
 *                   each one's colour, front layer, window mask and sprites
 *   bgonly N        draw one BG alone (0-3), or -2: the sprites alone over
 *                   white; -1: everything again. For finding a layer's fault
 *   bgoff N         draw without BG N (-1: with every BG)
 *   regs            log engine A's DISPCNT, POWCNT, BLDCNT/ALPHA/Y, MOSAIC,
 *                   the windows and each BG's control word and scroll
 *   pal             log the BG palette's first 32 entries
 *   tile BG X Y     log BG BG's map entry and tile row at screen (X, Y), and
 *                   the palette entries that row's indices use
 *   vram BANK       write an LCDC VRAM bank (0-3) as a 256x192 BMP (what a
 *                   screen showing a bank in display mode 2 shows)
 *   gpu ON          1 the PICA path, or 0 the CPU rasterizer (the DS's own)
 *   gpuedge ON      the outlines drawn by the GPU (1) or the CPU (0)
 *   gpuprof N       the GPU's time step by step over N scenes ([gpuprof])
 *   scale2x ON      the 3D at twice the size (1) or the DS's (0), PORT_3D_SCALE=2
 *   slider N        the 3D slider's value (0-1000) for the port's stereo,
 *                   or -1 the real slider again (PERFORMANCE.MD's P0)
 *   vswap ON        diagnostic: write each vertex colour's red and blue the
 *                   other way round, for comparing both orders on one frame
 *   skiptex HEX     leave that texture's batches out of the GPU's draws until
 *                   the next skiptex says otherwise (which texture is wrong)
 *   titleframe N    hold the title's 3D at animation frame N (queued: a
 *                   following wait lets the screen catch up before a
 *                   snapshot)
 *   record          start input recording (input.bin)
 *   stoprec         stop it
 *   play            play input-play.bin, looping
 *   stopplay        stop it
 *   mark TEXT       write TEXT into the log
 *   frames          log the frame count
 *   restart         relaunch the app (see debug_net.c)
 *   exit            quit the game
 *   env NAME VALUE  set a switch for the rest of the run
 * Lines starting with # are ignored.
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <nitro_port_gx3d.h>

#include "debug_debug.h"
#include "debug_internal.h"

#define MAX_CMDS 256
#define POLL_FIRST 30   /* the first SD poll, in frames */
#define POLL_EVERY_DEFAULT 240 /* and every so many frames after it */
/* A sweep script wants its commands run back to back instead of waiting four
 * seconds of emulated time between each one; PORT_POLL_EVERY sets that gap. */
static int sPollEvery = POLL_EVERY_DEFAULT;

typedef enum {
    CMD_NONE,
    CMD_WAIT,
    CMD_PRESS,
    CMD_TAP,
    CMD_TITLE,
    CMD_SNAP,
} CmdKind;

static struct {
    CmdKind kind;
    u16 keys;
    u16 x, y;
    int frames;
    u32 value;
    char text[48];
    char tag[40];
} s_cmds[MAX_CMDS];
static int s_count, s_next;
static int s_poll = POLL_FIRST;

static u16 parse_keys(const char *s)
{
    static const struct {
        char c;
        u16 bit;
    } keys[] = {
        { 'A', DS_A },     { 'B', DS_B },       { 'X', DS_X },     { 'Y', DS_Y },
        { 'S', DS_START }, { 'C', DS_SELECT },  { 'L', DS_L },     { 'R', DS_R },
        { 'U', DS_UP },    { 'D', DS_DOWN },    { '<', DS_LEFT },  { '>', DS_RIGHT },
    };
    u16 bits = 0;

    for (; *s != '\0' && *s != ' '; s++) {
        size_t i;

        for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
            if (keys[i].c == *s) {
                bits |= keys[i].bit;
            }
        }
    }
    return bits;
}

/* Write the displayed 3D scene's projection and first triangles, for
 * diagnosing a picture: dumpscene in cmd.txt. */
static void dump_scene(void)
{
    const NitroGx3dScene *scene = NitroPort_Gx3dScene();
    FILE *file;
    unsigned i, n;

    if (scene == NULL) {
        NitroPort_Log("[debug] dumpscene: no scene");
        return;
    }
    file = fopen(DEBUG_DATA_DIR "/scene.txt", "w");
    if (file == NULL) {
        NitroPort_Log("[debug] dumpscene: cannot write scene.txt");
        return;
    }
    fprintf(file, "serial %lu count %lu dropped %lu swap %lu screen %lux%lu\n",
            (unsigned long)scene->serial, (unsigned long)scene->count, (unsigned long)scene->dropped,
            (unsigned long)scene->swap_param, (unsigned long)scene->screen_width,
            (unsigned long)scene->screen_height);
    fprintf(file, "proj");
    for (i = 0; i < 16; i++) {
        fprintf(file, " %ld", (long)scene->projection[i]);
    }
    fprintf(file, "\n");
    fprintf(file, "disp3dcnt %08lx swap %lu\n", (unsigned long)scene->disp3dcnt,
            (unsigned long)scene->swap_param);
    fprintf(file, "toon");
    for (i = 0; i < 32; i++) {
        unsigned at = 0x60 + i * 2;

        fprintf(file, " %04x", (unsigned)scene->regs3d[at] | ((unsigned)scene->regs3d[at + 1] << 8));
    }
    fprintf(file, "\n");
    n = scene->count;
    for (i = 0; i < n; i++) {
        const NitroGx3dTriangle *t = &scene->triangles[i];
        int k;

        fprintf(file, "t%u attr %08lx tex %08lx pltt %08lx", i, (unsigned long)t->polygon_attr,
                (unsigned long)t->texture_param, (unsigned long)t->palette_base);
        for (k = 0; k < 3; k++) {
            fprintf(file, " | %ld,%ld w%ld s%ld t%ld c%04x", (long)t->v[k].x, (long)t->v[k].y,
                    (long)t->v[k].clip[3], (long)t->v[k].s, (long)t->v[k].t,
                    (unsigned)t->v[k].color);
        }
        fprintf(file, "\n");
    }
    fclose(file);
    NitroPort_Log("[debug] dumpscene: %lu triangles", (unsigned long)scene->count);
}

/* Runs the commands that happen at once; the press, tap and wait stay
 * queued for Remote_Input. */
static void run_now(const char *line)
{
    char *end;

    if (strncmp(line, "scalemul ", 9) == 0) {
        extern int NitroPort_G3dScaleMul;

        NitroPort_G3dScaleMul = atoi(line + 9);
        if (NitroPort_G3dScaleMul < 1) {
            NitroPort_G3dScaleMul = 1;
        }
        NitroPort_Log("[debug] model scale multiplier %d", NitroPort_G3dScaleMul);
    } else if (strncmp(line, "posscale ", 9) == 0) {
        extern int NitroPort_G3dNoPosScale;

        NitroPort_G3dNoPosScale = atoi(line + 9) != 0;
        NitroPort_Log("[debug] model position scale %s", NitroPort_G3dNoPosScale ? "ignored" : "used");
    } else if (strncmp(line, "weightshift ", 12) == 0) {
        extern int NitroPort_G3dWeightShift;

        NitroPort_G3dWeightShift = atoi(line + 12);
        NitroPort_Log("[debug] NODEMIX weight shift %d", NitroPort_G3dWeightShift);
    } else if (strncmp(line, "basic ", 6) == 0) {
        extern int NitroPort_G3dBasicScale;

        NitroPort_G3dBasicScale = atoi(line + 6) != 0;
        NitroPort_Log("[debug] basic scaling rule %s", NitroPort_G3dBasicScale ? "on" : "off");
    } else if (strncmp(line, "posmode ", 8) == 0) {
        extern int NitroPort_G3dPosScaleMode;

        NitroPort_G3dPosScaleMode = atoi(line + 8);
        NitroPort_Log("[debug] POSSCALE mode %d", NitroPort_G3dPosScaleMode);
    } else if (strncmp(line, "lookat ", 7) == 0) {
        extern int NitroPort_G3dLookAtFlip;

        NitroPort_G3dLookAtFlip = atoi(line + 7) != 0;
        NitroPort_Log("[debug] lookat %s", NitroPort_G3dLookAtFlip ? "camPos - target" : "target - camPos");
    } else if (strncmp(line, "g3dshot", 7) == 0) {
#ifdef SDK_PORT_3DS
        extern const uint16_t *NitroPort_Gx3dAcquireImageEye(int eye);
        extern void NitroPort_Gx3dReleaseImage(const uint16_t *image);
        const uint16_t *image = NitroPort_Gx3dAcquireImageEye(0);

        if (image != NULL) {
            Snap_WriteBmp(DEBUG_DATA_DIR "/g3d-top.bmp", image);
            NitroPort_Gx3dReleaseImage(image);
        }
        NitroPort_Log("[debug] g3d shot %p", (const void *)image);
#endif
    } else if (strncmp(line, "gpu ", 4) == 0) {
        int on = atoi(line + 4);

        NitroPort_Gx3dSetGpu(on != 0);
        NitroPort_Log("[debug] GPU path %s", on != 0 ? "on" : "off (CPU rasterizer)");
    } else if (strncmp(line, "gxrec ", 6) == 0) {
        Debug_GxRecordStart(atol(line + 6));
    } else if (strncmp(line, "texearly ", 9) == 0) {
        extern void NitroPort_PicaSetTexEarly(int on);

        NitroPort_PicaSetTexEarly(atoi(line + 9));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "scenescissor ", 13) == 0) {
        extern void NitroPort_PicaSetSceneScissor(int n);

        NitroPort_PicaSetSceneScissor(atoi(line + 13));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "direct3d ", 9) == 0) {
        extern void NitroPort_PicaSetDirect3d(int on);

        NitroPort_PicaSetDirect3d(atoi(line + 9));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "gpuexp ", 7) == 0) {
        extern void NitroPort_PicaSetGpuExp(int n);

        NitroPort_PicaSetGpuExp(atoi(line + 7));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "texvram ", 8) == 0) {
        extern void NitroPort_PicaSetTexVram(int on);

        NitroPort_PicaSetTexVram(atoi(line + 8));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "prerec ", 7) == 0) {
        extern void NitroPort_PicaSetPreRecord(int on);

        NitroPort_PicaSetPreRecord(atoi(line + 7));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "prepare ", 8) == 0) {
        extern void NitroPort_PicaSetPrepare(int on);

        NitroPort_PicaSetPrepare(atoi(line + 8));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "widehold ", 9) == 0) {
        extern void NitroPort_PicaSetWideHold(int on);

        NitroPort_PicaSetWideHold(atoi(line + 9));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "widecanvas ", 11) == 0) {
        extern void NitroPort_SetWideCanvas(int on);

        NitroPort_SetWideCanvas(atoi(line + 11));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "wide ", 5) == 0) {
        extern void NitroPort_SetWide(int on);

        NitroPort_SetWide(atoi(line + 5));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "flight ", 7) == 0) {
        extern void NitroPort_PicaSetFlight(int on);

        NitroPort_PicaSetFlight(atoi(line + 7));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "presexp ", 8) == 0) {
        extern void NitroPort_PicaSetPresExp(int n);

        NitroPort_PicaSetPresExp(atoi(line + 8));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "fbband ", 7) == 0) {
        extern void NitroPort_PicaSetFbBand(int on);

        NitroPort_PicaSetFbBand(atoi(line + 7));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "help1 ", 6) == 0) {
        extern void NitroPort_PicaSetHelp1(int on);

        NitroPort_PicaSetHelp1(atoi(line + 6));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "drange ", 7) == 0) {
        extern void NitroPort_PicaSetDepthRange(int on);

        NitroPort_PicaSetDepthRange(atoi(line + 7));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "rawdraw ", 8) == 0) {
        extern void NitroPort_PicaSetRawDraw(int on);

        NitroPort_PicaSetRawDraw(atoi(line + 8));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "prespoll ", 9) == 0) {
        extern void NitroPort_PicaSetPresentPollOn(int on);

        NitroPort_PicaSetPresentPollOn(atoi(line + 9));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "warp ", 5) == 0) {
        /* (warp ZONE: flown to the zone's landing place, the next idle field frame) */
        extern void PortDebug_RequestWarp(int zoneId);

        PortDebug_RequestWarp(atoi(line + 5));
    } else if (strncmp(line, "wide800 ", 8) == 0) {
        extern void NitroPort_PicaSetWide800(int on);

        NitroPort_PicaSetWide800(atoi(line + 8));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "eyemerge ", 9) == 0) {
        extern void NitroPort_PicaSetEyeMerge(int on);

        NitroPort_PicaSetEyeMerge(atoi(line + 9));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "interp ", 7) == 0) {
        extern void Display_SetInterpOption(int on);

        Display_SetInterpOption(atoi(line + 7));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "fxcache ", 8) == 0) {
        extern void NitroPort_PicaSetFxCache(int on);

        NitroPort_PicaSetFxCache(atoi(line + 8));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "replay ", 7) == 0) {
        extern void NitroPort_PicaSetReplay(int on);

        NitroPort_PicaSetReplay(atoi(line + 7));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "qread ", 6) == 0) {
        extern void NitroPort_PicaSetQueuedReadback(int on);

        NitroPort_PicaSetQueuedReadback(atoi(line + 6));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "rawthread ", 10) == 0) {
        extern void Display_SetRawThread(int on);

        Display_SetRawThread(atoi(line + 10));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "composeunder ", 13) == 0) {
        extern void NitroPort_PicaSetComposeSkipUnder(int on);

        NitroPort_PicaSetComposeSkipUnder(atoi(line + 13));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "vbpace ", 7) == 0) {
        extern void Display_SetVbPace(int on);

        Display_SetVbPace(atoi(line + 7));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "rawedges ", 9) == 0) {
        NitroPort_Gx3dSetRawEdges(atoi(line + 9));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "presskip ", 9) == 0) {
        extern void Present_SetSkip(int on);

        Present_SetSkip(atoi(line + 9));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "edinplace ", 10) == 0) {
        extern void NitroPort_PicaEdgeInPlace(int on);

        NitroPort_PicaEdgeInPlace(atoi(line + 10));
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "abmark ", 7) == 0) {
        NitroPort_Log("[debug] ab %s", line);
    } else if (strncmp(line, "idpass ", 7) == 0) {
        extern void NitroPort_PicaIdPass(int on);

        NitroPort_PicaIdPass(atoi(line + 7));
        NitroPort_Log("[debug] the opaque IDs written %s", atoi(line + 7) ? "by a second pass" : "by their own draw");
    } else if (strncmp(line, "gpunotex ", 9) == 0) {
        extern void NitroPort_PicaNoTex(int on);

        NitroPort_PicaNoTex(atoi(line + 9));
        NitroPort_Log("[debug] the 3D drawn %s its textures", atoi(line + 9) ? "without" : "with");
    } else if (strcmp(line, "gpubench") == 0) {
        extern void NitroPort_PicaGpuBench(void);

        NitroPort_PicaGpuBench();
        NitroPort_Log("[debug] the GPU's fill measured at the next present");
    } else if (strncmp(line, "gpuprof ", 8) == 0) {
        /* (port_gx3d_pica.c: the GPU's time step by step, N scenes) */
        extern void NitroPort_PicaGpuProfile(int frames);

        NitroPort_PicaGpuProfile(atoi(line + 8));
        NitroPort_Log("[debug] the GPU profiled for %d scenes", atoi(line + 8));
    } else if (strncmp(line, "scale2x ", 8) == 0) {
        extern void NitroPort_PicaSetScene2x(int on);

        NitroPort_PicaSetScene2x(atoi(line + 8));
        NitroPort_Log("[debug] the 3D drawn at %s", atoi(line + 8) ? "twice the size" : "the DS's size");
    } else if (strncmp(line, "gpuedge ", 8) == 0) {
        /* (port_gx3d_pica.c: the outlines by the GPU, 1, or the CPU, 0,
         * from the next scene: both pictures of one moment compared) */
        extern void NitroPort_PicaSetGpuEdges(int on);

        NitroPort_PicaSetGpuEdges(atoi(line + 8));
        NitroPort_Log("[debug] outlines by the %s", atoi(line + 8) ? "GPU" : "CPU");
    } else if (strncmp(line, "slider ", 7) == 0) {
        Debug_SliderOverride(atoi(line + 7));
        NitroPort_Log("[debug] 3D slider override %d", atoi(line + 7));
    } else if (strncmp(line, "vswap ", 6) == 0) {
        int on = atoi(line + 6);

#ifdef SDK_PORT_3DS
        extern void NitroPort_Gx3dSetColorSwap(int on);

        NitroPort_Gx3dSetColorSwap(on);
#endif
        NitroPort_Log("[debug] vertex colour order %s", on != 0 ? "flipped" : "as the DS's");
    } else if (strncmp(line, "skiptex ", sizeof("skiptex ") - 1u) == 0){
#ifdef SDK_PORT_3DS
        extern void NitroPort_PicaSkipTex(unsigned tex);
#endif
        unsigned long tex = strtoul(line + sizeof("skiptex ") - 1u, NULL, 16);

#ifdef SDK_PORT_3DS
        NitroPort_PicaSkipTex((unsigned)tex);
#endif
        NitroPort_Log("[debug] skipping texture %08lx", tex);
    } else if (strncmp(line, "titlescale ", 11) == 0) {
        int body = 100, ice = 100;

        if (sscanf(line + 11, "%d %d", &body, &ice) >= 1) {
#ifdef SDK_PORT_3DS
            extern void Title_DebugSetScale(int body, int ice);
            Title_DebugSetScale(body, ice);
#endif
            NitroPort_Log("[debug] title scale body %d ice %d", body, ice);
        }
    } else if (strncmp(line, "titlecull ", 10) == 0) {
        int on = atoi(line + 10);

#ifdef SDK_PORT_3DS
        extern void Title_DebugSetMainCullFlip(int on);
        Title_DebugSetMainCullFlip(on != 0);
#endif
        NitroPort_Log("[debug] title main cull flip %s", on != 0 ? "on" : "off");
    } else if (strncmp(line, "titleposmain ", 13) == 0) {
        int on = atoi(line + 13);

#ifdef SDK_PORT_3DS
        extern void Title_DebugSetMainPosScale(int on);
        Title_DebugSetMainPosScale(on != 0);
#endif
        NitroPort_Log("[debug] title main posScale %s", on != 0 ? "forward" : "original");
    } else if (strncmp(line, "titleactor ", 11) == 0) {
        unsigned mask;

        if (sscanf(line + 11, "%u", &mask) == 1) {
#ifdef SDK_PORT_3DS
            extern void Title_DebugSetActorMask(unsigned mask);
            Title_DebugSetActorMask(mask);
#endif
            NitroPort_Log("[debug] title actors %u", mask);
        }
    } else if (strncmp(line, "batchlog ", 9) == 0) {
        unsigned long tex = strtoul(line + 9, NULL, 16);
        extern void NitroPort_PicaBatchLog(uint32_t tex);

        NitroPort_PicaBatchLog((uint32_t)(tex == 1u ? 0xFFFFFFFFu : tex));
        NitroPort_Log("[debug] batch log %08lx", tex);
    } else if (strncmp(line, "cexpand ", 8) == 0) {
        int mode = atoi(line + 8);
        extern void NitroPort_Gx3dSetColorExpand(int mode);

        NitroPort_Gx3dSetColorExpand(mode);
        NitroPort_Log("[debug] vertex colour expansion %d", mode);
    } else if (strncmp(line, "vertex6 ", 8) == 0) {
        int on = atoi(line + 8) != 0;
        extern void NitroPort_Gx3dSetVertex6(int on);

        NitroPort_Gx3dSetVertex6(on);
        NitroPort_Log("[debug] vertex6 %s", on ? "6-bit" : "8-bit");
    } else if (strncmp(line, "texexpand ", 10) == 0) {
        int mode = atoi(line + 10);
        extern void NitroPort_Gx3dSetTexExpand(int mode);

        extern void NitroPort_PicaFlushTextures(void);

        NitroPort_Gx3dSetTexExpand(mode);
        NitroPort_PicaFlushTextures();
        NitroPort_Log("[debug] tex expand %d", mode);
    } else if (strncmp(line, "scale5 ", 7) == 0) {
        int on = atoi(line + 7) != 0;
        extern void NitroPort_Gx3dSetScale5(int on);

        NitroPort_Gx3dSetScale5(on);
        NitroPort_Log("[debug] scale5 %s", on ? "round31" : "truncate");
    } else if (strncmp(line, "product6 ", 9) == 0) {
        int on = atoi(line + 9) != 0;
        extern void NitroPort_Gx3dSetProduct6(int on);

        NitroPort_Gx3dSetProduct6(on);
        NitroPort_Log("[debug] product6 %s", on ? "6-bit" : "8-bit");
    } else if (strncmp(line, "round5 ", 7) == 0) {
        int on = atoi(line + 7) != 0;

        NitroPort_Gx3dSetRound5(on);
        NitroPort_Log("[debug] round5 %s", on ? "round" : "truncate");
    } else if (strncmp(line, "titleframef ", 12) == 0) {
        const char *p = line + 12;
        int whole = 0, frac = 0, scale = 1, milli;

        while (*p >= '0' && *p <= '9') {
            whole = whole * 10 + (*p - '0');
            p++;
        }
        if (*p == '.') {
            p++;
            while (*p >= '0' && *p <= '9') {
                frac = frac * 10 + (*p - '0');
                scale *= 10;
                p++;
            }
        }
        milli = whole * 1000 + frac * 1000 / scale;
#ifdef SDK_PORT_3DS
        {
            extern void Title_DebugSetFrameMilli(int milli);

            Title_DebugSetFrameMilli(milli);
        }
#endif
        NitroPort_Log("[debug] title frame %d.%03d", milli / 1000, milli % 1000);
    } else if (strncmp(line, "titleanm ", 9) == 0) {
        int frames;

        if (sscanf(line + 9, "%d", &frames) == 1) {
#ifdef SDK_PORT_3DS
            extern void Title_DebugSetAnmOffset(int frames);
            Title_DebugSetAnmOffset(frames);
#endif
            NitroPort_Log("[debug] title anm offset %d", frames);
        }
    } else if (strncmp(line, "titlelayers ", 12) == 0) {
#ifdef SDK_PORT_3DS
        extern void Title_DebugSetLayersHidden(int hidden);

        Title_DebugSetLayersHidden(atoi(line + 12));
#endif
        NitroPort_Log("[debug] title layers %s", atoi(line + 12) ? "hidden" : "shown");
    } else if (strncmp(line, "titlerun", 8) == 0) {
#ifdef SDK_PORT_3DS
        extern void Title_DebugSetFrame(unsigned frame);
        Title_DebugSetFrame(0xFFFFFFFFu);
#endif
        NitroPort_Log("[debug] title running");
    } else if (strncmp(line, "titleframe ", 11) == 0) {
        unsigned frame;

        if (sscanf(line + 11, "%u", &frame) == 1) {
#ifdef SDK_PORT_3DS
            extern void Title_DebugSetFrame(unsigned frame);
            Title_DebugSetFrame(frame);
#endif
            NitroPort_Log("[debug] title frame %u", frame);
        }
    } else if (strncmp(line, "titlewhere", 10) == 0) {
#ifdef SDK_PORT_3DS
        extern void Title_DebugLogFrame(void);

        Title_DebugLogFrame();
#endif
        NitroPort_Log("[debug] title where");
    } else if (strncmp(line, "titlesnap ", 10) == 0) {
        int first, last, step = 1;

        if (sscanf(line + 10, "%d %d %d", &first, &last, &step) >= 2) {
#ifdef SDK_PORT_3DS
            extern void Title_DebugSnapRange(int first, int last, int step);

            Title_DebugSnapRange(first, last, step);
#endif
            NitroPort_Log("[debug] title snap %d..%d step %d", first, last, step);
        }
    } else if (strncmp(line, "clactinfo", 9) == 0) {
#ifdef SDK_PORT_3DS
        extern void ClActSys_DebugLog(void);

        ClActSys_DebugLog();
#endif
        NitroPort_Log("[debug] clact info");
    } else if (strncmp(line, "suboam", 6) == 0) {
#ifdef SDK_PORT_3DS
        extern void NitroPort_Render2dDebugObj(void);

        NitroPort_Log("[debug] sub oam enter");
        NitroPort_Render2dDebugObj();
        NitroPort_Log("[debug] sub oam done");
#endif
        NitroPort_Log("[debug] sub oam");
    } else if (strncmp(line, "dumpscene", 9) == 0) {
        dump_scene();
    } else if (strncmp(line, "snapshot", 8) == 0) {
        if (Snap_Write(SNAPSHOT_PATH)) {
            NitroPort_Log("[debug] snapshot written");
        }
    } else if (strncmp(line, "layers", 6) == 0) {
        /* The layers the picture was composed from, as BMPs: the 2D
         * drawer's, the layer in front of the 3D and that layer's alpha.
         * Which of the three a fault is in, when the composite has one. */
        static u16 grey[256 * 192];
        int e;

        for (e = 0; e < 2; e++) {
            char path[96];
            const u8 *a = Debug_OverAlpha(e);
            int i;

            snprintf(path, sizeof(path), DEBUG_DATA_DIR "/layer-%c-under.bmp", e ? 'b' : 'a');
            Snap_WriteBmp(path, Debug_Under(e));
            snprintf(path, sizeof(path), DEBUG_DATA_DIR "/layer-%c-over.bmp", e ? 'b' : 'a');
            Snap_WriteBmp(path, Debug_Over(e));
            for (i = 0; i < 256 * 192; i++) {
                unsigned v = a[i];

                grey[i] = (u16)((v << 3) | ((v << 3) << 5) | ((v << 3) << 10));
            }
            snprintf(path, sizeof(path), DEBUG_DATA_DIR "/layer-%c-alpha.bmp", e ? 'b' : 'a');
            Snap_WriteBmp(path, grey);
        }
        NitroPort_Log("[debug] layers written");
    } else if (strncmp(line, "bgonly ", 7) == 0) {
        extern void NitroPort_Render2DDebugBgOnly(int bg);
        int bg = atoi(line + 7);

        NitroPort_Render2DDebugBgOnly(bg);
        NitroPort_Log("[debug] bg only %d", bg);
    } else if (strncmp(line, "bgoff ", 6) == 0) {
        extern void NitroPort_Render2DDebugBgOff(int bg);
        int bg = atoi(line + 6);

        NitroPort_Render2DDebugBgOff(bg);
        NitroPort_Log("[debug] bg off %d", bg);
    } else if (strncmp(line, "pal", 3) == 0) {
        /* The BG palette's first entries: what a pixel's index resolves
         * to. */
        extern unsigned char NitroPort_Pltt[];
        int i;

        for (i = 0; i < 32; i++) {
            u16 c = *(const u16 *)(const void *)(NitroPort_Pltt + (u32)i * 2u) & 0x7FFFu;

            NitroPort_Log("[pal] %d %04x", i, c);
        }
    } else if (strncmp(line, "tile ", 5) == 0) {
        /* BG2's tile and palette at screen (x, y): the map entry, the tile
         * row's 8 palette indices, and the palette entries they use. */
        extern unsigned char NitroPort_BgVram[];
        extern unsigned char NitroPort_Pltt[];
        extern unsigned char NitroPort_IoReg[];
        int bg = 0, x = 0, y = 0, i;
        char rowbuf[96];

        if (sscanf(line + 5, "%d %d %d", &bg, &x, &y) == 3 && bg >= 0 && bg < 4) {
            u16 bgcnt = *(const u16 *)(const void *)(NitroPort_IoReg + 8 + 2 * bg);
            u32 dispcnt = *(const u32 *)(const void *)(NitroPort_IoReg);
            u32 mapBase = (u32)((bgcnt >> 8) & 0x1F) * 0x800u + (u32)((dispcnt >> 27) & 7u) * 0x10000u;
            u32 chrBase = (u32)((bgcnt >> 2) & 0xF) * 0x4000u + (u32)((dispcnt >> 24) & 7u) * 0x10000u;
            u32 mapW = (bgcnt >> 14) == 1 || (bgcnt >> 14) == 3 ? 512u : 256u;
            /* (the map's layout as DrawTextBg reads it: blocks of 256 pixels,
             * 32 tiles a row) */
            u32 entryOff = (u32)((y >> 8) * (int)(mapW >> 8)) * 0x800u + (u32)((y & 255) >> 3) * 64u +
                           (u32)(x >> 8) * 0x800u + (u32)((x & 255) >> 3) * 2u;
            u32 entry = *(const u16 *)(const void *)(NitroPort_BgVram + mapBase + entryOff);
            u32 tile = entry & 0x3FFu;
            int py = (entry & 0x800) ? 7 - (y & 7) : (y & 7);
            int bpp8 = (bgcnt & 0x80) != 0;
            const u8 *t = NitroPort_BgVram + chrBase + tile * (bpp8 ? 64u : 32u) + (u32)py * (bpp8 ? 8u : 4u);

            NitroPort_Log("[tile] bg%d %d,%d bgcnt %04x map %08lx entry %04x tile %lu bpp8 %d", bg, x, y, bgcnt,
                          (unsigned long)mapBase, entry, (unsigned long)tile, bpp8);
            for (i = 0; i < 8; i++) {
                u32 v = bpp8 ? t[i] : (u32)((i & 1) ? (t[i / 2] >> 4) : (t[i / 2] & 15));

                rowbuf[i * 3] = "0123456789abcdef"[v >> 4];
                rowbuf[i * 3 + 1] = "0123456789abcdef"[v & 15];
                rowbuf[i * 3 + 2] = ' ';
            }
            rowbuf[24] = '\0';
            NitroPort_Log("[tile] indices %s", rowbuf);
        }
    } else if (strncmp(line, "vram ", 5) == 0) {
        /* One of the LCDC VRAM banks as a picture (256x192), to see what a
         * screen showing a bank (display mode 2) is showing. */
        extern unsigned char NitroPort_LcdcVram[];
        static u16 pic[256 * 192];
        int bank = atoi(line + 5), i;
        const u16 *src = (const u16 *)(const void *)(NitroPort_LcdcVram + (bank & 3) * 0x20000);

        for (i = 0; i < 256 * 192; i++) {
            pic[i] = (u16)(src[i] & 0x7FFF);
        }
        Snap_WriteBmp(DEBUG_DATA_DIR "/vram.bmp", pic);
        NitroPort_Log("[debug] vram bank %d", bank & 3);
    } else if (strncmp(line, "line ", 5) == 0) {
        extern void NitroPort_Render2DDebugLine(int y, int x0);
        int y = 0, x0 = 32;

        if (sscanf(line + 5, "%d %d", &y, &x0) >= 1) {
            NitroPort_Render2DDebugLine(y, x0);
            NitroPort_Log("[debug] line %d from x %d", y, x0);
        }
    } else if (strncmp(line, "regs", 4) == 0) {
        extern unsigned char NitroPort_IoReg[];
        u32 d = *(const u32 *)(const void *)(NitroPort_IoReg + 0);
        int i;

        NitroPort_Log("[regs] dispcnt %08lx powcnt %04x bldcnt %04x alpha %04x y %04x mosaic %04x",
                      (unsigned long)d, (unsigned)(*(const u16 *)(const void *)(NitroPort_IoReg + 0x304)),
                      (unsigned)(*(const u16 *)(const void *)(NitroPort_IoReg + 0x50)),
                      (unsigned)(*(const u16 *)(const void *)(NitroPort_IoReg + 0x52)),
                      (unsigned)(*(const u16 *)(const void *)(NitroPort_IoReg + 0x54)),
                      (unsigned)(*(const u16 *)(const void *)(NitroPort_IoReg + 0x4C)));
        NitroPort_Log("[regs] winin %04x winout %04x w0h %04x w0v %04x w1h %04x w1v %04x",
                      (unsigned)(*(const u16 *)(const void *)(NitroPort_IoReg + 0x48)),
                      (unsigned)(*(const u16 *)(const void *)(NitroPort_IoReg + 0x4A)),
                      (unsigned)(*(const u16 *)(const void *)(NitroPort_IoReg + 0x40)),
                      (unsigned)(*(const u16 *)(const void *)(NitroPort_IoReg + 0x44)),
                      (unsigned)(*(const u16 *)(const void *)(NitroPort_IoReg + 0x42)),
                      (unsigned)(*(const u16 *)(const void *)(NitroPort_IoReg + 0x46)));
        for (i = 0; i < 4; i++) {
            NitroPort_Log("[regs] bg%dcnt %04x ofs %04x,%04x", i,
                          (unsigned)(*(const u16 *)(const void *)(NitroPort_IoReg + 8 + i * 2)),
                          (unsigned)(*(const u16 *)(const void *)(NitroPort_IoReg + 0x10 + i * 4)),
                          (unsigned)(*(const u16 *)(const void *)(NitroPort_IoReg + 0x12 + i * 4)));
        }
    } else if (strncmp(line, "record", 6) == 0) {
        Pad_Record();
    } else if (strncmp(line, "stoprec", 7) == 0) {
        Pad_StopRecord();
    } else if (strncmp(line, "play", 4) == 0) {
        Pad_Play(INPUT_PLAY_PATH);
    } else if (strncmp(line, "stopplay", 8) == 0) {
        Pad_StopPlay();
    } else if (strncmp(line, "mark ", 5) == 0) {
        NitroPort_Log("[mark] %s", line + 5);
    } else if (strncmp(line, "frames", 6) == 0) {
        NitroPort_Log("[debug] frame %lu", Debug_Frame());
    } else if (strncmp(line, "gxtrace", 7) == 0) {
        unsigned n = 200;

        if (sscanf(line + 7, "%u", &n) < 1) {
            n = 200;
        }
        NitroPort_Gx3dTrace(n);
        NitroPort_Log("[debug] gx trace: %u commands", n);
    } else if (strncmp(line, "restart", 7) == 0) {
        Net_RequestRestart();
    } else if (strncmp(line, "exit", 4) == 0) {
        NitroPort_Log("[debug] exit requested by script");
        Debug_Shutdown();
        exit(0);
    } else if (strncmp(line, "env ", 4) == 0) {
        end = strchr(line + 4, ' ');
        if (end != NULL) {
            *end = '\0';
            setenv(line + 4, end + 1, 1);
            NitroPort_Log("[debug] env %s=%s", line + 4, end + 1);
        }
    } else {
        NitroPort_Log("[debug] unknown command: %s", line);
    }
}

static void read_file(void)
{
    FILE *file = fopen(DEBUG_CMD_PATH, "r");
    char line[64];

    s_count = 0;
    s_next = 0;
    if (file == NULL) {
        return;
    }
    while (s_count < MAX_CMDS && fgets(line, sizeof(line), file) != NULL) {
        char *nl = strchr(line, '\n');

        if (nl != NULL) {
            *nl = '\0';
        }
        if (line[0] == '#' || line[0] == '\0') {
            continue;
        }
        if (strncmp(line, "wait ", 5) == 0) {
            s_cmds[s_count].kind = CMD_WAIT;
            s_cmds[s_count].frames = atoi(line + 5);
        } else if (strncmp(line, "press ", 6) == 0) {
            char *keys = line + 6;
            char *end = strchr(keys, ' ');

            s_cmds[s_count].kind = CMD_PRESS;
            s_cmds[s_count].frames = 6;
            if (end != NULL) {
                *end = '\0';
                s_cmds[s_count].frames = atoi(end + 1);
            }
            s_cmds[s_count].keys = parse_keys(keys);
            if (s_cmds[s_count].keys == 0) {
                NitroPort_Log("[debug] press with no keys: %s", line);
                continue;
            }
        } else if (strncmp(line, "tap ", 4) == 0) {
            int x, y, n = 6;

            if (sscanf(line + 4, "%d %d %d", &x, &y, &n) < 2) {
                NitroPort_Log("[debug] bad tap: %s", line);
                continue;
            }
            s_cmds[s_count].kind = CMD_TAP;
            s_cmds[s_count].x = (u16)x;
            s_cmds[s_count].y = (u16)y;
            s_cmds[s_count].frames = n;
        } else if (strncmp(line, "titleframe ", 11) == 0) {
            /* Queued, unlike run_now's titleframe: a script can hold each
             * animation frame in turn, let the screen catch up and take a
             * picture of that frame (the sweep the title comparison needs). */
            s_cmds[s_count].kind = CMD_TITLE;
            s_cmds[s_count].frames = 1;
            s_cmds[s_count].value = (u32)strtoul(line + 11, NULL, 0);
        } else if (strncmp(line, "snapshot ", 9) == 0) {
            /* A snapshot under a name, so a script's pictures don't
             * overwrite each other (snapshot's pair is the one fixed name). */
            s_cmds[s_count].kind = CMD_SNAP;
            s_cmds[s_count].frames = 1;
            snprintf(s_cmds[s_count].tag, sizeof(s_cmds[s_count].tag), "%s", line + 9);
        } else {
            run_now(line);
            continue;
        }
        NitroPort_Log("[debug] cmd %s", line);
        s_count++;
    }
    fclose(file);
    remove(DEBUG_CMD_PATH);
}

void Remote_Poll(void)
{
    static int configured;

    if (!configured) {
        const char *every = getenv("PORT_POLL_EVERY");

        configured = 1;
        if (every != NULL && atoi(every) > 0) {
            sPollEvery = atoi(every);
        } else if (Net_On()) {
            /* (the network console: a new cmd.txt comes through it, so the
             * SD card is read only for the first poll and then when the
             * console says; reading it on the game's thread every 240
             * frames froze a frame for 20 to 75 ms every 4 seconds) */
            sPollEvery = 0;
        }
    }
    if (s_count != 0) {
        return;
    }
    s_poll--;
    if (sPollEvery == 0 && s_poll <= 0) {
        /* (after the first poll, only when the network console says) */
        if (s_poll < 0 && !Net_TakeCmdPending()) {
            s_poll = 0;
            return;
        }
    } else if (s_poll > 0 && !Net_TakeCmdPending()) {
        return;
    }
    s_poll = sPollEvery;
    read_file();
}

void Remote_Input(u16 *held, int *touchDown, u16 *tx, u16 *ty)
{
    if (s_count == 0) {
        return;
    }
    if (s_cmds[s_next].kind == CMD_PRESS) {
        *held |= s_cmds[s_next].keys;
    } else if (s_cmds[s_next].kind == CMD_TAP) {
        *touchDown = 1;
        *tx = s_cmds[s_next].x;
        *ty = s_cmds[s_next].y;
    } else if (s_cmds[s_next].kind == CMD_TITLE) {
#ifdef SDK_PORT_3DS
        extern void Title_DebugSetFrame(unsigned frame);

        Title_DebugSetFrame(s_cmds[s_next].value);
#endif
        NitroPort_Log("[debug] title frame %lu", (unsigned long)s_cmds[s_next].value);
    } else if (s_cmds[s_next].kind == CMD_SNAP) {
        char path[96];

        snprintf(path, sizeof(path), DEBUG_DATA_DIR "/snap-%s-top.bmp", s_cmds[s_next].tag);
        Snap_WriteBmp(path, Debug_Pixels(0));
        snprintf(path, sizeof(path), DEBUG_DATA_DIR "/snap-%s-bottom.bmp", s_cmds[s_next].tag);
        Snap_WriteBmp(path, Debug_Pixels(1));
        NitroPort_Log("[debug] snapshot %s", s_cmds[s_next].tag);
    }
    /* One command's frames count down; the next one runs next frame. */
    s_cmds[s_next].frames--;
    if (s_cmds[s_next].frames <= 0) {
        s_cmds[s_next].kind = CMD_NONE;
        s_next++;
        if (s_next >= s_count) {
            s_count = 0;
            s_next = 0;
        }
    }
}
