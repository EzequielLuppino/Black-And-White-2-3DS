/*
 * The 2D renderer's two-layer output (port_render2d.c), for a compositor
 * that draws the 3D between the layers itself (the 3DS's GPU, at the
 * screen's size). Plain C types only: the 3DS program includes this next
 * to libctru, where NitroSDK's headers can't go.
 */
#ifndef NITRO_PORT_RENDER2D_H
#define NITRO_PORT_RENDER2D_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* NitroPort_Render2DSplit draws an engine's picture in two layers: under
 * gets what's behind the 3D (the picture without BG0), over the layers in
 * front of it: colour | 0x8000 where they cover the 3D, 0 elsewhere, and
 * overAlpha each covering pixel's alpha over the 3D (16: opaque; less: it
 * blends with the 3D by alpha / 16, as BLDCNT says). Where a window hides
 * the 3D, over shows what's behind it. The master brightness isn't
 * applied: it's for the compositor (masterBright), as is BLDCNT's effect
 * on the 3D itself (tint3d). Without a 3D layer (has3d 0: BG0 isn't the
 * 3D, or the display mode isn't the normal one), under is the whole
 * picture and over isn't touched. The caller provides over and overAlpha
 * and the canvas (below); the rest is filled in. */
/* (the remaster's compositor drawing engine A's sprites itself:
 * NitroRender2DSplit.gpuObjs) A sprite, one OAM entry, as the picture would
 * have it: its top left on the canvas (x; y on the picture's lines, the
 * tall field's), its size and flips, and its pixels' top left in the atlas
 * (NITRO_GPU_OBJ_ATLAS_W x _H, RGBA5551: red in the top bits, 0 where
 * it's clear; unflipped). What it is (key: OAM's attributes but its place)
 * and where OAM has it (rawX 0-511, rawY 0-255) find it again in another
 * frame's OAM (NitroPort_GpuObjHalfway). What the game told of what it's of
 * (moved, NitroPort_SetOamMoves: 1 moved mdx, mdy pixels since the frame
 * before; 2 just come on; 0 nothing). */
typedef struct NitroGpuObj {
    uint32_t key;
    short x, y, rawX, rawY;
    uint8_t w, h, hflip, vflip;
    uint16_t ax, ay;
    short mdx, mdy;
    uint8_t moved;
} NitroGpuObj;
#define NITRO_GPU_OBJ_MAX 128
#define NITRO_GPU_OBJ_ATLAS_W 256
#define NITRO_GPU_OBJ_ATLAS_H 128

typedef struct NitroRender2DSplit {
    int has3d;         /* BG0 is the 3D, drawn between under and over */
    int prio3d;        /* its priority, 0-3 */
    int scroll3d;      /* BG0HOFS, 0-511: the 3D moved left by this many pixels */
    /* (an H-blank effect, NitroPort_LineRegs) scroll3d on each line, when
     * it differs from line to line (scroll3dLines; else 0 and scroll3d is
     * every line's) */
    int scroll3dLines;
    short scroll3dLine[192];
    /* The 3D as a first target of BLDCNT's effect: 0 none; 1 its pixels
     * blended with what's behind them by eva / 16 and evb / 16; 2
     * brightened by evy / 16; 3 darkened. */
    int tint3d;
    int eva, evb, evy;
    int blend3d;       /* BLDCNT's second targets (bits 8-13): what 3D pixels of alpha 1-30 blend with */
    /* (asked for with gpuBgs, below) The BG left out of the picture for the
     * compositor to draw itself (a bit, or 0 none), and what it takes to:
     * BLDALPHA's eva and evb (0-16) blending it onto the 3D, its scroll,
     * and its picture's key (its map, tiles and colours: drawn again,
     * NitroPort_Render2DBgPicture, when it changes). */
    int gpuBgLeftOut;
    int gpuBgEva, gpuBgEvb, gpuBgHofs, gpuBgVofs;
    uint64_t gpuBgKey;
    /* (asked for with gpuObjs, below) Engine A's sprites left out of the
     * picture for the compositor to draw itself, in front of it all (1),
     * or drawn in it (0); and those sprites, back to front, into gpuObj
     * (their pixels into gpuObjAtlas). */
    int gpuObjsLeftOut;
    int gpuObjCount;
    /* (the sprites left out) Those behind the layer in front of the 3D
     * (over): behind the BG of a band the compositor draws (gpuCircleOn 3:
     * a weather's drops under the HM cut-in's band, which hides them where
     * it isn't clear), or behind every BG in front of the 3D (the text
     * box's, over the rain), in front of the 3D. 1 + the priority they're
     * behind (their OAM priority above it), the compositor drawing them
     * before that layer, over the rest, and the others after it; 0 none
     * (all in front of it all). */
    int gpuObjsUnder;
    /* (asked for with gpuCircle, below) A circle fade's window left out
     * of the picture for the compositor to draw (1): the picture drawn as
     * inside it everywhere; outside it the backdrop (gpuCircleColor,
     * RGB555); its middle on the canvas (the picture's lines) and radius.
     * Or (2) a band of lines (the screen opening walking out of a
     * building): the picture drawn as the band shows it everywhere; the
     * band's lines gpuCircleY to gpuCircleR - 1 on the canvas, the backdrop
     * above and below. Or (3, asked for with gpuCircle's 2) one BG shown
     * in a band of lines and the rest outside it (the HM cut-in's band):
     * the picture drawn as outside the window everywhere, with that BG too,
     * alone in front of the 3D (over), for the compositor to show in the
     * band's lines only, gpuCircleY to gpuCircleR - 1, the backdrop
     * (gpuCircleColor) behind it there; and in its columns only,
     * gpuCircleX to gpuCircleRight - 1 on the canvas (the whole width but
     * as the cut-in's stripe first slides on from the right). */
    int gpuCircleOn;
    int gpuCircleX, gpuCircleY, gpuCircleR, gpuCircleColor, gpuCircleRight;
    /* (asked for with gpuSigns, below) A BG left out of the picture for the
     * compositor to draw itself over it, a band of the BG's lines moved up
     * or down as the BG scrolls (a bit, or 0 none): the place name sign as
     * it slides in and out. Where its band is on the canvas (its top line
     * with the BG's vertical scroll 0, gpuSignY; gpuSignRows lines), its
     * vertical scroll as the picture was drawn (0-511), its picture's key
     * (NitroPort_Render2DSignPicture made again when it changes), and what
     * the band shows, hashed (as NitroPort_Render2DSignNow has it: a frame
     * shows this sign only when its own is the same). */
    int gpuSignLeftOut;
    int gpuSignY, gpuSignRows, gpuSignVofs;
    uint64_t gpuSignKey;
    uint32_t gpuSignContent;
    /* (asked for with gpuSpans, below) An H-blank effect's windows left out
     * of the picture for the compositor to draw itself (1): each line's
     * part they show, spanLo to spanHi - 1 (the DS's x; spanLo == spanHi:
     * none), the backdrop (backdrop) to be drawn in front of it all on the
     * rest of the line. Or 0: the windows in the picture, as without. */
    int gpuSpansOn;
    short spanLo[192], spanHi[192];
    int masterBright;  /* the MASTER_BRIGHT register: mode in bits 14-15, factor 0-16 */
    int backdrop;      /* the backdrop colour (RGB555): what shows where no layer does */
    uint16_t *over;    /* width x 192 (x height with top) */
    uint8_t *overAlpha;/* width x 192 (x height with top) */
    /* The picture's canvas (the caller's choice, kept by the call): 0 or
     * 256 for the DS's screen; up to 320 for the remaster's wider upper
     * screen, the DS's x = 0 at origin. under, over and overAlpha are
     * width pixels a line then. Beyond the DS's 256 pixels: a BG with
     * clip set shows nothing there (the backdrop does), without it its map
     * goes on; OBJs placed past the DS's edges show; with anchorWindows,
     * the game's windows on a BG (text boxes, menus, the place name sign)
     * move to the nearer edge of the screen unless they're across its
     * middle (NitroPort_WideWindows). */
    int width, origin;
    uint8_t clip[4];
    int anchorWindows;
    /* Draw from the display state taken by NitroPort_Render2DTakeState
     * (registers, palettes, OAM as they were then), not the live one. */
    int snapshot;
    /* (the remaster's screens) A window from the DS's x 1 or to its x 255
     * (games' 0-255: the right end is exclusive) taken to the screen's edge:
     * no column of the DS's picture left out (the wider canvas does so
     * anyway). */
    int windowsToEdge;
    /* (the remaster's lower screen as a tall panel: nitro_port_lowermenu.h)
     * The picture's lines: 0 or 192 for the DS's screen; up to
     * NITRO_RENDER2D_MAX_H to go on below it, the BGs' maps and the OBJs
     * going on there as they would were the DS's screen taller (line y of
     * a BG is its map's row y + its scroll; an OBJ is on line y when
     * (y - its OAM y) & 255 is within it). Only on the DS's width (width 0
     * or 256) and without the 3D (else 192); the H-blank effects' lines
     * past 191 are line 191's. under is width x height then. The caller's
     * choice, kept by the call. */
    int height;
    /* (the field at the DS's pixel size on the 3DS's whole screen:
     * NitroPort_WideLayout) The DS's line 0 at the picture's line top, the
     * picture height lines (both the caller's, kept by the call): the
     * BGs' maps, the OBJs and the H-blank effects' lines go on above and
     * below the DS's as they would were its screen taller, the windows from
     * its top or to its bottom from the picture's, the 3D on every line.
     * Only for engine A, with the wider canvas. over and overAlpha are
     * width x height then. 0: the DS's line 0 at the top. */
    int top;
    /* (a battle's start on the wider field: NitroPort_SetFieldEffect) The
     * picture at the DS's size and layout (256 x 192, as the game draws its
     * effect: its windows, slices, wipes), stretched by the compositor to
     * fill the screen, over the 3D at the screen's own size (its H-blank
     * scrolls stretched with it). Set by NitroPort_WideLayout; else 0. */
    int stretch;
    /* (the remaster's compositor, which can draw a repeating BG itself
     * from a picture of its whole map, scrolled on the GPU: the field's
     * weather, NitroPort_RepeatingBgs) The BGs it may draw so (a bit each;
     * 0 none). One that's in front of the 3D with nothing between and
     * alpha-blended onto it alone is left out of the picture
     * (gpuBgLeftOut, above), and its scroll doesn't count as a change
     * (NitroPort_Render2DSplitIfChanged): the picture isn't drawn again
     * as it scrolls. The caller's choice, kept by the call. */
    int gpuBgs;
    /* (the remaster's compositor, which can draw engine A's sprites
     * itself, each where OAM has it in the frame it shows, halfway in the
     * in-between frames: the HM cut-in's wind and its Pokemon smooth at 60
     * frames a second, NitroPort_GpuSprites) Whether it may (1), and the
     * caller's NITRO_GPU_OBJ_MAX sprites and atlas for them. They're left
     * out of the picture (gpuObjsLeftOut) when they're all in front of
     * everything, as the DS draws them anyway: normal sprites (not
     * affine, semi-transparent, a window's or a bitmap; no mosaic), none
     * behind a BG (but the BG of a band the compositor draws, gpuCircleOn
     * 3, or all of those in front of the 3D at once, none of them alpha
     * blended: gpuObjsUnder), all shown inside and outside the windows, no
     * colour effect on them, no H-blank effect, their pixels fitting the
     * atlas.
     * Their places then don't count as a change
     * (NitroPort_Render2DSplitIfChanged): the picture isn't drawn again as
     * they move. The caller's choice, kept by the call. */
    int gpuObjs;
    NitroGpuObj *gpuObj;
    uint16_t *gpuObjAtlas;
    /* (the remaster's compositor, which can draw a circle fade itself:
     * the screen closing or opening round the player, walking into Eterna
     * Forest, at 60 frames a second, its radius halfway in the in-between
     * frames) Whether it may (1). Engine A's circle (NitroPort_SetWindowCircle)
     * is left out (gpuCircleOn) when it's the only window, nothing shows
     * outside it (no layer, no effect) and everything shown shows inside it,
     * with the colour effects; with an H-blank effect, only the windows'
     * registers differing from line to line. Its radius and middle then don't
     * count as a change. So is a band of lines (gpuCircleOn 2): the only
     * window on and empty on every line, each line showing all that's
     * shown or nothing, the lines differing only in the windows' registers
     * and WININ/WINOUT; which lines it has doesn't count as a change. With
     * 2 too (3), one BG in a band of lines (gpuCircleOn 3: window 0 alone
     * across the DS's screen, no H-blank effect, inside it that BG alone of
     * the BGs, outside it everything else; the BG alone in front of the 3D,
     * the sprites behind it or drawn by the compositor); its lines aren't
     * a change. The caller's choice, kept by the call. */
    int gpuCircle;
    /* (the remaster's compositor, which can draw a band of a BG's lines
     * itself over the picture, where the BG's vertical scroll has it in the
     * frame it shows and halfway in the in-between frames: the place name
     * sign sliding in and out at 60 frames a second) The BGs it may draw so
     * (a bit each; 0 none). One is left out of the picture (gpuSignLeftOut,
     * above) when it's in front of everything (every other BG and the 3D
     * behind it, no sprite shown, no colour effect on it as a first target,
     * no windows, no H-blank effect, the 3D on), a text BG of 256 x 256 with
     * all it shows in at most 7 rows of tiles of its map's upper half (the
     * rest of its map clear: a band at the screen's top), no other copy of
     * them on the picture as it scrolls round its map, and on a tall field
     * (top) all of them in one of the game's windows moved up to the
     * picture's top (NitroPort_WideWindows), alone on the BG. Its vertical scroll then doesn't count as a change
     * (NitroPort_Render2DSplitIfChanged): the picture isn't drawn again as
     * it slides. The caller's choice, kept by the call. */
    int gpuSigns;
    /* (the remaster's compositor, which can draw an H-blank effect's
     * windows itself along with the 3D's lines: the slices of a battle's
     * start in grass and their black edges moving together at 60 frames a
     * second, halfway in the in-between frames, where the game moves them
     * 30 times) Whether it may (1). They're left out of the picture
     * (gpuSpansOn) on a battle's start (stretch), with the 3D, its lines
     * scrolled apart (not all the same), and on every line windows that
     * show everything (the colour effects too) or nothing, in one part at
     * most (no OBJ window, no circle), hiding something on some line, and
     * nothing in front of the 3D (a trainer's battle start's Poke Ball
     * halves, sprites going with the screen's halves, keep them in). Where
     * a window hides the 3D, over then shows nothing (not what's behind
     * it): the compositor draws the backdrop there. The caller's choice,
     * kept by the call. */
    int gpuSpans;
} NitroRender2DSplit;
#define NITRO_RENDER2D_MAX_H 256
/* (the game's thread, when it hands a frame to a drawing thread) Take the
 * engine's registers, palettes and OAM as they are now, for the next draw
 * with split->snapshot set: what the game changes while it's being drawn
 * doesn't get mixed in. */
void NitroPort_Render2DTakeState(int engine);
/* An engine's affine OBJs drawn smoothly (on: their texels blended, as
 * the remaster smooths what it scales up; a pixel mostly clear, clear) or
 * as the DS draws them (off, the default). The game's thread (the bag in
 * the lower menu's panel: its bag 1.25 times as big). */
void NitroPort_Render2DSmoothObjs(int engine, int on);
void NitroPort_Render2DSplit(int engine, uint16_t *under, NitroRender2DSplit *split);
/* The display capture (DISPCAPCNT): the engine A picture, with the 3D image
 * over it where the game captures the 2D+3D source, into the LCDC VRAM bank
 * the sub engine's bitmap shows. NitroPort_CaptureEngineAImage takes the
 * image the caller has (the frame's or the in-between frame's); img3d NULL
 * captures without it. NitroPort_CaptureEngineA acquires the newest. */
void NitroPort_CaptureEngineA(const uint16_t *picture);
void NitroPort_CaptureEngineAImage(const uint16_t *picture, const uint16_t *img3d, const uint8_t *alpha3d);
/* (the game's thread, handing a frame to a drawing thread, with
 * NitroPort_Render2DTakeState) Take DISPCAPCNT as the frame left it and
 * end the capture as far as the game can tell; from then on the capture
 * reads the registers taken, not the live ones. */
void NitroPort_CaptureTake(void);
/* Whether the frame taken has a display capture armed (it needs engine A's
 * composed picture in memory). */
int NitroPort_CaptureArmed(void);
/* The display capture as a plain blend of A and B (DISPCAPCNT armed, mode
 * 2, A the 2D+3D, B a VRAM image, the whole 256x192 screen, eva + evb <=
 * 16, eva > 0): where it goes, B, and the weights, and 1; else 0 (any other
 * capture, or none). For the 3D image's conversion to do the blend as it
 * goes (NitroPort_Gx3dSetCaptureBlend). */
int NitroPort_CaptureBlendPlan(uint16_t **dest, const uint16_t **srcB, uint32_t *eva, uint32_t *evb);
/* NitroPort_CaptureEngineAImage on the rows y0 to y1 - 1 alone (two threads
 * can take a part each: a row reads and writes only its own), and with
 * finish the capture's end (the bank's other views, the register): once,
 * after all the rows (a call with no rows can do it). */
void NitroPort_CaptureEngineAImageRows(const uint16_t *picture, const uint16_t *img3d, const uint8_t *alpha3d, int y0,
                                       int y1, int finish);
/* POWCNT1 bit 15: engine A's picture goes to the upper screen. */
int NitroPort_EngineAOnTop(void);
/* The same, unless nothing it draws from changed since the last call for
 * that engine (returns 0 then, 1 when drawn). */
int NitroPort_Render2DSplitIfChanged(int engine, uint16_t *under, NitroRender2DSplit *split);
/* The lines the last NitroPort_Render2DSplitIfChanged of an engine that drew
 * changed: lo to hi - 1, of them those marked in mask (NULL: all); hi -1:
 * any of them (drawn whole, or changed some other way). mask is the
 * renderer's, good until its next call for the engine. */
void NitroPort_Render2DLastLines(int engine, int *lo, int *hi, const uint8_t **mask);
/* (debug: PORT_2D_RECORD) Engine A's inputs and results recorded from now,
 * each take and draw, into a buffer of bytes (0: no memory); stopped and
 * written to path (NULL: dropped), the bytes written or -1; whether it's
 * still recording (it stops by itself when the buffer's full). The PC's
 * replay: port/tools/render2d_replay --rec. */
int NitroPort_Render2DRecStart(size_t bytes);
long NitroPort_Render2DRecStop(const char *path);
int NitroPort_Render2DRecording(void);
/* (debug: PORT_2D_BENCH) Such a recording played through engine A, timed:
 * out[0] frames, [1] drawn, [2] differing from the recording's pictures,
 * [3-5] the takes', checks' and draws' clock ticks. */
void NitroPort_Render2DRecPlay(const uint8_t *data, size_t size, uint16_t *under, uint16_t *over, uint8_t *alpha,
                               NitroGpuObj *gpuObj, uint16_t *gpuAtlas, uint64_t out[6]);
/* (for the log) How many times NitroPort_Render2DSplitIfChanged drew an
 * engine's picture since the last call: for a change to its registers,
 * palettes or OAM (registers), or to the VRAM it shows (vram). */
void NitroPort_Render2DChangeStats(int engine, unsigned *registers, unsigned *vram);
/* (for the log) How many times since the last call the change check found
 * an engine's OBJ VRAM changed only where no sprite shown has its tiles
 * (hashed whole: the compositor not drawing the sprites). */
unsigned NitroPort_Render2DObjTilesUnseen(int engine);
/* (for the log) Of those, how many times only its sprites were made again
 * since the last call: the compositor's (NitroRender2DSplit.gpuObjs), the
 * picture otherwise the same, its layers left as they were. */
unsigned NitroPort_Render2DSpritesOnly(int engine);
/* Whether the last NitroPort_Render2DSplitIfChanged for an engine made its
 * sprites again and nothing else (0 when it drew the picture whole, or
 * drew nothing): a picture quick to hand over, its layers as they were. */
int NitroPort_Render2DLastSpritesOnly(int engine);
/* (for the log) The time NitroPort_Render2DSplitIfChanged has spent on an
 * engine since the last call, in the clock's ticks: finding out whether
 * the picture changed (checking), drawing it (drawing), and of that the
 * HM cut-in's sprites' atlas (sprites). With a clock set (0 without). */
void NitroPort_Render2DSetClock(uint64_t (*clock)(void));
void NitroPort_Render2DTimes(int engine, uint64_t *checking, uint64_t *drawing, uint64_t *sprites);
/* An engine's master brightness (its MASTER_BRIGHT register), from the
 * state taken when the frame was handed over (snapshot: 1) or as it is: for
 * a screen not drawn (the lower menu's panel showing the map) whose
 * brightness still counts (the menu fades with it). */
unsigned NitroPort_Render2DMasterBright(int engine, int snapshot);

/* A BG of engine A's whole map (256 x 256 pixels: a text BG of that size;
 * 0 otherwise, nothing written) into out, a line of 256 after another, as
 * RGBA5551 (red in the top bits; 0 where the BG is clear): what the
 * compositor draws a BG left out of the picture from (gpuBgLeftOut). From
 * the state taken (snapshot: 1) or the live one; the VRAM as it is. */
int NitroPort_Render2DBgPicture(int bg, int snapshot, uint16_t *out);
/* The band of engine A's BG a picture left out (gpuSignLeftOut, its band
 * gpuSignY to gpuSignY + gpuSignRows - 1), as the picture would have it
 * were the BG's vertical scroll 0: on the canvas the picture had (layout:
 * that split, its width, origin, clip, windows, top and height, from the
 * state it was drawn from), each of the band's lines the canvas's width,
 * into out (width x rows) as RGBA5551 (red in the top bits; 0 where the BG
 * is clear). What the compositor draws it from, moved up by the scroll. 1
 * if drawn, else 0 (nothing written). */
int NitroPort_Render2DSignPicture(const NitroRender2DSplit *layout, int bg, uint16_t *out);
/* The most lines of a band NitroPort_Render2DSignPicture draws. */
#define NITRO_SIGN_MAX_ROWS 56
/* (the game's thread, each frame it hands over) The BG that would be left
 * out as a sign now (gpuSignLeftOut's), on the canvas of the last picture
 * asked to (its gpuSigns), from the live state, and what its band shows,
 * hashed (*content: gpuSignContent's); else -1 (*content 0). */
int NitroPort_Render2DSignNow(uint32_t *content);
/* Engine A's BG scrolls now (BG0-3's HOFS and VOFS, 9 bits each). */
void NitroPort_Render2DBgOffsets(uint16_t out[8]);
/* The same, and each as fx32 (fine: 12 bits under the pixel, 0 to 512):
 * where the game has a BG's scroll finer than a pixel
 * (NitroPort_SetBgFineScroll, set in the frame before, within 3 pixels of
 * the register's), that; else the register's. Once a frame. */
void NitroPort_Render2DBgOffsetsFine(uint16_t out[8], int32_t fine[8]);
/* (the game, as it sets a BG's scroll from a place it keeps finer than a
 * pixel: Eterna Forest's light following the camera) Engine A's BG's
 * scroll as fx32 (12 bits under the pixel), as it would be drawn: the
 * compositor can draw it there, and halfway between two in the in-between
 * frames, where the whole pixels go 1, 2 or 3 a step. */
void NitroPort_SetBgFineScroll(int bg, int32_t hofs, int32_t vofs);

/* (the game's thread, as it hands a frame over) Engine A's sprites as OAM
 * has them now, placed as the last picture that left them out had them
 * (NitroRender2DSplit.gpuObjsLeftOut: its canvas; their atlas fields 0),
 * in OAM order: how many (at most max), or -1 when no picture has left
 * them out since they were last drawn in one. */
int NitroPort_Render2DObjPlaces(int engine, NitroGpuObj *out, int max);
/* (the game's thread, as it hands engine A's OAM over: render_oam.c) Each
 * OAM entry's move since the frame before, as the game moved what it's of
 * (a weather's drop: told[i] 1, dx[i] and dy[i] pixels; 2 just come on; 0
 * nothing told), for the places (NitroPort_Render2DObjPlaces:
 * NitroGpuObj.moved). */
void NitroPort_SetOamMoves(const uint8_t told[128], const int16_t dx[128], const int16_t dy[128]);
/* The sprites to draw in the frame between two frames (before and after:
 * NitroPort_Render2DObjPlaces), each where it is halfway: one the game told
 * of (NitroGpuObj.moved: a weather's drop) after's half its move back (just
 * come on, half the usual move of its kind's), before's not drawn; each
 * other sprite of
 * before found in after (the nearest of its kind, at most 96 pixels across
 * and 32 down away, OAM's x going round 512 and its y 256; the nearest of
 * its kind in before as well; else, its picture changed, the nearest of its
 * size within 32 across and 16 down, with after's picture); one going off or just come on moved half as
 * far as most of its kind, back or on (or, where its kind doesn't move, one
 * going off where it is, one come on not yet). Back to front (the DS's
 * lowest priority first, of each the last in OAM first), into out (at most
 * max): how many. nBefore < 0: after's, as they are. */
int NitroPort_GpuObjsBetween(const NitroGpuObj *before, int nBefore, const NitroGpuObj *after, int nAfter,
                             NitroGpuObj *out, int max);

/* (the game's thread, each frame it hands over: NitroRender2DSplit.gpuSpans)
 * Engine A's lines as the compositor draws them itself in this frame: each
 * line's 3D scroll (BG0HOFS, 0-511: the 3D moved left by it) and the part
 * its windows show (lo to hi - 1, the DS's x; lo == hi: none). on: an
 * H-blank effect's lines (NitroPort_LineRegs), each line's windows showing
 * everything or nothing as gpuSpans has it (toEdge as windowsToEdge); else
 * 0, the rest not filled in. slices: and a picture would leave them out
 * (gpuSpansOn: something hidden, the 3D's lines scrolled apart; a battle's
 * start's first frame of them has neither, all of each line shown). */
typedef struct NitroLineSpans {
    int on, slices;
    short scroll[192], lo[192], hi[192];
} NitroLineSpans;
void NitroPort_Render2DLineSpansNow(int toEdge, NitroLineSpans *out);
/* The lines halfway from one frame's to the next's (before and after, both
 * on: NitroPort_Render2DLineSpansNow; else after's as they are), for an
 * in-between frame: each line's 3D scroll (-256 to 255, finer than a pixel)
 * and shown part (lo to hi, the DS's x; lo == hi: none). A line's scroll
 * halfway the shorter way round (more than 128 pixels: after's, and its
 * part); its part's edges halfway, a part shrunk away to nothing going
 * towards the side it touches; a side hidden in one of the two frames
 * only as far as the line's 3D, moved halfway, leaves it uncovered (the
 * battle's start's slices change sides as they start going apart). */
void NitroPort_LineSpansHalfway(const NitroLineSpans *before, const NitroLineSpans *after, float scroll[192],
                                float lo[192], float hi[192]);

/* (the game's thread, as it hands a frame over) Engine A's circle fade as
 * it is now, on the canvas of the last picture that left it out
 * (gpuCircleOn): 1 with its middle and radius, 2 a band of lines (y to
 * r - 1, x 0), 3 one BG's band of lines (y to r - 1, its columns x & 0xFFFF
 * to x >> 16, less 1), 0 when it's off, -1 when no picture has left one out
 * since one was last drawn in a picture. */
int NitroPort_Render2DCircleNow(int engine, int *x, int *y, int *r);

/* One BG of an engine alone (for capturing it: nitro_port_wideart.h), on
 * the canvas layout gives (width, origin, clip, anchorWindows; NULL: the
 * DS's), its bands drawn as the picture's are: out is width x 192 pixels
 * (colour | 0x8000, or 0). Its key (NitroPort_WideArtFind), scroll and
 * priority go to the others. 0 if the BG isn't shown or is the 3D (nothing
 * drawn then). */
int NitroPort_Render2DLayer(int engine, int bg, const NitroRender2DSplit *layout, uint16_t *out,
                            uint64_t *key, int *hofs, int *vofs, int *prio);

/* The OBJ groups of an engine's picture (for wide art: the OBJs of one
 * priority and one palette, the 8-bit ones of a priority together; not
 * the window or bitmap OBJs): each group's number (priority << 5 |
 * palette, or 16 for 8-bit), its key (a fingerprint of its OBJs' pixels and
 * colours, not where they are: NitroPort_WideArtFind), its priority, where
 * it is (OAM's x 0-511 and y 0-255 of one of its OBJs: its art moves with
 * it) and how many OBJs. How many groups went to groups (at most max). */
typedef struct NitroObjGroup {
    uint64_t key;
    int group, prio, x, y, count;
} NitroObjGroup;
int NitroPort_Render2DObjGroups(int engine, const NitroRender2DSplit *layout, NitroObjGroup *groups, int max);
/* One OBJ group alone, as NitroPort_Render2DLayer draws a BG (its art in
 * the bands where it has one). 0 if none of it shows. Not on the drawing
 * threads (one at a time). */
int NitroPort_Render2DObjLayer(int engine, int group, const NitroRender2DSplit *layout, uint16_t *out);
/* The pictures a screen's layout draws (NITRO_WIDE_PICTURE parts whose
 * files are there): which (NitroPort_WidePictureName), with which BG and
 * that BG's priority, the picture's top-left on the canvas and size, how
 * far it's turned. How many went to out (at most max). */
typedef struct NitroWidePictureShown {
    int picture, bg, prio, x, y, w, h, angle;
} NitroWidePictureShown;
int NitroPort_Render2DPictures(int engine, const NitroRender2DSplit *layout, NitroWidePictureShown *out, int max);
/* The art folder's pictures of the layers an engine shows now (its BGs',
 * its OBJ groups'), not shared yet, written into the folder's share/
 * without the game's art (nitro_port_wideart.h): each pixel the same as
 * the layer's own, where the picture was made, left out (NITRO_WIDE_ART_GAME
 * for a BG's: the renderer puts the player's own game's back; nothing for
 * an OBJ group's: its sprites show there anyway), and a picture of the
 * bands only, nothing in the DS's part. A BG laid out in parts only where
 * its picture was made. How many were written. The game's thread, between
 * frames (as NitroPort_WideArtCapture). */
int NitroPort_Render2DShareArt(int engine);

/* (the platform: Black 2's place name sign, BG3 inside the OBJ window)
 * Whether engine A's states taken with the sign are drawn without it, for
 * it to be pasted over the picture after each draw: on only where the
 * caller pastes it, in the same thread, the DS's 256 x 192 canvas
 * (port_render2d.c, "the place name sign, BW2's"). */
void NitroPort_Render2DObjSigns(int on);
/* (after engine A's draw, before the picture's used) The sign of the last
 * state taken pasted over the layers in front of the 3D (over, alpha; and
 * under, or NULL), the DS's 256 columns at origin of a canvas width wide;
 * what was there kept. 0: no sign (nothing pasted); 2: the same sign as
 * pasted before (the picture as it was, if not drawn since); else 1. Takes
 * off the one before first. */
int NitroPort_Render2DObjSignPaste(uint16_t *over, uint8_t *alpha, uint16_t *under, int width, int origin,
                                   int kept);
/* (kept: the picture not taken off before the draw, as it was pasted, but
 * for the lines drawn over since, told here: then a sign the same as
 * pasted before is pasted again on those lines alone, else the one before
 * is taken off first; mask NULL: lo to hi - 1 all) */
void NitroPort_Render2DObjSignLinesDrawn(const uint8_t *mask, int lo, int hi);
/* (before engine A's next draw) The pasted sign taken off: the picture as
 * the renderer left it. */
void NitroPort_Render2DObjSignRestore(void);
extern uint32_t NitroPort_Render2DObjSignPastes;
/* (the platform, instead of pasting it: the GPU draws it) The sign of the
 * last state taken as quads of a picture (pic: 256 x 256, colour | 0x8000
 * where shown, 0 clear; made again only when *key, its content's, differs
 * and set to it): q[k] the DS place x0, y0, x1, y1 and the picture's
 * texels u0, v0, u1, v1 there (u1 < u0, v1 < v0: flipped), in the order
 * drawn (each over those before). The count, or -1: no sign, or not one
 * drawn so (pasted instead). The quads' layout: 8 shorts each. */
int NitroPort_Render2DObjSignGpu(uint16_t *pic, uint32_t *key, short (*q)[8], int max);   /* (pastes with something on the picture) */

#ifdef __cplusplus
}
#endif
#endif
