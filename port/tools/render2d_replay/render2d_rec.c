/*
 * render2d_rec: a console recording of engine A's 2D (PORT_2D_RECORD=LR,
 * 2drec-<frame>.bin: NitroPort_Render2DRecStart) played back through the 2D
 * renderer, each take and draw as the console had them. Each picture's
 * hash is checked against the console's, and the renderer's time on the PC
 * and the console's (from the recording) printed, frame by frame and in all.
 * The renderer is compiled in here (port_render2d.c included), for its own
 * state: the windows' circles, the wider screen's lists the take reads.
 *
 *   render2d_rec 2drec.bin [loops] [-q]     (build: build_rec.sh)
 *
 * loops > 1: the whole recording played that many times (the renderer's
 * caches start over each time), for a steadier time.
 * With RENDER2D_REPLAY_BARE (build_rec_arm.sh): rec_entry(data, size)
 * for arm_profile.py, no output but the count of pictures that differed.
 */
#include "port_render2d.c"
#include "rec_split32.h"
#include <math.h>
#ifndef RENDER2D_REPLAY_BARE
#include <stdio.h>
#include <stdlib.h>
#endif   /* (gen_split32.py: the split as the console lays it out) */

/* The console's split (32-bit pointers) into this program's: the parts
 * between the pointers copied as they are. */
static void SplitFrom32(NitroRender2DSplit *to, const uint8_t *from)
{
#define SEG(a, b) memcpy((char *)to + offsetof(NitroRender2DSplit, a), from + offsetof(RecSplit32, a), \
                         offsetof(NitroRender2DSplit, b) - offsetof(NitroRender2DSplit, a))
    const RecSplit32 *f = (const RecSplit32 *)from;

    memset(to, 0, sizeof(*to));
    memcpy(to, from, offsetof(NitroRender2DSplit, over));
    SEG(width, gpuObj);
    memcpy(&to->gpuCircle, from + offsetof(RecSplit32, gpuCircle), sizeof(RecSplit32) - offsetof(RecSplit32, gpuCircle));
    to->over = f->over ? (uint16_t *)1 : NULL;
    to->overAlpha = f->overAlpha ? (uint8_t *)1 : NULL;
    to->gpuObj = f->gpuObj ? (NitroGpuObj *)1 : NULL;
    to->gpuObjAtlas = f->gpuObjAtlas ? (uint16_t *)1 : NULL;
#undef SEG
}

/* ---- the wider screen's lists, as the take had them */
static const State2D *sRecSt;
static int sObjSignRec;   /* (REC_OBJSIGN=1, 2) */
static uint16_t sDsOver[W * H], sChkOver[WMAX * H];
static uint8_t sDsAlpha[W * H], sChkAlpha[WMAX * H];
static int sDsValid;
static int sGpuObjsRec;   /* (REC_GPUOBJS=1) */
static uint16_t sGpuPic[256 * 256];
static uint32_t sGpuKey;
static int sGpuN;
static short sGpuQ[128][8];
/* (REC_OBJSIGN=3) The GPU's sign quads drawn on the check's canvas, as it samples them */
static void SignQuadsDraw(int cw, int origin)
{
    int k2, x, y;

    for (k2 = 0; k2 < sGpuN; k2++) {
        const short *g = sGpuQ[k2];

        for (y = g[1]; y < g[3]; y++) {
            int tv = (int)floor(g[5] + (y - g[1] + 0.5) * (double)(g[7] - g[5]) / (g[3] - g[1]));

            for (x = g[0]; x < g[2]; x++) {
                int tu = (int)floor(g[4] + (x - g[0] + 0.5) * (double)(g[6] - g[4]) / (g[2] - g[0]));
                uint16_t c = sGpuPic[tv * 256 + tu];

                if (c & 0x8000) {
                    sChkOver[y * cw + origin + x] = c;
                    sChkAlpha[y * cw + origin + x] = 16;
                }
            }
        }
    }
}
static int sRecWidePictures;

int NitroPort_WidePictures(void) { return sRecWidePictures; }
/* (the console's built-in pictures: none found here, as most lookups go;
 * older recordings didn't note their count, taken as some) */
static int sRecArtCount = 1;
int NitroPort_WideArtCount(void) { return sRecArtCount; }

int NitroPort_WideWindows(int engine, int bg, NitroWideWindow *out, int max)
{
    int n;

    if (sRecSt == NULL || engine != 0) {
        return 0;
    }
    n = sRecSt->nwins[bg] < max ? sRecSt->nwins[bg] : max;
    memcpy(out, sRecSt->wins[bg], (size_t)n * sizeof(*out));
    return n;
}
uint32_t NitroPort_WideWindowsSerial(void) { return sRecSt != NULL ? sRecSt->winSerial : 0; }
int NitroPort_WideSplits(int engine, NitroWideSplit *out)
{
    if (sRecSt == NULL || engine != 0) {
        return 0;
    }
    memcpy(out, sRecSt->splits, (size_t)sRecSt->nsplits * sizeof(*out));
    return sRecSt->nsplits;
}
int NitroPort_WideParts(int engine, NitroWidePart *out)
{
    if (sRecSt == NULL || engine != 0) {
        return 0;
    }
    memcpy(out, sRecSt->parts, (size_t)sRecSt->nparts * sizeof(*out));
    return sRecSt->nparts;
}

static uint16_t sUnderD[NITRO_RENDER2D_MAX_H * 512], sOverD[NITRO_RENDER2D_MAX_H * 512];
static uint8_t sAlphaD[NITRO_RENDER2D_MAX_H * 512];
static uint16_t sUnderW[NITRO_RENDER2D_MAX_H * 512], sOverW[NITRO_RENDER2D_MAX_H * 512];
static uint8_t sAlphaW[NITRO_RENDER2D_MAX_H * 512];
static NitroGpuObj sGpuObjs[NITRO_GPU_OBJ_MAX];
static uint16_t sGpuAtlas[NITRO_GPU_OBJ_ATLAS_W * NITRO_GPU_OBJ_ATLAS_H];
static State2D sTake;
static NitroRender2DSplit sRecSplit;
static int sSynced;
/* (--ab: each frame's picture with the 2D's shortcuts off, then on) */
static int sAbPass;   /* 0 none, 1 recording the reference, 2 comparing */
static uint32_t sAbHash[4096][3];
static unsigned sAbBad, sAbFirst = 0xFFFFFFFFu;
static unsigned sFramesPerPlay = 0xFFFFFFFFu;   /* (set after the first play) */

typedef struct RecStats {
    unsigned frames, drawn, bad, unsynced, loose, alphaOld, myPartial, myLines, paths[6], signed_, ownDraws, gpuSigned, gpuFallback, objFrames, objMissing;
    double takeUs, checkUs, drawUs, consoleTakeUs, consoleCheckUs, consoleDrawUs, consoleWallUs;
} RecStats;

#ifndef RENDER2D_REPLAY_BARE
#include <stdio.h>
#include <time.h>
static uint64_t HostClock(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;   /* (ns) */
}
#define CONSOLE_TICKS_US 268.111856   /* (svcGetSystemTick: 268 MHz) */
static int sQuiet;

#endif

/* The recording played once; 0 or the pictures that differed. */
static unsigned Play(const uint8_t *data, size_t size, RecStats *st)
{
    size_t at = 8;
    unsigned char *const vram[3] = { NitroPort_BgVram, NitroPort_ObjVram, NitroPort_LcdcVram };
    uint64_t takeT = 0;
    int drawnNow = 0;
    uint64_t t0 = 0;

    while (at + 8 <= size) {
        uint32_t type, n;
        const uint8_t *p;

        memcpy(&type, data + at, 4);
        memcpy(&n, data + at + 4, 4);
        p = data + at + 8;
        at += 8 + ((n + 3u) & ~3u);
        if (at > size) {
            break;
        }
        switch (type) {
        case REC_VRAM: {
            uint32_t k, off;

            memcpy(&k, p, 4);
            memcpy(&off, p + 4, 4);
            memcpy(vram[k] + off, p + 8, 256);
            break;
        }
        case REC_TAKE:
            memcpy(&sTake, p, sizeof(sTake));
            memcpy(NitroPort_IoReg, sTake.io, sizeof(sTake.io));
            memcpy(NitroPort_Pltt, sTake.pltt, sizeof(sTake.pltt));
            memcpy(NitroPort_Oam, sTake.oam, sizeof(sTake.oam));
            NitroPort_LineRegs.active = sTake.lines;
            memcpy(NitroPort_LineRegs.regs[0], sTake.lineRegs, sizeof(sTake.lineRegs));
            memcpy(sCircles[0], sTake.circles, sizeof(sTake.circles));
            sRecSt = &sTake;
            t0 = ClockNow();
            NitroPort_Render2DTakeState(0);
            takeT += ClockNow() - t0;
            break;
        case REC_SPLIT: {
            int wide;

            if (sizeof(void *) == 4) {
                memcpy(&sRecSplit, p, sizeof(sRecSplit));
            } else {
#ifndef RENDER2D_REPLAY_BARE
                if (n != sizeof(RecSplit32)) {
                    fprintf(stderr, "the split's %u bytes, not %u: built from another header\n", n,
                            (unsigned)sizeof(RecSplit32));
                    exit(1);
                }
#endif
                SplitFrom32(&sRecSplit, p);
            }
            wide = sRecSplit.width > W;
            sRecSplit.over = wide ? sOverW : sOverD;
            sRecSplit.overAlpha = wide ? sAlphaW : sAlphaD;
            if (sRecSplit.gpuObj != NULL) {
                sRecSplit.gpuObj = sGpuObjs;
            }
            if (sRecSplit.gpuObjAtlas != NULL) {
                sRecSplit.gpuObjAtlas = sGpuAtlas;
            }
            if (sGpuObjsRec) {
                sRecSplit.gpuObjs = 2;
                sRecSplit.gpuObj = sGpuObjs;
                sRecSplit.gpuObjAtlas = sGpuAtlas;
            }
            break;
        }
        case REC_SPLIT + 16: {
            RecSplitExtra xx, *x = &xx;

            memset(&xx, 0, sizeof(xx));
            xx.wideArtCount = 1;
            memcpy(&xx, p, n < sizeof(xx) ? n : sizeof(xx));
            sRecArtCount = xx.wideArtCount;

            sSmoothObjs[0] = x->smoothObjs;
            sRecWidePictures = x->widePictures;
            memcpy(sOamMoveTold, x->oamMoveTold, sizeof(sOamMoveTold));
            memcpy(sOamMoveX, x->oamMoveX, sizeof(sOamMoveX));
            memcpy(sOamMoveY, x->oamMoveY, sizeof(sOamMoveY));
            memcpy(sBgFine, x->bgFine, sizeof(sBgFine));
            break;
        }
        case REC_RESULT: {
            RecResult r, mine;
            uint64_t c0 = sCheckTicks[0], d0 = sDrawTicks[0];
            uint16_t *under = sRecSplit.width > W ? sUnderW : sUnderD;
            int w, h, bad;
            const uint16_t *chkOver;
            const uint8_t *chkAlpha;

            memset(&r, 0, sizeof(r));
            memcpy(&r, p, n < sizeof(r) ? n : sizeof(r));
            {
                unsigned part0 = NitroPort_Render2DPartial[0], lines0 = sObjLinesA;

                int wideKept = (sObjSignRec == 2 || sObjSignRec == 3) && sRecSplit.width > W;

                if (sObjSignRec && !wideKept) {
                    NitroPort_Render2DObjSignRestore();
                }
                drawnNow = NitroPort_Render2DSplitIfChanged(0, under, &sRecSplit);
                st->ownDraws += (unsigned)drawnNow;
                if (sGpuObjsRec) {
                    /* (the last picture's: the console's split keeps them
                     * between draws, this one's taken from the recording) */
                    static int keptOut, keptCount, keptUnder;

                    if (drawnNow) {
                        keptOut = sRecSplit.gpuObjsLeftOut;
                        keptCount = sRecSplit.gpuObjCount;
                        keptUnder = sRecSplit.gpuObjsUnder;
                    } else {
                        sRecSplit.gpuObjsLeftOut = keptOut;
                        sRecSplit.gpuObjCount = keptCount;
                        sRecSplit.gpuObjsUnder = keptUnder;
                    }
                }
                if (wideKept) {
                    /* (REC_OBJSIGN=2: as the console's wider canvas: the lines
                     * drawn copied into the DS's own picture, the sign pasted
                     * there, not taken off before the draw; the canvas checked
                     * with that picture in its DS's columns) */
                    int lo = 0, hi = -1, y;
                    const uint8_t *mask = NULL;
                    int origin = sRecSplit.origin, cw = sRecSplit.width;

                    if (drawnNow || !sDsValid) {
                        if (sDsValid) {
                            NitroPort_Render2DLastLines(0, &lo, &hi, &mask);
                        }
                        if (hi < 0 || hi > H) {
                            lo = 0;
                            hi = H;
                            mask = NULL;
                        }
                        NitroPort_Render2DObjSignLinesDrawn(mask, lo, hi);
                        for (y = lo; y < hi; y++) {
                            if (mask != NULL && !mask[y]) {
                                continue;
                            }
                            memcpy(sDsOver + y * W, sRecSplit.over + y * cw + origin, W * 2);
                            memcpy(sDsAlpha + y * W, sRecSplit.overAlpha + y * cw + origin, W);
                        }
                        sDsValid = 1;
                    }
                    if (sObjSignRec == 3) {
                        /* (REC_OBJSIGN=3: the GPU's quads, drawn here as it
                         * samples them, on the check's copy below) */
                        static short q[128][8];

                        sGpuN = NitroPort_Render2DObjSignGpu(sGpuPic, &sGpuKey, q, 128);
                        if (sGpuN < 0) {
                            st->gpuFallback++;
                            if (NitroPort_Render2DObjSignPaste(sDsOver, sDsAlpha, NULL, W, 0, 1)) {
                                st->signed_++;
                                drawnNow = r.drawn & 1;
                            }
                        } else {
                            NitroPort_Render2DObjSignRestore();
                            memcpy(sGpuQ, q, sizeof(q));
                            if (sGpuN > 0) {
                                st->gpuSigned++;
                                drawnNow = r.drawn & 1;
                            }
                        }
                    } else if (NitroPort_Render2DObjSignPaste(sDsOver, sDsAlpha, NULL, W, 0, 1)) {
                        st->signed_++;
                        drawnNow = r.drawn & 1;
                    }
                    /* (the check's canvas: a copy with the DS's picture in it) */
                    memcpy(sChkOver, sRecSplit.over, (size_t)cw * H * 2);
                    memcpy(sChkAlpha, sRecSplit.overAlpha, (size_t)cw * H);
                    for (y = 0; y < H; y++) {
                        memcpy(sChkOver + y * cw + origin, sDsOver + y * W, W * 2);
                        memcpy(sChkAlpha + y * cw + origin, sDsAlpha + y * W, W);
                    }
                    if (sObjSignRec == 3 && sGpuN > 0) {
                        SignQuadsDraw(cw, origin);
                    }
                } else if (sObjSignRec) {
                    /* (REC_OBJSIGN=1: the place name sign left out of the
                     * picture, pasted over it, the console's picture its
                     * check) */
                    int pw = sRecSplit.width > W ? sRecSplit.width : W;

                    if (NitroPort_Render2DObjSignPaste(sRecSplit.over, sRecSplit.overAlpha, NULL, pw,
                                                       sRecSplit.width > W ? sRecSplit.origin : 0, 0)) {
                        st->signed_++;
                        drawnNow = r.drawn & 1;   /* (whether it drew isn't the check) */
                    }
                }
                if (sObjSignRec) {
                    drawnNow = r.drawn & 1;   /* (the sign's ways: the pixels are the check, not whether it drew) */
                }
                chkOver = wideKept ? sChkOver : sRecSplit.over;
                chkAlpha = wideKept ? sChkAlpha : sRecSplit.overAlpha;
                if (sGpuObjsRec && sRecSplit.gpuObjsLeftOut) {
                    /* (REC_GPUOBJS=1: a weather's sprites left out, drawn
                     * here from their atlas at their places, back to front,
                     * as the GPU's quads; the check's copy) */
                    static NitroGpuObj places[NITRO_GPU_OBJ_MAX];
                    int cw = sRecSplit.width > W ? sRecSplit.width : W, np, pr, i, k, x, y;

                    if (!wideKept) {
                        memcpy(sChkOver, sRecSplit.over, (size_t)cw * H * 2);
                        memcpy(sChkAlpha, sRecSplit.overAlpha, (size_t)cw * H);
                    }
                    np = NitroPort_Render2DObjPlaces(0, places, NITRO_GPU_OBJ_MAX);
                    st->objFrames++;
                    for (pr = 3; pr >= 0 && np > 0; pr--) {
                        for (i = np - 1; i >= 0; i--) {
                            const NitroGpuObj *o = &places[i];

                            if ((int)((o->key >> 10) & 3) != pr) {
                                continue;
                            }
                            for (k = 0; k < sRecSplit.gpuObjCount && sGpuObjs[k].key != o->key; k++) {
                            }
                            if (k >= sRecSplit.gpuObjCount) {
                                st->objMissing++;
                                continue;
                            }
                            for (y = 0; y < o->h; y++) {
                                int sy = o->y + y, ty = o->vflip ? o->h - 1 - y : y;

                                if (sy < 0 || sy >= H) {
                                    continue;
                                }
                                for (x = 0; x < o->w; x++) {
                                    int sx = o->x + x, tx = o->hflip ? o->w - 1 - x : x;
                                    uint16_t c;

                                    if (sx < 0 || sx >= cw) {
                                        continue;
                                    }
                                    c = sGpuAtlas[(sGpuObjs[k].ay + ty) * NITRO_GPU_OBJ_ATLAS_W + sGpuObjs[k].ax + tx];
                                    if (c & 1) {
                                        sChkOver[sy * cw + sx] =
                                            (uint16_t)(0x8000 | ((c >> 11) & 31) | (((c >> 6) & 31) << 5) | (((c >> 1) & 31) << 10));
                                        sChkAlpha[sy * cw + sx] = 16;
                                    }
                                }
                            }
                        }
                    }
                    if (sObjSignRec == 3 && sGpuN > 0 && wideKept) {
                        SignQuadsDraw(cw, sRecSplit.origin);   /* (the sign over them, as the GPU draws it after) */
                    }
                    chkOver = sChkOver;
                    chkAlpha = sChkAlpha;
                    drawnNow = r.drawn & 1;
                }
                st->myPartial += NitroPort_Render2DPartial[0] != part0;
                st->myLines += sObjLinesA != lines0;
            }
            w = sRecSplit.width > W ? sRecSplit.width : W;
            h = sRecSplit.height > H ? sRecSplit.height : H;
            mine.underHash = RecHash(under, (size_t)w * h * 2u);
            mine.overHash = RecHash(chkOver, (size_t)w * h * 2u);
            mine.alphaHash = r.alphaShown ? RecAlphaHash(chkOver, chkAlpha, (size_t)w * h)
                                          : RecHash(chkAlpha, (size_t)w * h);
            if (sAbPass && st->frames < 4096) {
                uint32_t hu = RecHash(under, (size_t)w * h * 2u), ho = RecHash(sRecSplit.over, (size_t)w * h * 2u),
                         ha = RecAlphaHash(sRecSplit.over, sRecSplit.overAlpha, (size_t)w * h);

                if (getenv("AB_FRAME") != NULL && (unsigned)atoi(getenv("AB_FRAME")) == st->frames + 1) {
                    static uint16_t refU[NITRO_RENDER2D_MAX_H * 512], refO[NITRO_RENDER2D_MAX_H * 512];
                    static uint8_t refA[NITRO_RENDER2D_MAX_H * 512];
                    size_t q, nq = (size_t)w * h;

                    if (sAbPass == 1) {
                        memcpy(refU, under, nq * 2);
                        memcpy(refO, sRecSplit.over, nq * 2);
                        memcpy(refA, sRecSplit.overAlpha, nq);
                    } else {
                        int shown = 0;

                        for (q = 0; q < nq; q++) {
                            if (refU[q] != under[q] || refO[q] != sRecSplit.over[q] ||
                                ((refO[q] & 0x8000) && refA[q] != sRecSplit.overAlpha[q])) {
                                if (shown++ < 12) {
                                    printf("  x %d y %d: under %04x/%04x over %04x/%04x alpha %u/%u (old/new)\n",
                                           (int)(q % w), (int)(q / w), refU[q], under[q], refO[q], sRecSplit.over[q],
                                           refA[q], sRecSplit.overAlpha[q]);
                                }
                            }
                        }
                        printf("  %d pixels differ\n", shown);
                    }
                }
                if (sAbPass == 1) {
                    sAbHash[st->frames][0] = hu;
                    sAbHash[st->frames][1] = ho;
                    sAbHash[st->frames][2] = ha;
                } else if (sAbHash[st->frames][0] != hu || sAbHash[st->frames][1] != ho || sAbHash[st->frames][2] != ha) {
                    sAbBad++;
                    if (sAbFirst == 0xFFFFFFFFu) {
                        sAbFirst = st->frames + 1;
                    }
                }
            }
            /* (the first: the console's picture from before the recording,
             * drawn here whole) */
            if (st->frames % sFramesPerPlay == 0) {
                sSynced = 0;
            }
            bad = sSynced &&
                  ((drawnNow != (r.drawn & 1)) || mine.underHash != r.underHash || mine.overHash != r.overHash ||
                   (r.alphaShown && mine.alphaHash != r.alphaHash));
            st->alphaOld += sSynced && !r.alphaShown && mine.alphaHash != r.alphaHash;
            /* (compared from the console's first picture drawn whole on:
             * before it, its picture had parts from before the recording) */
            if ((r.drawn & 1) && !(r.drawn & 0x3E)) {
                sSynced = 1;
            }
            st->unsynced += !sSynced;
            st->loose += st->frames % sFramesPerPlay != 0 && !sSynced &&
                         ((drawnNow != (r.drawn & 1)) || mine.underHash != r.underHash || mine.overHash != r.overHash);
            st->frames++;
            st->drawn += (unsigned)drawnNow;
            st->bad += (unsigned)bad;
            {
                int k;

                for (k = 1; k < 6; k++) {
                    st->paths[k] += (r.drawn >> k) & 1;
                }
            }
#ifndef RENDER2D_REPLAY_BARE
            {
                double take = takeT / 1000.0, check = (sCheckTicks[0] - c0) / 1000.0,
                       draw = (sDrawTicks[0] - d0) / 1000.0;

                st->takeUs += take;
                st->checkUs += check;
                st->drawUs += draw;
                st->consoleTakeUs += r.takeTicks / CONSOLE_TICKS_US;
                st->consoleCheckUs += r.checkTicks / CONSOLE_TICKS_US;
                st->consoleDrawUs += r.drawTicks / CONSOLE_TICKS_US;
                st->consoleWallUs += r.wallTicks / CONSOLE_TICKS_US;
                if (!sQuiet) {
                    printf("%4u %s%s%s%s%s%s %s  console take %6.0f check %6.0f draw %6.0f us | pc take %5.0f check %5.0f "
                           "draw %5.0f us  %dx%d\n",
                           st->frames, drawnNow ? "D" : ".", (r.drawn & 2) ? "p" : "-", (r.drawn & 4) ? "o" : "-",
                           (r.drawn & 8) ? "s" : "-", (r.drawn & 16) ? "a" : "-", (r.drawn & 32) ? "y" : "-",
                           bad ? (mine.underHash != r.underHash ? (mine.overHash != r.overHash ? "DuO " : "Du  ")
                                                         : mine.overHash != r.overHash ? "DO  " : drawnNow != (r.drawn & 1) ? "Dd  " : "Da  ")
                               : "ok  ", r.takeTicks / CONSOLE_TICKS_US, r.checkTicks / CONSOLE_TICKS_US,
                           r.drawTicks / CONSOLE_TICKS_US, take, check, draw, w, h);
                }
            }
#endif
            takeT = 0;
            break;
        }
        default:
            break;
        }
    }
    return st->bad;
}

#ifdef RENDER2D_REPLAY_BARE
unsigned long rec_entry(const uint8_t *data, unsigned long size)
{
    RecStats st;
#ifdef OBJSIGN_ON
    sObjSignRec = 3;
    NitroPort_Render2DObjSigns(1);
#endif

    memset(&st, 0, sizeof(st));
    return Play(data, size, &st);
}
#else
#include <stdlib.h>
int main(int argc, char **argv)
{
    FILE *f;
    uint8_t *data;
    long size;
    int loops = 1, i;
    RecStats st;

    if (argc < 2) {
        fprintf(stderr, "usage: %s 2drec.bin [loops] [-q]\n", argv[0]);
        return 2;
    }
    for (i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-q") == 0) {
            sQuiet = 1;
        } else {
            loops = atoi(argv[i]);
        }
    }
    f = fopen(argv[1], "rb");
    if (f == NULL) {
        perror(argv[1]);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = malloc((size_t)size);
    if (data == NULL || fread(data, 1, (size_t)size, f) != (size_t)size || memcmp(data, "P2D2REC1", 8) != 0) {
        fprintf(stderr, "can't read %s\n", argv[1]);
        return 1;
    }
    fclose(f);
    NitroPort_Render2DSetClock(HostClock);
    sGpuObjsRec = getenv("REC_GPUOBJS") != NULL && atoi(getenv("REC_GPUOBJS")) != 0;
    if (getenv("REC_OBJSIGN") != NULL && atoi(getenv("REC_OBJSIGN")) != 0) {
        sObjSignRec = atoi(getenv("REC_OBJSIGN"));
        NitroPort_Render2DObjSigns(1);
    }
    if (getenv("REC_AB") != NULL) {
        /* (REC_AB=1: the old way's pictures, then the shortcuts', compared
         * frame by frame: under, over, and the alphas of over's shown
         * pixels) */
        int pass;

        for (pass = 1; pass <= 2; pass++) {
            NitroPort_Render2DFast = pass == 2;
            sAbPass = pass;
            memset(&st, 0, sizeof(st));
            memset(NitroPort_BgVram, 0, 0x80000);
            memset(NitroPort_ObjVram, 0, 0x40000);
            memset(NitroPort_LcdcVram, 0, 0xA4000);
            sDebugRedraw = 1;
            sQuiet = 1;
            Play(data, (size_t)size, &st);
            printf("ab pass %d (shortcuts %s): drawn %u, partial %u\n", pass, pass == 2 ? "on" : "off", st.drawn,
                   st.myPartial);
        }
        printf("ab: %u frames differ between the old way and the shortcuts (first %d)\n", sAbBad,
               sAbBad ? (int)sAbFirst : -1);
        return sAbBad != 0;
    }
    memset(&st, 0, sizeof(st));
    for (i = 0; i < loops; i++) {
        /* (each play from nothing, as the console's first take: its VRAM
         * blocks the recording's first) */
        memset(NitroPort_BgVram, 0, 0x80000);
        memset(NitroPort_ObjVram, 0, 0x40000);
        memset(NitroPort_LcdcVram, 0, 0xA4000);
        Play(data, (size_t)size, &st);
        sQuiet = 1;
        sFramesPerPlay = st.frames;
    }
    printf("frames %u, drawn %u (partial %u, sprites' lines %u, sprites only %u, alphas %u, BLDY %u), differing %u (%u before a whole picture, of them %u differing; %u alphas differing, an older recording's: all pixels')\n",
           st.frames, st.drawn, st.paths[1], st.paths[2], st.paths[3], st.paths[4], st.paths[5], st.bad, st.unsynced, st.loose, st.alphaOld);
    printf("here: partial %u, sprites' lines %u; the place name sign pasted on %u; drawn here %u; the GPU's sign on %u, pasted instead %u; a weather's sprites left out on %u (%u not in the atlas)\n", st.myPartial, st.myLines, st.signed_, st.ownDraws, st.gpuSigned, st.gpuFallback, st.objFrames, st.objMissing);
    printf("console (one play), ms a take+draw: take %.2f check %.2f draw %.2f (wall %.2f)\n",
           st.consoleTakeUs / 1000.0 / (st.frames ? st.frames : 1), st.consoleCheckUs / 1000.0 / (st.frames ? st.frames : 1),
           st.consoleDrawUs / 1000.0 / (st.frames ? st.frames : 1), st.consoleWallUs / 1000.0 / (st.frames ? st.frames : 1));
    printf("pc, us a take+draw: take %.1f check %.1f draw %.1f\n", st.takeUs / st.frames, st.checkUs / st.frames,
           st.drawUs / st.frames);
    return st.bad != 0;
}
#endif
