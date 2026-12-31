/*
 * The DS's two 2D graphics engines, drawn in software.
 *
 * The game sets up the display through registers, palettes, OAM and VRAM,
 * all of which are ordinary memory in the port (port_ioreg.c,
 * port_memory.c). Once a frame this reads that state and draws what each
 * engine would show: 256x192 pixels in the DS's 15-bit colour (bits 0-4 red,
 * 5-9 green, 10-14 blue).
 *
 * What it draws, per engine:
 *   - the BG modes 0-5: text BGs (4 and 8 bits per pixel, flips, extended
 *     palettes), affine BGs, and the extended affine BGs (16-bit map
 *     entries, 256-colour and direct-colour bitmaps), with scrolling and
 *     affine transforms;
 *   - OBJs (sprites): normal and affine (double size), 4 and 8 bits per
 *     pixel with extended palettes, 1D and 2D character mapping, bitmap
 *     OBJs, semi-transparent OBJs and OBJ windows;
 *   - windows 0, 1 and OBJ, colour effects (alpha blending, brightness up
 *     and down) and the master brightness the game fades the screen with;
 *   - engine A's display modes: off, normal, and VRAM display.
 *   - H-blank effects (NitroPort_LineRegs: the battles' start, a wavy
 *     screen): each line's BG scroll and windows as the game set them for
 *     it, and the 3D's scroll on each line for the compositor
 *     (NitroRender2DSplit.scroll3dLine); the rest of the registers (the
 *     colour effects, the affine BGs' matrices, OAM) as they are at the
 *     frame's end.
 * Not yet: DS 3D on the 3DS GPU (PC shows captured triangles), mosaic, the large
 * bitmap BG of mode 6, the main-memory display mode and display capture
 * (the legendary Pokemon's motion blur).
 *
 * VRAM: each CPU view (engine A BG, A OBJ, B BG, B OBJ, LCDC) is its own
 * block in the port (mmap_global.h), so BG and OBJ graphics are read where
 * the game wrote them. Extended palettes are loaded through the LCDC view;
 * the VRAM bank registers say which bank holds them, and they're read from
 * that bank's LCDC area.
 *
 * Speed: this runs on the 3DS's CPU for both screens every frame, so it
 * works a line at a time and a tile at a time: a text BG reads each map
 * entry and each tile row once for the pixels it covers, each line only
 * looks at the OBJs on it (sorted out once a frame), the windows are worked
 * out once a line, and a pixel's two front-most layers are found walking the
 * BGs in priority order. A layer's pixel is its colour with bit 15 set, or 0
 * where it's transparent. tests/render2d_reference.c is the plain version
 * this was made from; test_render checks that both draw the same.
 *
 * The two engines can be drawn at the same time (from two threads): each
 * has its own working memory. One engine must not be drawn by two threads
 * at once.
 */

#include <nitro.h>
#include <nitro_port.h>
#include <nitro_port_gx3d.h>
#include <nitro_port_wide.h>
#include <nitro_port_wideart.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 256
#define H 192
#define HMAX NITRO_RENDER2D_MAX_H   /* (a tall picture: NitroRender2DSplit.height) */
/* The widest picture drawn (the 3DS remaster's upper screen: the DS's 256
 * pixels and 32 more each side; NitroRender2DSplit's canvas). */
#define WMAX 400   /* (the field at the DS's pixel size: the 3DS's 400; the wider screen's 320) */
#define OPAQUE 0x8000

/* ---------------------------------------------------------------- memory */

extern unsigned char NitroPort_IoReg[];

/* The blocks the renderer reads are aligned, and everything it reads as 16
 * or 32 bits is at an aligned offset in them (the masks keep it so). */
typedef u16 __attribute__((may_alias)) u16a;
typedef u32 __attribute__((may_alias)) u32a;

static inline u16 Rd16(const u8 *p, u32 off)
{
    return *(const u16a *)(p + off);
}

static inline void Wr16(u8 *p, u32 off, u16 v)
{
    *(u16a *)(p + off) = v;
}

static inline u32 Rd32(const u8 *p, u32 off)
{
    return *(const u32a *)(p + off);
}

#define IO16(off) Rd16(NitroPort_IoReg, (off))

/* LCDC addresses of the VRAM banks, relative to the LCDC view. */
/* port_memory.c: where a VRAM bank's contents are now (the capture's) */
unsigned char *NitroPort_VramBankHome(int bank);
static const u32 sBankLcdc[9] = {
    0x00000, 0x20000, 0x40000, 0x60000, 0x80000, 0x90000, 0x94000, 0x98000, 0xA0000
};

static u8 BankCnt(const u8 *io, int bank)
{
    /* VRAMCNT_A-G at 0x240-0x246, H at 0x248, I at 0x249 */
    return io[bank < 7 ? 0x240 + bank : 0x241 + bank];
}

/* The display state the drawing threads draw from (NitroPort_Render2DTake
 * State): the registers, palettes and OAM as they were when the game
 * handed the frame over, so that what the game does meanwhile (its next
 * frame's sprites, scroll, colours) doesn't get mixed into the picture.
 * The VRAM is read as it is (too big to copy each frame; the game changes
 * it in its V-blank work, and the drawers are waited for before that). */
/* The circle fades' windows (NitroPort_SetWindowCircle): on, middle,
 * radius in the DS's pixels; by engine and window. */
typedef struct WindowCircle {
    int on, cx, cy, r;
} WindowCircle;
static WindowCircle sCircles[2][2];
static u32 sCirclesSerial;

void NitroPort_SetWindowCircle(int engine, int window, int cx, int cy, int r)
{
    WindowCircle *c = &sCircles[engine ? 1 : 0][window ? 1 : 0];

    c->on = r >= 0;
    c->cx = cx;
    c->cy = cy;
    c->r = r < 0 ? 0 : r;
    sCirclesSerial++;
}

typedef struct State2D {
    u8 io[0x2000];
    u8 pltt[0x800];
    u8 oam[0x800];
    /* (an H-blank effect: NitroPort_LineRegs) the engine's registers on
     * each line, when they differ */
    int lines;
    u8 lineRegs[H][NITRO_LINE_REGS];
    /* (the wider screen) the windows moved or widened on each BG
     * (NitroPort_WideWindows), as they were: the game takes a menu's frame
     * off before the menu's tiles leave the VRAM (at its next V-blank), so
     * read live the menu showed a frame where the DS has it, 32 pixels to
     * the left of where it had been (2026-10-23); and the screen's layout
     * (NitroPort_WideSplits, NitroPort_WideParts), which the game also sets
     * before the new screen's tiles are in */
    NitroWideWindow wins[4][NITRO_WIDE_MAX_WINDOWS];
    int nwins[4];
    NitroWideSplit splits[NITRO_WIDE_MAX_SPLITS];
    int nsplits;
    NitroWidePart parts[NITRO_WIDE_MAX_PARTS];
    int nparts;
    uint32_t winSerial;
    WindowCircle circles[2];   /* (NitroPort_SetWindowCircle) */
    u32 mapHash;               /* (TakeMaps) the BGs' maps taken */
} State2D;
static State2D sState[2];

/* The BGs as they were when the display state was taken, at the addresses
 * they have in the VRAM (NitroPort_Render2DTakeState): their maps (screen
 * blocks), the tiles those show, a bitmap BG's picture.
 * The game writes them in its next frame's work too, before that frame's
 * V-blank: a window it opens is copied to the VRAM at once
 * (Window_CopyToVRAM). Drawn from the VRAM as it is, the window showed a
 * frame early with the windows, registers and palettes taken before it
 * was there: a YES/NO box where the DS has it, its frame black, then at
 * the wider screen's edge (2026-11-01). And the tiles: a page drawn
 * whole again (the options page: alike tiles shared, so a tile's number
 * goes to another picture each time) showed its new tiles through the map
 * taken for a frame, mixed up (2026-11-01). The rest of the VRAM there is
 * whatever was taken before (nothing shows it). */
static u8 sMapShadowA[0x80000], sMapShadowB[0x20000];

/* ----------------------------------------------------------- one engine */

#define OBJ_MOVES_MAX 32   /* sprite moves: the layout's, then the moved windows' */
#define WIDE_PICS_MAX 16   /* pictures a layout draws (NITRO_WIDE_PICTURE) */

typedef struct Engine {
    const u8 *ioAll;       /* all the registers (live, or a State2D's) */
    const u8 *io;          /* the engine's registers (A: +0, B: +0x1000) */
    /* (an H-blank effect) its first NITRO_LINE_REGS bytes on each line, or
     * NULL: io's on every line (NitroPort_LineRegs) */
    const u8 (*lines)[NITRO_LINE_REGS];
    const WindowCircle *circles;   /* windows 0 and 1 (NitroPort_SetWindowCircle) */
    const u8 *bgPltt;      /* 0x200 bytes */
    const u8 *objPltt;
    const u8 *oam;         /* 0x400 bytes */
    /* The BGs' VRAM: as it is, or (the display state taken) as it was then
     * (TakeMaps: what the BGs show, at the same addresses) */
    const u8 *bgVram;
    const u8 *mapVram;     /* (the same) */
    u32 bgMask;
    const u8 *objVram;
    u32 objMask;
    const u8 *bgExt[4];    /* BG extended palette slots (8 KB each) or NULL */
    const u8 *objExt;      /* OBJ extended palette (8 KB) or NULL */
    BOOL isA;
    /* The picture: width pixels, the DS's x = 0 at canvas x origin (256 and
     * 0 but for the remaster's wider canvas; see NitroRender2DSplit). */
    int width, origin;
    /* The picture's lines: H, or up to HMAX (NitroRender2DSplit.height);
     * the DS's line 0 at the picture's line top (NitroRender2DSplit.top:
     * the BGs' maps, the OBJs and the windows moved down by it), and the
     * lines with the 3D (h3d: the DS's, or all of a tall field's). */
    int height, top, h3d;
    /* The lines drawn, lineLo to lineHi - 1 (all of them: lineHi < 0); the
     * others keep what the picture had (NitroPort_Render2DSplitIfChanged,
     * when only a BG's scroll changed and it shows on those lines alone). */
    int lineLo, lineHi;
    /* (and of those, when it's set, only the lines marked in it) */
    const u8 *lineMask;
    /* (a tall field, worked out each frame) a clipped BG's lines above and
     * below the DS's: its DS's first (or last) line again where that's one
     * colour across (a fade's black, Flash's dark), else nothing (a BG's
     * map past the DS's lines is never shown: the field's text BG had
     * leftover tiles there) */
    u8 tallEdge[4][2];
    /* (a tall field, worked out each frame: DecideTallWindows) the game's
     * windows on a BG in the DS's lower half go to the picture's bottom,
     * those in its upper half to its top (a text box at the screen's
     * bottom, the place name sign at its top): the line of the BG drawn on
     * each of the picture's lines (or -1: none), for the BGs with windows
     * moved (tallMoved) */
    u8 tallMoved;
    short tallSrc[4][HMAX];
    /* Wider canvas: each BG's pixels only within the DS's 256 (clip), or
     * wrapping round its map; the windows the game anchors moved to the
     * screen's edges (anchorWindows); and whether this is one of the
     * screens made of pictures (NitroPort_WidePictures: the opening, the
     * title...), where a plain edge goes on only where it's plain for a
     * band's width (PlainRun): nothing of a picture is ever stretched (an
     * oval of the opening's strip touching the edge was drawn out into a
     * line, 2026-10-14). Nothing is mirrored anywhere. */
    u8 clip[4];
    u8 anchorWindows;
    /* (a battle's start stretched over the wider screen: NitroRender2DSplit.
     * stretch) each OBJ drawn 4/5 as wide round its middle: stretched 1.5625
     * across and 1.25 down by the compositor, its own shape on the screen */
    u8 squeeze;
    /* (a BG's band the compositor's, with the BG it draws itself outside
     * the band: GpuBgOutsideBandOf, left out of the picture; else -1) */
    signed char bandBg;
    /* (gpuCircleOn 3) the BG shown in the band (0-3; -1 none, or no such
     * band): sprites behind it left out too (GpuObjsOf's bandBg) */
    signed char rowsBg;
    /* (NitroRender2DSplit.gpuCircle) the windows left out: the picture as
     * inside the circle everywhere (what shows there, insideWindow) */
    u8 noWindows, insideWindow;
    const State2D *taken;  /* (drawn from the display state taken: its windows) */
    u8 pictures;
    /* (wider canvas, worked out each frame) a BG's hand-drawn picture
     * (nitro_port_wideart.h): its pixels, how far the BG has scrolled
     * since it was made, and whether it's the whole picture (else the
     * bands beside the DS's only). */
    const u16 *art[4];
    const u8 *artRows[4];  /* (its rows with anything: NitroPort_WideArtRows; NULL, not known) */
    short artDx[4], artDy[4];
    short artH[4], artV[4];  /* (a text BG's) the scroll its picture was made at */
    u8 artFull[4];
    u8 artBands[4];        /* its bands drawn (else nothing there: the layer is elsewhere) */
    /* (a picture of the bands only of a strip that scrolls round: _loop)
     * where its bands, moved with the layer, bring in its middle, the
     * BG's own pixels go on (they're what the middle was) */
    u8 artLoopBands[4];
    /* A whole picture of a layer that has moved away from where it was made
     * (a Pokemon sliding in): the whole layer from the picture, moved
     * (artDx, artDy: MovedOffset's, the slide made as wide as the screen);
     * artExact: moved as far as the layer (else further), so past the
     * picture's edges the BG's own pixels go on. */
    u8 artMoved[4];
    u8 artExact[4];
    /* (worked out each frame, DecideSplits) a text BG that's a picture with
     * a plain middle and decorated sides: its halves go to the screen's
     * edges, the middle widened with its plain colour. */
    u8 split[4];
    /* (worked out each frame, DecideBandFills: the UI's screens) what goes
     * beside the DS's picture on each line of a text BG, left and right:
     * colour | OPAQUE, or 0 nothing. bandFills[bg]: worked out (else the
     * edges are looked at line by line, as before). */
    u8 bandFills[4];
    u16 bandFill[4][2][HMAX];
    /* (worked out each frame) the windows moved to the screen's edges, on
     * the DS's screen (pixels), and how far: the game's sprites over them
     * go with them (a menu's icons). */
    struct { short x0, y0, x1, y1, shift, stretch, dy; } objMove[OBJ_MOVES_MAX];
    int nObjMove;
    /* (a weather's sprites: NitroRender2DSplit.gpuObjs 2) None go with the
     * windows: the rain's drops aren't a menu's (the place name sign's
     * window moved to the canvas's top, the drops over it went too). */
    u8 objsStay;
    /* (wider canvas, the game's: NitroPort_WideSplitScreen,
     * NitroPort_WideScreenParts) a screen laid out anew in parts: the BGs'
     * MOVE and FILL parts (the splits made into parts first), the BGs they
     * are of (a bit each), those the game moves (they show their own
     * pixels, not a hand-drawn picture), whether sprites are moved (they
     * show themselves, not their pictures), and how far the 3D moves. */
    NitroWidePart parts[NITRO_WIDE_MAX_PARTS + 3 * NITRO_WIDE_MAX_SPLITS];
    int nParts;
    u8 partBgs, movedBgs, objsMoved;
    u8 noArtBgs;           /* (NITRO_WIDE_NO_ART) BGs shown without a hand-drawn picture */
    short shift3d;
    /* (NITRO_WIDE_PICTURE parts) the pictures drawn with the BGs: their
     * pixels, size, top-left on the canvas, turn (cos, sin: 16.16), the
     * canvas rectangle they may cover, and the BG; the BGs that have one. */
    struct {
        const u16 *px;
        short w, h, x, y, x0, y0, x1, y1;
        s32 c, s;
        u8 bg, id;
        short angle;
    } pics[WIDE_PICS_MAX];
    int nPics;
    u8 picBgs;
    /* The palettes as pixels (colour | OPAQUE), 0 for the transparent
     * colour: index 0 of each 16 colours (4 bits per pixel), or of all 256
     * (8 bits per pixel). */
    u16 bgPal4[256];
    /* (NITRO_WIDE_CLEAR parts) the BGs (a bit each) with colours shown
     * clear, which (per palette, a bit each index), and their palettes so */
    u8 clearBgs;
    u16 clearMask[16];
    u16 bgPal4Clear[256];
    u16 bgPal8[256];
    u16 objPal4[256];
    u16 objPal8[256];
} Engine;

static void ShiftDown(const struct Engine *e, u8 *regs);
static void Fill(u16 *out, u16 color, int n);
/* (debug A/B: 0, the shortcuts of 2026-12-14 off: the lines' backdrop and
 * alphas worked out pixel by pixel, the wide canvas copied whole) */
volatile int NitroPort_Render2DFast = 1;

/* The windows moved or widened on a BG (NitroPort_WideWindows): as they
 * were when the display state was taken, when drawn from that (as the
 * VRAM's tiles were then too), else as they are. How many. */
static int EngineWindows(const Engine *e, int bg, NitroWideWindow *out)
{
    if (e->taken != NULL) {
        memcpy(out, e->taken->wins[bg], (size_t)e->taken->nwins[bg] * sizeof(*out));
        return e->taken->nwins[bg];
    }
    return NitroPort_WideWindows(e->isA ? 0 : 1, bg, out, NITRO_WIDE_MAX_WINDOWS);
}

/* The OBJ layer's pixels on the current line. */
typedef struct ObjLine {
    u8 prios;              /* bit p: some pixel has priority p */
    short x0, x1;          /* where the line's OBJs are */
    u16 color[WMAX];       /* colour | OPAQUE, or 0 */
    u8 prio[WMAX];
    u8 alpha[WMAX];        /* bitmap OBJ alpha 1-16 (16 = opaque) */
    u8 semi[WMAX];         /* semi-transparent: blends with what's below */
    u8 mosaic[WMAX];       /* its own mosaic flag (the MOSAIC register's OBJ size) */
    u8 window[WMAX];       /* inside the OBJ window */
} ObjLine;

static void FindExtPalettes(Engine *e)
{
    int bank, i;

    for (i = 0; i < 4; i++) {
        e->bgExt[i] = NULL;
    }
    e->objExt = NULL;

    for (bank = 0; bank < 9; bank++) {
        u8 cnt = BankCnt(e->ioAll, bank);
        int mst = cnt & 7;
        int ofs = (cnt >> 3) & 3;
        const u8 *lcdc = NitroPort_LcdcVram + sBankLcdc[bank];

        if (!(cnt & 0x80)) {
            continue;
        }
        if (e->isA) {
            if (mst == 4 && bank == 4) {                    /* E: slots 0-3 */
                for (i = 0; i < 4; i++) {
                    e->bgExt[i] = lcdc + i * 0x2000;
                }
            } else if (mst == 4 && (bank == 5 || bank == 6)) {   /* F/G: 2 slots */
                int first = (ofs & 1) * 2;

                e->bgExt[first] = lcdc;
                e->bgExt[first + 1] = lcdc + 0x2000;
            } else if (mst == 5 && (bank == 5 || bank == 6)) {   /* F/G: OBJ */
                e->objExt = lcdc;
            }
        } else {
            if (mst == 2 && bank == 7) {                    /* H: slots 0-3 */
                for (i = 0; i < 4; i++) {
                    e->bgExt[i] = lcdc + i * 0x2000;
                }
            } else if (mst == 3 && bank == 8) {             /* I: OBJ */
                e->objExt = lcdc;
            }
        }
    }
}

static inline u16 PlttColor(const u8 *pltt, u32 index)
{
    return Rd16(pltt, index * 2) & 0x7FFF;
}

static void MakePalettes(Engine *e)
{
    u32 i;

    for (i = 0; i < 256; i++) {
        u16 bg = PlttColor(e->bgPltt, i) | OPAQUE;
        u16 obj = PlttColor(e->objPltt, i) | OPAQUE;

        e->bgPal4[i] = (i & 15) ? bg : 0;
        e->bgPal8[i] = i ? bg : 0;
        e->objPal4[i] = (i & 15) ? obj : 0;
        e->objPal8[i] = i ? obj : 0;
    }
    if (e->clearBgs) {
        for (i = 0; i < 256; i++) {
            e->bgPal4Clear[i] = ((e->clearMask[i >> 4] >> (i & 15)) & 1) ? 0 : e->bgPal4[i];
        }
    }
}

/* A 16-colour BG's palettes (NITRO_WIDE_CLEAR: some colours clear). */
static inline const u16 *BgPal4(const Engine *e, int bg)
{
    return ((e->clearBgs >> bg) & 1) ? e->bgPal4Clear : e->bgPal4;
}

/* ----------------------------------------------------------------- BGs */

enum { BG_NONE, BG_TEXT, BG_AFFINE, BG_EXTENDED, BG_3D, BG_LARGE };

static int BgKind(const Engine *e, int bg, u32 dispcnt)
{
    int mode = dispcnt & 7;

    if (bg == 0 && e->isA && (dispcnt & 8)) {
        return BG_3D;
    }
    switch (mode) {
    case 0:
        return BG_TEXT;
    case 1:
        return bg < 3 ? BG_TEXT : BG_AFFINE;
    case 2:
        return bg < 2 ? BG_TEXT : BG_AFFINE;
    case 3:
        return bg < 3 ? BG_TEXT : BG_EXTENDED;
    case 4:
        return bg < 2 ? BG_TEXT : (bg == 2 ? BG_AFFINE : BG_EXTENDED);
    case 5:
        return bg < 2 ? BG_TEXT : BG_EXTENDED;
    case 6:
        return bg == 2 && e->isA ? BG_LARGE : BG_NONE;
    default:
        return BG_NONE;
    }
}

static u32 CharBase(const Engine *e, u16 bgcnt, u32 dispcnt)
{
    u32 base = ((bgcnt >> 2) & 0xF) * 0x4000;

    if (e->isA) {
        base += ((dispcnt >> 24) & 7) * 0x10000;
    }
    return base;
}

static u32 ScreenBase(const Engine *e, u16 bgcnt, u32 dispcnt)
{
    u32 base = ((bgcnt >> 8) & 0x1F) * 0x800;

    if (e->isA) {
        base += ((dispcnt >> 27) & 7) * 0x10000;
    }
    return base;
}

/* (the remaster's compositor: NitroRender2DSplit.gpuBgs) Of the BGs it
 * asks for (a bit each), the one it can draw itself now, as the DS would:
 * engine A's text BG, 256 x 256, no mosaic, not 8 bits a pixel with the
 * extended palettes; in front of the 3D with nothing between the two (no
 * BG, no OBJ) and BLDCNT's alpha blending it, alone, onto the 3D (the
 * field's weather: the clouds' shadows, fog, sand); no windows and no
 * H-blank effect. Else -1. From the registers and OAM given (the state
 * taken, or the live one). */
static int GpuBgOf(const u8 *io, const u8 *oam, int lines, int wanted)
{
    u32 dispcnt = Rd32(io, 0);
    u16 bldcnt = Rd16(io, 0x50);
    int bg, k, i, key, key3d, mode = dispcnt & 7;

    if (wanted == 0 || lines || (dispcnt & 0xE000) || (dispcnt & 0x108) != 0x108 || ((dispcnt >> 16) & 3) != 1) {
        return -1;
    }
    for (bg = 1; bg < 4 && !((wanted >> bg) & 1); bg++) {
    }
    if (bg > 3 || !(dispcnt & (0x100u << bg))) {
        return -1;
    }
    {
        u16 bgcnt = Rd16(io, 8 + bg * 2);
        /* (a text BG in this mode: BgKind's) */
        int text = mode == 0 || (mode == 1 && bg < 3) || (mode == 2 && bg < 2) || (mode == 3 && bg < 3) ||
                   (mode >= 4 && mode <= 5 && bg < 2);

        if (!text || (bgcnt & 0x40) || (bgcnt >> 14) != 0 || ((bgcnt & 0x80) && (dispcnt & 0x40000000u))) {
            return -1;
        }
        key = (bgcnt & 3) * 4 + bg;
    }
    key3d = (Rd16(io, 8) & 3) * 4;
    /* alpha blending, this BG the only first target, the 3D a second one */
    if (((bldcnt >> 6) & 3) != 1 || (bldcnt & 0x3F) != (1u << bg) || !(bldcnt & 0x100)) {
        return -1;
    }
    if (key >= key3d) {
        return -1;   /* (behind the 3D) */
    }
    for (k = 1; k < 4; k++) {
        int kk;

        if (k == bg || !(dispcnt & (0x100u << k))) {
            continue;
        }
        kk = (Rd16(io, 8 + k * 2) & 3) * 4 + k;
        if (kk > key && kk < key3d) {
            return -1;   /* (a BG between it and the 3D) */
        }
    }
    if (dispcnt & 0x1000) {
        int prioBg = key / 4, prio3d = key3d / 4;

        for (i = 0; i < 128; i++) {
            u16 a0 = Rd16(oam, (u32)i * 8), a2 = Rd16(oam, (u32)i * 8 + 4);
            int prio = (a2 >> 10) & 3;

            if (!(a0 & 0x100) && (a0 & 0x200)) {
                continue;   /* (hidden) */
            }
            if (((a0 >> 10) & 3) == 2) {
                continue;   /* (a window OBJ: no windows anyway) */
            }
            /* (an OBJ is in front of the BGs of its priority or lower) */
            if (prio > prioBg && prio <= prio3d) {
                return -1;   /* (an OBJ between it and the 3D) */
            }
            /* (a semi-transparent or bitmap OBJ in front of it: the DS
             * blends it with what's under it, this BG; left out, it would
             * be blended with the 3D instead) */
            if (prio <= prioBg && ((a0 >> 10) & 3) != 0) {
                return -1;
            }
        }
    }
    return bg;
}

/* (GpuBgOf, with a band's window) The BG the compositor would draw itself
 * (wanted) when a band of lines' window hides it there only, the HM
 * cut-in's in Eterna Forest, its fog in front of the 3D: window 0 alone
 * (its columns as GpuBgRowsOf has them), the BG outside it with the colour
 * effect, not inside. Else -1. The band must then be the compositor's too
 * (GpuBgRowsOf with this BG skipped), its lines filled over the BG: inside
 * them the DS shows the band's BG alone. As the band was drawn in the
 * picture, every step of its opening and closing and every move of the fog
 * drew the picture whole, 30 a second at most, the fog drawn there in whole
 * pixels (2026-11-03). */
static int GpuBgOutsideBandOf(const u8 *io, const u8 *oam, int lines, int wanted)
{
    u8 noWindows[0x60];
    u32 dispcnt = Rd32(io, 0);
    u8 in = Rd16(io, 0x48) & 0x3F, out = Rd16(io, 0x4A) & 0x3F;
    int bg;

    if (wanted == 0 || (dispcnt & 0xE000) != 0x2000) {
        return -1;
    }
    memcpy(noWindows, io, sizeof(noWindows));
    /* (DISPCNT's windows off, and of its layers those shown outside the
     * band only: GpuBgOf's tests as outside it. The band's BG, inside it
     * only, may be between this one and the 3D: they never show together) */
    noWindows[1] &= (u8)(out & 0x1F);
    bg = GpuBgOf(noWindows, oam, lines, wanted);
    if (bg < 0 || !(out & (1u << bg)) || !(out & 0x20) || (in & (1u << bg))) {
        return -1;
    }
    return bg;
}

/* (GpuBgOf) The same with window 0 alone on but showing nothing, its
 * lines or columns none (the HM cut-in's first frame with it: lines 192 to
 * 192, the message box still on): everything as outside it, everywhere. */
static int GpuBgEmptyWindowOf(const u8 *io, const u8 *oam, int lines, int wanted)
{
    u16 winh = Rd16(io, 0x40), winv = Rd16(io, 0x44);

    if ((winv >> 8) < (winv & 0xFF) && (winh >> 8) < (winh & 0xFF)) {
        return -1;   /* (some of it shows; or it wraps round) */
    }
    return GpuBgOutsideBandOf(io, oam, lines, wanted);
}

/* (GpuSignOf) The rows of tiles of a 256 x 256 text BG of engine A's map
 * with anything shown in them (a tile with a pixel not 0): a bit each, row
 * 0 the lowest. vram: its maps and tiles. */
static u32 BgTextRowsShown(const u8 *io, const u8 *vram, int bg)
{
    u32 dispcnt = Rd32(io, 0);
    u16 bgcnt = Rd16(io, 8 + bg * 2);
    u32 map = ((bgcnt >> 8) & 0x1F) * 0x800 + ((dispcnt >> 27) & 7) * 0x10000;
    u32 chr = ((bgcnt >> 2) & 0xF) * 0x4000 + ((dispcnt >> 24) & 7) * 0x10000;
    u32 bytes = (bgcnt & 0x80) ? 64 : 32, rows = 0, last = 0x400, i, k;
    int lastShown = 0;

    for (i = 0; i < 1024; i++) {
        u32 tile = Rd16(vram, (map + i * 2) & 0x7FFFF) & 0x3FF;

        if (tile != last) {
            last = tile;
            lastShown = 0;
            for (k = 0; k < bytes && !lastShown; k += 4) {
                lastShown = Rd32(vram, (chr + tile * bytes + k) & 0x7FFFF) != 0;
            }
        }
        if (lastShown) {
            rows |= 1u << (i / 32);
        }
    }
    return rows;
}

/* (a tall field: DecideTallWindows) How far a window of a BG (its rows of
 * tiles wtop to wtop + wh - 1) is moved with the BG's vertical scroll vofs
 * (the register's: the DS's lines): up by top in the DS's upper half, down
 * by top in its lower half, else 0. */
static int GpuSignTallMove(int wtop, int wh, int vofs, int top)
{
    int shifted = (vofs - top) & 0x1FF;
    int y0 = ((wtop * 8 - shifted) & 0x1FF) - (((wtop * 8 - shifted) & 0x100) ? 512 : 0);
    int y1 = y0 + wh * 8;

    return y0 - top >= H / 2 ? top : y1 - top <= H / 2 ? -top : 0;
}

static int GpuSignObjShown(u16 a0, u16 a1, int top, int picH);

/* (NitroRender2DSplit.gpuSigns) The BG the compositor can draw itself over
 * the picture as a band of its lines that scrolls (the place name sign
 * sliding in and out: BG3 in front of everything, its window's 5 rows of
 * tiles, the rest of its map clear), or -1: of the BGs asked for, one in
 * front of everything (every other BG and the 3D behind it: the 3D on, no
 * sprite shown but a weather's behind it (gpuObjs 2: the rain's drops,
 * drawn under it), no windows, no H-blank effect; no colour effect with it as
 * a first target), a text BG of 256 x 256 (no mosaic, no extended
 * palettes) whose rows of tiles with anything in them are at most 7 rows
 * apart and in the map's upper half (a band at the screen's top: not a
 * text box), no other copy of them on the picture where it's scrolled now
 * (its map going round every 256 lines); on a tall field all of them in
 * the BG's one window (NitroPort_WideWindows, the wider canvas's) that the
 * picture moves up to its top, with the scroll 0 and now. Its band's top
 * line on the canvas with the scroll 0 (*y), its lines (*rows), and its
 * first row of tiles in the map (*row0). From the registers, OAM and VRAM
 * given (the state taken, or the live one) and the split's canvas. As the
 * picture is drawn without the BG, its scroll doesn't change it: nothing
 * else is drawn from it (no sprite is moved with its windows, none shown).
 * With a band of columns the compositor draws (bandShown: what it shows,
 * GpuRowsOf's; else -1; a band of lines, a building's door, not), the
 * window on, when the band shows the BG:
 * the picture is drawn with no windows then, the band drawn over the sign
 * (leaving the gate between Route 208 and Hearthome City, the sign slides
 * in as the screen's shown from one side). */
static int GpuSignOf(const NitroRender2DSplit *split, const u8 *io, const u8 *oam, int lines, const u8 *vram,
                     int bandShown, int *y, int *rows, int *row0)
{
    u32 dispcnt = Rd32(io, 0);
    u16 bldcnt = Rd16(io, 0x50);
    int mode = dispcnt & 7, effect = (bldcnt >> 6) & 3, bg, k;
    int tall = split->top > 0 && split->height > H && split->height <= HMAX && split->top + H <= split->height;
    int top = tall ? split->top : 0, picH = tall ? split->height : H;
    int anchors = split->width > W && split->width <= WMAX && split->anchorWindows;
    int objFront = 4;   /* (a weather's sprites shown: the frontmost one's priority) */

    if (split->gpuSigns == 0 || lines || split->stretch || ((dispcnt & 0xE000) && bandShown < 0) ||
        (dispcnt & 0x108) != 0x108 || ((dispcnt >> 16) & 3) != 1 || vram == NULL) {
        return -1;
    }
    if (dispcnt & 0x1000) {
        for (k = 0; k < 128; k++) {
            if (GpuSignObjShown(Rd16(oam, (u32)k * 8), Rd16(oam, (u32)k * 8 + 2), top, picH)) {
                /* (a sprite shown; a weather's behind the sign are drawn
                 * under it, by the compositor or in the picture: the rain's
                 * drops came and went as the sign slid in, the sign drawn
                 * in the picture in one frame and by the compositor in the
                 * next, 2026-11-05) */
                if (split->gpuObjs != 2) {
                    return -1;
                }
                if ((int)((Rd16(oam, (u32)k * 8 + 4) >> 10) & 3) < objFront) {
                    objFront = (Rd16(oam, (u32)k * 8 + 4) >> 10) & 3;
                }
            }
        }
    }
    for (bg = 1; bg < 4; bg++) {
        u16 bgcnt = Rd16(io, 8 + bg * 2);
        int text = mode == 0 || (mode == 1 && bg < 3) || (mode == 2 && bg < 2) || (mode == 3 && bg < 3) ||
                   (mode >= 4 && mode <= 5 && bg < 2);
        int key = (bgcnt & 3) * 4 + bg, front = 1, t0, t1, v, c;
        u32 shown;

        if (!((split->gpuSigns >> bg) & 1) || !(dispcnt & (0x100u << bg)) ||
            ((dispcnt & 0xE000) && !((bandShown >> bg) & 1))) {
            continue;
        }
        if (!text || (bgcnt & 0x40) || (bgcnt >> 14) != 0 || ((bgcnt & 0x80) && (dispcnt & 0x40000000u))) {
            continue;
        }
        if (effect != 0 && (bldcnt & (1u << bg))) {
            continue;   /* (a colour effect on it) */
        }
        if (objFront <= (bgcnt & 3)) {
            continue;   /* (a weather's sprite in front of it) */
        }
        for (k = 0; k < 4; k++) {
            if (k != bg && (dispcnt & (0x100u << k)) && (Rd16(io, 8 + k * 2) & 3) * 4 + k < key) {
                front = 0;   /* (a BG, or the 3D, in front of it) */
            }
        }
        if (!front) {
            continue;
        }
        shown = BgTextRowsShown(io, vram, bg);
        if (shown == 0) {
            continue;
        }
        t0 = __builtin_ctz(shown);
        t1 = 32 - __builtin_clz(shown);
        if ((t1 - t0) * 8 > NITRO_SIGN_MAX_ROWS || t1 * 8 > H / 2) {
            continue;
        }
        /* (its other copies, a map's height up and down: off the picture) */
        v = (Rd16(io, 0x12 + bg * 4) & 0xFF);
        v = v >= 128 ? v - 256 : v;
        for (c = -256; c <= 256; c += 512) {
            int lo = t0 * 8 - v + top + c, hi = t1 * 8 - v + top + c;

            if (hi > 0 && lo < picH) {
                break;
            }
        }
        if (c <= 256) {
            continue;
        }
        *y = t0 * 8 + top;
        *rows = (t1 - t0) * 8;
        *row0 = t0;
        if (tall) {
            NitroWideWindow wins[NITRO_WIDE_MAX_WINDOWS];
            int n = 0, dy;

            if (anchors) {
                if (split->snapshot) {
                    n = sState[0].nwins[bg];
                    memcpy(wins, sState[0].wins[bg], (size_t)n * sizeof(wins[0]));
                } else {
                    n = NitroPort_WideWindows(0, bg, wins, NITRO_WIDE_MAX_WINDOWS);
                }
            }
            if (n != 1 || t0 < wins[0].top || t1 > wins[0].top + wins[0].height) {
                continue;
            }
            dy = GpuSignTallMove(wins[0].top, wins[0].height, 0, top);
            if (dy != -top || dy != GpuSignTallMove(wins[0].top, wins[0].height, Rd16(io, 0x12 + bg * 4) & 0x1FF, top)) {
                continue;
            }
            *y += dy;
        }
        return bg;
    }
    return -1;
}

/* (GpuSignOf) The BG engine A's last picture left out so, or -1: only then
 * is its vertical scroll not a change (NitroPort_Render2DSplitIfChanged). */
static int sSignDrawn = -1;

/* (GpuSignOf) What a band of a BG shows (its rows of tiles row0 to row0 +
 * rows / 8 - 1: their map entries and their tiles' pixels), hashed: the
 * sign as a picture has it, or another (a new place's name; cleared, as
 * the game takes it away). vram: its maps and tiles. */
static u32 SignContentOf(const u8 *io, const u8 *vram, int bg, int row0, int rows)
{
    u32 dispcnt = Rd32(io, 0);
    u16 bgcnt = Rd16(io, 8 + bg * 2);
    u32 map = ((bgcnt >> 8) & 0x1F) * 0x800 + ((dispcnt >> 27) & 7) * 0x10000;
    u32 chr = ((bgcnt >> 2) & 0xF) * 0x4000 + ((dispcnt >> 24) & 7) * 0x10000;
    u32 bytes = (bgcnt & 0x80) ? 64 : 32, h = 2166136261u ^ (u32)bgcnt, last = 0x400, i, k;

    for (i = (u32)row0 * 32; i < (u32)(row0 + rows / 8) * 32 && i < 1024; i++) {
        u32 entry = Rd16(vram, (map + i * 2) & 0x7FFFF), tile = entry & 0x3FF;

        h = (h ^ entry) * 16777619u;
        if (tile != last) {
            last = tile;
            for (k = 0; k < bytes; k += 4) {
                h = (h ^ Rd32(vram, (chr + tile * bytes + k) & 0x7FFFF)) * 16777619u;
            }
        }
    }
    return h == 0 ? 1 : h;
}

/* (NitroPort_Render2DSignNow) The canvas of the last picture asked to leave
 * a sign out (its gpuSigns, width, origin, anchorWindows, top, height,
 * stretch), for working it out on the live state; valid once one was. */
static struct {
    volatile int lock, valid;
    NitroRender2DSplit layout;
} sSignCanvas;

static int GpuRowsOf(const u8 *io, const u8 (*lines)[NITRO_LINE_REGS], const WindowCircle *circles, int *top,
                     int *bottom, int *left, int *right, u8 *shown);

int NitroPort_Render2DSignNow(uint32_t *content)
{
    NitroRender2DSplit layout;
    int bg, y, rows, row0;

    *content = 0;
    while (__atomic_test_and_set(&sSignCanvas.lock, __ATOMIC_ACQUIRE)) {
    }
    layout = sSignCanvas.layout;
    bg = sSignCanvas.valid;
    __atomic_clear(&sSignCanvas.lock, __ATOMIC_RELEASE);
    if (!bg) {
        return -1;
    }
    {
        /* (a band of columns the compositor draws, the gate's wipe: what
         * it shows; not a band of lines, a building's door) */
        int t, b, l, r;
        u8 shown;
        int band = (Rd32(NitroPort_IoReg, 0) & 0xE000) && !NitroPort_LineRegs.active &&
                           GpuRowsOf(NitroPort_IoReg, NULL, sCircles[0], &t, &b, &l, &r, &shown) >= 0 &&
                           (l != 0 || r != W)
                       ? shown
                       : -1;

        bg = GpuSignOf(&layout, NitroPort_IoReg, NitroPort_Oam, NitroPort_LineRegs.active, NitroPort_BgVram, band, &y,
                       &rows, &row0);
    }
    if (bg >= 0) {
        *content = SignContentOf(NitroPort_IoReg, NitroPort_BgVram, bg, row0, rows);
    }
    return bg;
}

/* The extended palette slot a BG uses: its own number, or BG0/BG1 can
 * take slot 2/3 (BGxCNT bit 13). */
static const u8 *BgExtSlot(const Engine *e, int bg, u16 bgcnt)
{
    int slot = bg;

    if (bg < 2 && (bgcnt & 0x2000)) {
        slot += 2;
    }
    return e->bgExt[slot];
}

/* ---------------------------------------------------------- the line */

/*
 * Where a layer's pixels go. Two ways:
 *   - T_PLAIN: every pixel is written (colour | OPAQUE, or 0), to a line of
 *     the layer's own;
 *   - otherwise into the screen's line, front layer first: a pixel only
 *     goes where no layer in front has put one (and with T_WINDOW only where
 *     the windows show the layer; with T_LAYER, which layer it was is noted
 *     for the colour effects).
 */
enum { T_PLAIN = 1, T_WINDOW = 2, T_LAYER = 4, T_SECOND = 8 };

typedef struct Target {
    u16 *row;
    u8 *layerOf;           /* T_LAYER */
    const u8 *enable;      /* T_WINDOW: the layers each pixel shows */
    u8 layer;
    u8 bit;                /* 1 << layer */
    int filled;            /* pixels of the line that have their layer */
    /* T_SECOND: each pixel's layer behind its front one (the first drawn
     * there after it, as the windows let it), for alpha blending: colour
     * | OPAQUE, or 0 for the backdrop; and how many pixels have one */
    u16 *second;
    u8 *secondLayer;
    int secondFilled;
} Target;

/* One pixel into the line. A macro over the drawing function's own copies
 * of the target (row, enable, layerOf, layer, bit, filled), which the
 * compiler can keep in registers: through the Target it would have to
 * reload them after every pixel written. */
#define PUT(x_, c_, flags_)                                                  \
    do {                                                                     \
        int px_ = (x_);                                                      \
        u16 pc_ = (c_);                                                      \
                                                                             \
        if ((flags_) & T_PLAIN) {                                            \
            row[px_] = pc_;                                                  \
        } else if (pc_ && !(row[px_] & OPAQUE) &&                            \
                   (!((flags_) & T_WINDOW) || (enable[px_] & bit))) {        \
            row[px_] = pc_;                                                  \
            if ((flags_) & T_LAYER) {                                        \
                layerOf[px_] = layer;                                        \
            }                                                                \
            filled++;                                                        \
        } else if (((flags_) & T_SECOND) && pc_ && !(second[px_] & OPAQUE) && \
                   (!((flags_) & T_WINDOW) || (enable[px_] & bit))) {        \
            second[px_] = pc_;                                               \
            secondLayer[px_] = layer;                                        \
            secondFilled++;                                                  \
        }                                                                    \
    } while (0)

/* Whether PUT would leave pixel x as it is whatever the colour: a layer in
 * front has it, or the window hides this layer there (not for a layer's
 * own line, T_PLAIN). A pixel worked out per pixel (a hand-drawn picture's)
 * isn't worked out then: on the opening's strips, two of three BGs' picture
 * pixels were behind another's (2026-10-21). */
#define COVERED(x_, flags_)                                                  \
    (!((flags_) & T_PLAIN) &&                                                \
     ((row[(x_)] & OPAQUE) || (((flags_) & T_WINDOW) && !(enable[(x_)] & bit))))

#define TARGET_LOCALS(t)                                                     \
    u16 *row = (t)->row;                                                     \
    u8 *layerOf = (t)->layerOf;                                              \
    const u8 *enable = (t)->enable;                                          \
    u8 layer = (t)->layer;                                                   \
    u8 bit = (t)->bit;                                                       \
    u16 *second = (t)->second;                                               \
    u8 *secondLayer = (t)->secondLayer;                                      \
    int secondFilled = (t)->secondFilled;                                    \
    int filled = (t)->filled

/* A run of a BG's line on the canvas: x0..x1, showing map x = x + off
 * (wrapping round the map). */
typedef struct Segment {
    short x0, x1, off;
    short fixed;   /* >= 0: every pixel of the run is the map's pixel at x = fixed */
    u16 color;     /* (SEG_COLOR) */
} Segment;
#define SEG_COLOR (-7)     /* every pixel this colour (Segment.color) */
#define SEG_ART (-3)       /* the BG's hand-drawn picture (Engine.art), in the bands */
#define SEG_ART_MID (-4)   /* the same over the DS's part: the picture where it has it, else the BG's own */
#define SEG_CLEAR (-5)     /* nothing */
#define SEG_ART_MOVED (-6) /* the whole layer from its picture, moved (Engine.artMoved) */
#define MAX_SEGMENTS 24

static const int sTextSizes[4][2] = { { 256, 256 }, { 512, 256 }, { 256, 512 }, { 512, 512 } };

/* One pixel of a text BG's map (map x, map row ty): colour | OPAQUE, or 0. */
static u16 TextBgPixel(const Engine *e, int bg, u16 bgcnt, u32 dispcnt, int mapx, int ty)
{
    int mapW = sTextSizes[bgcnt >> 14][0];
    const u8 *vram = e->bgVram;
    u32 mask = e->bgMask;
    u32 screenBase = ScreenBase(e, bgcnt, dispcnt);
    u32 charBase = CharBase(e, bgcnt, dispcnt);
    int tx = mapx & (mapW - 1);
    u32 rowAddr = screenBase + (u32)((ty >> 8) * (mapW >> 8)) * 0x800 + (u32)((ty & 255) >> 3) * 64;
    u32 entry = Rd16(e->mapVram, (rowAddr + (u32)(tx >> 8) * 0x800 + (u32)((tx & 255) >> 3) * 2) & mask);
    u32 tile = entry & 0x3FF;
    int py = (entry & 0x800) ? 7 - (ty & 7) : (ty & 7);
    int px = (entry & 0x400) ? 7 - (tx & 7) : (tx & 7);

    if (bgcnt & 0x80) {
        u32 index = vram[(charBase + tile * 64 + (u32)py * 8 + (u32)px) & mask];
        const u8 *ext = (dispcnt & 0x40000000) ? BgExtSlot(e, bg, bgcnt) : NULL;

        if (ext != NULL) {
            return index ? (u16)(PlttColor(ext + ((entry >> 12) << 9), index) | OPAQUE) : 0;
        }
        return e->bgPal8[index];
    } else {
        u8 pair = vram[(charBase + tile * 32 + (u32)py * 4 + (u32)(px >> 1)) & mask];

        return BgPal4(e, bg)[((entry >> 12) << 4) | ((px & 1) ? (pair >> 4) : (pair & 15))];
    }
}

/* (TextBgSegments) How many of a widened text box's last columns a line
 * with nothing on it there is one colour in; and how many lines up or down
 * from a line of text that reaches its last column one is looked for. */
#define WIDEN_PLAIN_LOOK 24
#define WIDEN_PLAIN_ROWS 16

/* (TextBgSegments) Whether a text BG's line (map row ty) is one colour
 * from map column x to WIDEN_PLAIN_LOOK columns left of it. */
static BOOL WidenLinePlain(const Engine *e, int bg, u16 bgcnt, u32 dispcnt, int x, int ty, int mapW)
{
    u16 c = TextBgPixel(e, bg, bgcnt, dispcnt, x & (mapW - 1), ty);
    int k;

    for (k = 1; k < WIDEN_PLAIN_LOOK; k++) {
        if (TextBgPixel(e, bg, bgcnt, dispcnt, (x - k) & (mapW - 1), ty) != c) {
            return FALSE;
        }
    }
    return TRUE;
}

/* A pixel of a run of a BG's line as the run draws it (not a hand-drawn
 * picture's): the map's, its colour, or nothing. */
static u16 SegmentPixel(const Engine *e, int bg, u16 bgcnt, u32 dispcnt, const Segment *s, int x, int ty, int mapW)
{
    if (s->fixed >= 0) {
        return TextBgPixel(e, bg, bgcnt, dispcnt, s->fixed, ty);
    }
    if (s->fixed == -1) {
        return TextBgPixel(e, bg, bgcnt, dispcnt, (x + s->off) & (mapW - 1), ty);
    }
    return s->fixed == SEG_COLOR ? s->color : 0;
}

static int TextBgSegments(const Engine *e, int bg, u16 bgcnt, u32 dispcnt, int y, int ty, int hofs, int mapW,
                          Segment *segs, int ownOnly);

/* A text BG's own runs on one row of the canvas, without its hand-drawn
 * picture (TextBgSegments, ownOnly), kept from one pixel to the next:
 * y < 0 till a row's are worked out. */
typedef struct OwnRow {
    Segment segs[MAX_SEGMENTS];
    int n, y;
} OwnRow;
static inline void OwnRowStart(OwnRow *own)
{
    own->n = 0;
    own->y = -1;
}

/* A text BG's own pixel at canvas x, y (any: past the canvas too), the BG
 * drawn as it is, without its hand-drawn picture, at the scroll hofs,
 * vofs: its runs' on the canvas (TextBgSegments, ownOnly: the windows
 * moved and the parts as the port lays it out, the map going on past the
 * DS's edges; where a window was, nothing), the map's on the rows past
 * the canvas. The same as a capture's bg<N>_map.png. */
static u16 OwnTextPixel(const Engine *e, int bg, u16 bgcnt, u32 dispcnt, int hofs, int vofs, int mapW, int mapH,
                        int x, int y, OwnRow *own)
{
    int ty = (y + vofs) & (mapH - 1), k;

    if (y < 0 || y >= H) {
        return TextBgPixel(e, bg, bgcnt, dispcnt, (x - e->origin + hofs) & (mapW - 1), ty);
    }
    if (own->y != y) {
        own->n = TextBgSegments(e, bg, bgcnt, dispcnt, y, ty, hofs, mapW, own->segs, 1);
        own->y = y;
    }
    for (k = 0; k < own->n; k++) {
        if (x >= own->segs[k].x0 && x < own->segs[k].x1) {
            return SegmentPixel(e, bg, bgcnt, dispcnt, &own->segs[k], x, ty, mapW);
        }
    }
    return 0;
}

/* A text BG's hand-drawn picture's pixel (ax, ay: on the canvas, the
 * picture's row ay): its own, or for NITRO_WIDE_ART_GAME (a picture that
 * leaves the game's art out: nitro_port_wideart.h) the BG's own pixel
 * where the picture had it, as far back as the picture moved it: the BG
 * drawn as it is, without the picture, at the scroll the picture was made
 * at (artH, artV: OwnTextPixel), so a BG scrolled or slid since shows the
 * same art (its key) there. */
static inline __attribute__((always_inline)) u16 ArtTextPixel(const Engine *e, int bg, u16 bgcnt, u32 dispcnt, int ax,
                                                              int ay, int mapW, int mapH, OwnRow *own)
{
    u16 c = e->art[bg][ay * NITRO_WIDE_ART_W + ax];

    if (!NitroPort_WideArtIsGame(c)) {
        return c;
    }
    return OwnTextPixel(e, bg, bgcnt, dispcnt, e->artH[bg], e->artV[bg], mapW, mapH,
                        ax - NitroPort_WideArtGameDx(c), ay - NitroPort_WideArtGameDy(c), own);
}

/* Whether a text BG's map has its tile at map x mapx (row ty) flipped
 * sideways: a mirror of another (the battle background's map is its
 * picture, then the same picture mirrored, for its slide-in). */
static BOOL TextBgTileMirrored(const Engine *e, u16 bgcnt, u32 dispcnt, int mapx, int ty)
{
    int mapW = sTextSizes[bgcnt >> 14][0];
    u32 screenBase = ScreenBase(e, bgcnt, dispcnt);
    int tx = mapx & (mapW - 1);
    u32 rowAddr = screenBase + (u32)((ty >> 8) * (mapW >> 8)) * 0x800 + (u32)((ty & 255) >> 3) * 64;
    u32 entry = Rd16(e->mapVram, (rowAddr + (u32)(tx >> 8) * 0x800 + (u32)((tx & 255) >> 3) * 2) & e->bgMask);

    return (entry & 0x400) != 0;
}

/* How much of a line at the DS's edge must be one colour for that colour
 * to go on beside it: a band's width (32) on the screens made of pictures,
 * where anything shorter is part of the picture (the opening strip's ovals
 * and streaks were drawn out into lines), 8 elsewhere (a window's frame, a
 * fade's black). */
static inline int PlainRun(const Engine *e)
{
    return e->pictures ? 32 : 8;
}

/* Whether the DS's pixels x0..x0+n-1 of a text BG's line (map row ty, its
 * scroll hofs) are all one opaque colour. */
static BOOL TextBgPlain(const Engine *e, int bg, u16 bgcnt, u32 dispcnt, int hofs, int ty, int x0, int n)
{
    u16 first = TextBgPixel(e, bg, bgcnt, dispcnt, x0 + hofs, ty);
    int i;

    if (!(first & OPAQUE)) {
        return FALSE;
    }
    for (i = 1; i < n; i++) {
        if (TextBgPixel(e, bg, bgcnt, dispcnt, x0 + i + hofs, ty) != first) {
            return FALSE;
        }
    }
    return TRUE;
}

/* (wider canvas) Which text BGs are pictures to split (Engine.split): a
 * plain middle (the DS's x 96-159) on every line, and sides that aren't
 * plain on a quarter of them or more, the intro's bars, say. */
static void DecideSplits(Engine *e, const int *kind, const u16 *bgcnt, u32 dispcnt)
{
    int bg;

    for (bg = 0; bg < 4; bg++) {
        int y, lines = 0, decorated = 0, mapH, hofs, vofs;

        e->split[bg] = 0;
        if (kind[bg] != BG_TEXT || !e->clip[bg] || ((e->partBgs >> bg) & 1)) {
            continue;
        }
        mapH = sTextSizes[bgcnt[bg] >> 14][1];
        hofs = Rd16(e->io, 0x10 + bg * 4) & 0x1FF;
        vofs = Rd16(e->io, 0x12 + bg * 4) & 0x1FF;
        for (y = 4; y < H; y += 8) {
            int ty = (y + vofs) & (mapH - 1);

            if (!TextBgPlain(e, bg, bgcnt[bg], dispcnt, hofs, ty, 96, 64)) {
                break;
            }
            lines++;
            if (!TextBgPlain(e, bg, bgcnt[bg], dispcnt, hofs, ty, 0, 8) ||
                !TextBgPlain(e, bg, bgcnt[bg], dispcnt, hofs, ty, 248, 8)) {
                decorated++;
            }
        }
        e->split[bg] = lines == H / 8 && decorated * 4 >= lines;
    }
}

/* (wider canvas, each frame) Engine.bandFill: on each line of a text BG,
 * beside the DS's picture, the colour of its edge where that's plain
 * (PlainRun); and on the UI's screens, on lines where the BG has something
 * at its edge that isn't plain (a menu's panel reaching it), the plain
 * lines next to them carried on through them: the pattern of those just
 * above (or below), every 1 to 8 lines (a background's stripes go on
 * behind the panel). Beside a party list's panels and a
 * summary's boxes, the bands were black (nothing there: the backdrop),
 * 2026-10-15. */
static void DecideBandFills(Engine *e, const int *kind, const u16 *bgcnt, u32 dispcnt)
{
    int bg, side;

    for (bg = 0; bg < 4; bg++) {
        int mapH, hofs, vofs, y, run = PlainRun(e);
        u16 own[2][HMAX];
        u8 edge[2][HMAX];   /* the BG has something at its edge, not plain */

        e->bandFills[bg] = 0;
        if (e->width <= W || kind[bg] != BG_TEXT || !e->clip[bg] || e->art[bg] != NULL || e->split[bg] ||
            ((e->partBgs >> bg) & 1)) {
            continue;
        }
        mapH = sTextSizes[bgcnt[bg] >> 14][1];
        hofs = Rd16(e->io, 0x10 + bg * 4) & 0x1FF;
        vofs = Rd16(e->io, 0x12 + bg * 4) & 0x1FF;
        e->bandFills[bg] = 1;
        for (side = 0; side < 2; side++) {
            int x0 = side ? W - run : 0;

            for (y = 0; y < e->height; y++) {
                int ty = (y + vofs) & (mapH - 1);

                own[side][y] = TextBgPlain(e, bg, bgcnt[bg], dispcnt, hofs, ty, x0, run)
                                   ? TextBgPixel(e, bg, bgcnt[bg], dispcnt, x0 + hofs + (side ? run - 1 : 0), ty)
                                   : 0;
                edge[side][y] = !own[side][y] &&
                                (TextBgPixel(e, bg, bgcnt[bg], dispcnt, (side ? W - 1 : 0) + hofs, ty) & OPAQUE);
                e->bandFill[bg][side][y] = own[side][y];
            }
        }
        if (e->pictures) {
            continue;   /* (the pictures' screens: plain edges only) */
        }
        for (side = 0; side < 2; side++) {
            y = 0;
            while (y < e->height) {
                int a, b, k, p, up, down, src, dir, len;

                if (!edge[side][y]) {
                    y++;
                    continue;
                }
                /* a run of such lines, a .. b - 1 */
                for (a = y, b = y; b < e->height && edge[side][b]; b++) {
                }
                y = b;
                /* the plain lines next to it, above and below (as many as
                 * there are in a row, 16 at most) */
                for (up = 0; up < 16 && a - 1 - up >= 0 && own[side][a - 1 - up]; up++) {
                }
                for (down = 0; down < 16 && b + down < e->height && own[side][b + down]; down++) {
                }
                /* carried on from above (from below if there are fewer
                 * than two plain lines above): the pattern of the plain
                 * lines next to the run (every 1 to 8 lines: the shortest
                 * that repeats over the nearest twice its length, 4 lines
                 * at least), repeated through the run */
                if (up == 0 && down == 0) {
                    continue;
                }
                dir = up >= 2 || down == 0 ? -1 : 1;
                len = dir < 0 ? up : down;
                src = dir < 0 ? a - 1 : b;   /* the plain line next to the run */
                for (p = 1; p < 8 && p < len; p++) {
                    int ok = 1, span = 2 * p > 4 ? 2 * p : 4;

                    if (span > len) {
                        span = len;
                    }
                    for (k = 0; k + p < span && ok; k++) {
                        ok = own[side][src + dir * k] == own[side][src + dir * (k + p)];
                    }
                    if (ok) {
                        break;
                    }
                }
                if (p > len) {
                    p = len;
                }
                for (k = a; k < b; k++) {
                    /* line k: as far into the run as it is, a whole number
                     * of patterns back into the plain lines */
                    int into = dir < 0 ? k - a : b - 1 - k;   /* 0: next to them */
                    int back = (into % p);

                    e->bandFill[bg][side][k] = own[side][src + dir * (p - 1 - back)];
                }
            }
        }
    }
}

/* sin(degrees) in 16.16 (without the maths library: a few terms of its
 * series, on 0-90 degrees). */
static s32 SinFx(int degrees)
{
    int d = degrees % 360, sign = 1;
    float x, x2, v;

    if (d < 0) {
        d += 360;
    }
    if (d >= 180) {
        d -= 180;
        sign = -1;
    }
    if (d > 90) {
        d = 180 - d;
    }
    x = (float)d * 0.017453292f;
    x2 = x * x;
    v = x * (1.0f - x2 / 6.0f * (1.0f - x2 / 20.0f * (1.0f - x2 / 42.0f * (1.0f - x2 / 72.0f))));
    return sign * (s32)(v * 65536.0f + 0.5f);
}

/* (wider canvas) A picture a layout draws (NITRO_WIDE_PICTURE): where, with
 * which BG, turned how far; left out if its file isn't there. */
static void SetUpPicture(Engine *e, const NitroWidePart *p)
{
    int w, h, dx, dy, bg, r;
    const u16 *px;

    if (e->nPics >= WIDE_PICS_MAX || (px = NitroPort_WideArtPicture(p->col, &w, &h, &dx, &dy)) == NULL) {
        return;
    }
    for (bg = 0; bg < 4 && !((p->bgs >> bg) & 1); bg++) {
    }
    if (bg == 4) {
        return;
    }
    e->pics[e->nPics].px = px;
    e->pics[e->nPics].w = (short)w;
    e->pics[e->nPics].h = (short)h;
    e->pics[e->nPics].x = (short)(e->origin + p->x0 + dx);   /* (moved from its place in the editor) */
    e->pics[e->nPics].y = (short)(p->top + dy);
    e->pics[e->nPics].bg = (u8)bg;
    e->pics[e->nPics].id = (u8)p->col;
    e->pics[e->nPics].angle = p->dx;
    e->pics[e->nPics].s = SinFx(p->dx);
    e->pics[e->nPics].c = SinFx(p->dx + 90);
    if (p->dx % 360 == 0) {
        e->pics[e->nPics].c = 0x10000;
        e->pics[e->nPics].s = 0;
        e->pics[e->nPics].x0 = e->pics[e->nPics].x;
        e->pics[e->nPics].y0 = e->pics[e->nPics].y;
        e->pics[e->nPics].x1 = (short)(e->pics[e->nPics].x + w);
        e->pics[e->nPics].y1 = (short)(e->pics[e->nPics].y + h);
    } else {
        /* (turned: within its middle's distance from its corners, at most
         * 3/4 of its longer side) */
        r = (w > h ? w : h) * 3 / 4 + 1;
        e->pics[e->nPics].x0 = (short)(e->pics[e->nPics].x + w / 2 - r);
        e->pics[e->nPics].y0 = (short)(e->pics[e->nPics].y + h / 2 - r);
        e->pics[e->nPics].x1 = (short)(e->pics[e->nPics].x + (w + 1) / 2 + r);
        e->pics[e->nPics].y1 = (short)(e->pics[e->nPics].y + (h + 1) / 2 + r);
    }
    e->picBgs |= (u8)(1 << bg);
    e->nPics++;
}

/* The pictures drawn with BG bg on line y (NITRO_WIDE_PICTURE): over line,
 * where they have a pixel (later ones over earlier ones), the columns they
 * may cover in *x0..*x1 (cleared first when clear). Returns whether any is
 * on the line. */
static BOOL PicturesOnLine(const Engine *e, int bg, int y, u16 *line, BOOL clear, int *x0, int *x1)
{
    int i, x, a = e->width, b = 0;

    for (i = 0; i < e->nPics; i++) {
        if (e->pics[i].bg == bg && y >= e->pics[i].y0 && y < e->pics[i].y1) {
            if (e->pics[i].x0 < a) {
                a = e->pics[i].x0;
            }
            if (e->pics[i].x1 > b) {
                b = e->pics[i].x1;
            }
        }
    }
    if (a < 0) {
        a = 0;
    }
    if (b > e->width) {
        b = e->width;
    }
    if (a >= b) {
        return FALSE;
    }
    if (clear) {
        memset(line + a, 0, (size_t)(b - a) * sizeof(u16));
    }
    for (i = 0; i < e->nPics; i++) {
        const u16 *px = e->pics[i].px;
        int w = e->pics[i].w, h = e->pics[i].h, px0 = e->pics[i].x0, px1 = e->pics[i].x1;

        if (e->pics[i].bg != bg || y < e->pics[i].y0 || y >= e->pics[i].y1) {
            continue;
        }
        if (px0 < 0) {
            px0 = 0;
        }
        if (px1 > e->width) {
            px1 = e->width;
        }
        if (e->pics[i].s == 0 && e->pics[i].c == 0x10000) {
            const u16 *row = px + (y - e->pics[i].y) * w - e->pics[i].x;

            for (x = px0; x < px1; x++) {
                if (row[x]) {
                    line[x] = row[x];
                }
            }
        } else {
            /* Turned about its middle: each pixel from the picture's pixel
             * there turned back (16.16). */
            s32 c = e->pics[i].c, s = e->pics[i].s;
            s32 cx = ((s32)e->pics[i].x << 16) + (w << 15), cy = ((s32)e->pics[i].y << 16) + (h << 15);
            s32 dy = ((s32)y << 16) + 0x8000 - cy;

            for (x = px0; x < px1; x++) {
                s32 dx = ((s32)x << 16) + 0x8000 - cx;
                s32 u = (s32)(((s64)c * dx + (s64)s * dy) >> 16) + (w << 15);
                s32 v = (s32)(((s64)c * dy - (s64)s * dx) >> 16) + (h << 15);
                int sx = u >> 16, sy = v >> 16;

                if (u >= 0 && v >= 0 && sx < w && sy < h && px[sy * w + sx]) {
                    line[x] = px[sy * w + sx];
                }
            }
        }
    }
    *x0 = a;
    *x1 = b;
    return TRUE;
}

/* (wider canvas: a screen laid out anew, NitroPort_WideSplitScreen and
 * NitroPort_WideScreenParts) A run of a line of a BG with parts: canvas
 * x c0..c1-1 showing the BG's column c - origin - shift (+ its scroll), or
 * its column col (col >= 0). */
typedef struct PartRun {
    short c0, c1, shift, col;
} PartRun;
#define PART_RUNS_MAX 24
#define PART_LINE_MAX 48   /* parts on one line of a BG (more: left out) */

/* A part's column x as a column of the BG's picture: the DS screen's
 * column x (NITRO_WIDE_SCREEN_COLUMNS) is the picture's x + hofs. */
static int PartX(const NitroWidePart *p, int x, int hofs)
{
    return (p->bgs & NITRO_WIDE_SCREEN_COLUMNS) && x > -0x7FFF && x < 0x7FFF ? x + hofs : x;
}

/* The runs of line ty of BG bg (its own lines and columns; hofs: a text
 * BG's scroll, 0 for an affine BG's picture), left to right: how many; -1
 * if no part is on the line (where the DS has it, nothing beside). The
 * DS's picture where it is, but for the columns the MOVEs take (only the
 * DS's columns, hofs..hofs + 255); over it each part in turn. */
static int PartRuns(const Engine *e, int bg, int ty, int hofs, PartRun *runs)
{
    struct { short c0, c1, prec, shift, col; } iv[2 * PART_LINE_MAX + 1];
    short cut[2 * (2 * PART_LINE_MAX + 1)];
    int niv = 0, ncut = 0, i, k, n = 0, origin = e->origin, width = e->width;

    for (i = 0; i < e->nParts && niv < PART_LINE_MAX; i++) {
        const NitroWidePart *p = &e->parts[i];
        int c0, c1, px0 = PartX(p, p->x0, hofs), px1 = PartX(p, p->x1, hofs);

        if (!((p->bgs >> bg) & 1) || ty < p->top || ty >= p->bottom) {
            continue;
        }
        if (p->kind == NITRO_WIDE_MOVE) {
            int x0 = px0 > hofs ? px0 : hofs, x1 = px1 < hofs + W ? px1 : hofs + W;

            c0 = origin + x0 - hofs + p->dx;
            c1 = origin + x1 - hofs + p->dx;
            iv[niv].shift = p->dx;
            iv[niv].col = -1;
        } else if (p->kind == NITRO_WIDE_SHOW) {
            /* (the map going on beside the DS's screen: the whole canvas) */
            c0 = 0;
            c1 = width;
            iv[niv].shift = 0;
            iv[niv].col = -1;
        } else {
            c0 = origin + px0 - hofs;
            c1 = origin + px1 - hofs;
            iv[niv].shift = 0;
            iv[niv].col = p->col;
        }
        iv[niv].prec = i;
        if (c0 < 0) {
            c0 = 0;
        }
        if (c1 > width) {
            c1 = width;
        }
        if (c0 >= c1) {
            iv[niv].c0 = iv[niv].c1 = 0;
            niv++;   /* (on the line, but off the canvas) */
            continue;
        }
        iv[niv].c0 = c0;
        iv[niv].c1 = c1;
        cut[ncut++] = c0;
        cut[ncut++] = c1;
        niv++;
    }
    if (niv == 0) {
        return -1;
    }
    /* Under them, the DS's picture where it is, but for what the MOVEs
     * took from it (their columns aren't shown twice). */
    {
        int src[PART_LINE_MAX][2], nsrc = 0, from = hofs, j;

        for (i = 0; i < e->nParts && nsrc < PART_LINE_MAX; i++) {
            const NitroWidePart *p = &e->parts[i];
            int px0 = PartX(p, p->x0, hofs), px1 = PartX(p, p->x1, hofs);
            int x0 = px0 > hofs ? px0 : hofs, x1 = px1 < hofs + W ? px1 : hofs + W;

            if (p->kind != NITRO_WIDE_MOVE || !((p->bgs >> bg) & 1) || ty < p->top || ty >= p->bottom || x0 >= x1) {
                continue;
            }
            /* (in order of their starts) */
            for (j = nsrc; j > 0 && src[j - 1][0] > x0; j--) {
                src[j][0] = src[j - 1][0];
                src[j][1] = src[j - 1][1];
            }
            src[j][0] = x0;
            src[j][1] = x1;
            nsrc++;
        }
        for (j = 0; j <= nsrc; j++) {
            int to = j < nsrc ? src[j][0] : hofs + W;

            if (to > from) {
                int c0 = origin + from - hofs, c1 = origin + to - hofs;

                if (c0 < 0) {
                    c0 = 0;
                }
                if (c1 > width) {
                    c1 = width;
                }
                if (c0 < c1) {
                    iv[niv].c0 = c0;
                    iv[niv].c1 = c1;
                    iv[niv].prec = -1;
                    iv[niv].shift = 0;
                    iv[niv].col = -1;
                    cut[ncut++] = c0;
                    cut[ncut++] = c1;
                    niv++;
                }
            }
            if (j < nsrc && src[j][1] > from) {
                from = src[j][1];
            }
        }
    }
    /* the places where what shows may change, in order */
    for (i = 1; i < ncut; i++) {
        int v = cut[i];

        for (k = i; k > 0 && cut[k - 1] > v; k--) {
            cut[k] = cut[k - 1];
        }
        cut[k] = v;
    }
    for (i = 0; i + 1 < ncut; i++) {
        int c0 = cut[i], c1 = cut[i + 1], best = -1;

        if (c0 == c1) {
            continue;
        }
        for (k = 0; k < niv; k++) {
            if (iv[k].c0 < iv[k].c1 && iv[k].c0 <= c0 && iv[k].c1 >= c1 && (best < 0 || iv[k].prec > iv[best].prec)) {
                best = k;
            }
        }
        if (best < 0) {
            continue;
        }
        if (n > 0 && runs[n - 1].c1 == c0 && runs[n - 1].shift == iv[best].shift &&
            runs[n - 1].col == iv[best].col) {
            runs[n - 1].c1 = (short)c1;
            continue;
        }
        if (n == PART_RUNS_MAX) {
            break;
        }
        runs[n].c0 = (short)c0;
        runs[n].c1 = (short)c1;
        runs[n].shift = (short)iv[best].shift;
        runs[n].col = (short)iv[best].col;
        n++;
    }
    return n;
}

/* A text BG with parts: its line's runs as segments (a line without parts
 * where the DS has it). */
static int PartSegments(const Engine *e, int bg, int ty, int hofs, int mapW, Segment *segs)
{
    PartRun runs[PART_RUNS_MAX];
    int n = PartRuns(e, bg, ty, hofs, runs), i;

    if (n < 0) {
        segs[0].x0 = (short)e->origin;
        segs[0].x1 = (short)(e->origin + W);
        segs[0].off = (short)(hofs - e->origin);
        segs[0].fixed = -1;
        return 1;
    }
    for (i = 0; i < n && i < MAX_SEGMENTS; i++) {
        segs[i].x0 = runs[i].c0;
        segs[i].x1 = runs[i].c1;
        segs[i].off = (short)(hofs - e->origin - runs[i].shift);
        segs[i].fixed = (short)(runs[i].col >= 0 ? (runs[i].col & (mapW - 1)) : -1);
    }
    return i;
}

/* The runs of a text BG's line (y, its map row ty) on a wider canvas: the
 * DS's 256 pixels (or the whole canvas, wrapping round the map, without
 * clip), with the windows the game anchors (NitroPort_WideWindows: the
 * place name sign) moved to the screen's edge. Beside the DS's picture (with
 * clip): its edge colour when the edge is plain on this line (PlainRun),
 * else nothing. A BG with parts: its runs (PartSegments). Returns how
 * many. */
static int TextBgSegments(const Engine *e, int bg, u16 bgcnt, u32 dispcnt, int y, int ty, int hofs, int mapW,
                          Segment *segs, int ownOnly)
{
    int origin = e->origin, width = e->width, n = 0, i, k;
    NitroWideWindow wins[NITRO_WIDE_MAX_WINDOWS];
    int nwins = 0;
    struct { int x0, x1, shift, off; } moved[NITRO_WIDE_MAX_WINDOWS];
    int nmoved = 0;

    /* (ownOnly: the BG's own runs, as if it had no hand-drawn picture: for
     * the picture's pixels that are the game's own, ArtTextPixel) */
    if (e->art[bg] != NULL && !ownOnly) {
        /* A hand-drawn picture: the bands (or all of it) from that. */
        if (e->artMoved[bg]) {
            segs[0].x0 = 0;
            segs[0].x1 = (short)width;
            segs[0].off = (short)(hofs - origin);
            segs[0].fixed = SEG_ART_MOVED;
            return 1;
        }
        if (origin > 0) {
            segs[n].x0 = 0;
            segs[n].x1 = (short)origin;
            segs[n].off = 0;
            segs[n].fixed = e->artBands[bg] ? SEG_ART : SEG_CLEAR;
            n++;
        }
        if (!e->artFull[bg] && ((e->partBgs >> bg) & 1)) {
            /* (a BG laid out in parts, its bands drawn: the parts over the
             * DS's part) */
            Segment mid[MAX_SEGMENTS];
            int m = PartSegments(e, bg, ty, hofs, mapW, mid);

            for (i = 0; i < m && n < MAX_SEGMENTS - 1; i++) {
                int a = mid[i].x0 > origin ? mid[i].x0 : origin;
                int b = mid[i].x1 < origin + 256 ? mid[i].x1 : origin + 256;

                if (a < b) {
                    segs[n] = mid[i];
                    segs[n].x0 = (short)a;
                    segs[n].x1 = (short)b;
                    n++;
                }
            }
        } else {
            segs[n].x0 = (short)origin;
            segs[n].x1 = (short)(origin + 256);
            segs[n].off = (short)(hofs - origin);
            segs[n].fixed = e->artFull[bg] ? SEG_ART_MID : -1;
            n++;
        }
        if (origin + 256 < width) {
            segs[n].x0 = (short)(origin + 256);
            segs[n].x1 = (short)width;
            segs[n].off = 0;
            segs[n].fixed = e->artBands[bg] ? SEG_ART : SEG_CLEAR;
            n++;
        }
        return n;
    }
    if ((e->partBgs >> bg) & 1) {
        return PartSegments(e, bg, ty, hofs, mapW, segs);
    }
    if (e->split[bg] && !ownOnly) {
        /* The halves to the edges, the plain middle widened. */
        segs[0].x0 = 0;
        segs[0].x1 = 128;
        segs[0].off = (short)hofs;
        segs[0].fixed = -1;
        segs[1].x0 = (short)(width - 128);
        segs[1].x1 = (short)width;
        segs[1].off = (short)(hofs - (width - 256));
        segs[1].fixed = -1;
        segs[2].x0 = 128;
        segs[2].x1 = (short)(width - 128);
        segs[2].off = 0;
        segs[2].fixed = (short)((128 + hofs) & (mapW - 1));
        return 3;
    }
    if (e->anchorWindows) {
        nwins = EngineWindows(e, bg, wins);
    }
    for (i = 0; i < nwins; i++) {
        int top = wins[i].top * 8, bottom = (wins[i].top + wins[i].height) * 8;
        int a, b, shift;

        if (ty < top || ty >= bottom) {
            continue;
        }
        if (wins[i].widen) {
            /* A text box across the DS's screen: its frame's left part at
             * the screen's left edge, its right part at the right edge, the
             * window (its text) a pixel inside the frame's left part (the
             * room the wider box has is on the right of the text, as drawn
             * for it, 2026-10-16), and between, each line of the frame's
             * inner columns drawn on (its top and bottom borders, the box's
             * inside): on the right, the window's last column (its top and
             * bottom borders and the inside, whatever the frame: not the
             * right part's first column, which is the frame's own drawing
             * in many of the 20 frames, a red or a dark band drawn on). */
            int fl = wins[i].frameLeft * 8, fr = wins[i].frameRight * 8, ind = 0;
            int m0 = wins[i].left * 8, m1 = (wins[i].left + wins[i].width) * 8;
            int in0 = origin + m0 - hofs + fl, in1 = origin + m1 - hofs - fr, move;

            if (in0 < fl || in1 > width - fr || in0 > in1) {
                continue;   /* (not across the DS's screen as it is scrolled) */
            }
            move = fl + 1 - in0;
            if (move > 0) {
                move = 0;
            }
            in0 += move;
            in1 += move;
            /* (the game's screen indicator in the window's last 3 tiles,
             * its first 32 lines: with the frame's right part, the plain
             * inside drawn on from the column before it) */
            if (wins[i].indicator && ty >= top + 8 && ty < top + 8 + 32 && in1 - 24 >= in0) {
                ind = 24;
            }
            n = 0;
            segs[n].x0 = 0;
            segs[n].x1 = (short)fl;
            segs[n].off = (short)m0;
            segs[n].fixed = -1;
            n++;
            if (fl < in0) {
                segs[n].x0 = (short)fl;
                segs[n].x1 = (short)in0;
                segs[n].off = 0;
                segs[n].fixed = (short)((m0 + fl - 1) & (mapW - 1));
                n++;
            }
            segs[n].x0 = (short)in0;
            segs[n].x1 = (short)(in1 - ind);
            segs[n].off = (short)(hofs - origin - move);
            segs[n].fixed = -1;
            n++;
            if (in1 < width - fr) {
                /* (a line of text reaching the window's last column: the
                 * inside's plain colour, as the nearest line above or below
                 * it with nothing on it there has it, from the nearest
                 * column left of the letters that has it. Camper Jacob's
                 * "battle before" on Route 205 ends in the last column:
                 * its e was drawn on to the box's right, 2026-11-06) */
                int fill = m1 - fr - ind - 1, d, k;
                u16 c0 = TextBgPixel(e, bg, bgcnt, dispcnt, fill & (mapW - 1), ty);

                if (fill - WIDEN_PLAIN_LOOK > m0 + fl && !WidenLinePlain(e, bg, bgcnt, dispcnt, fill, ty, mapW)) {
                    int plainRow = -1;

                    for (d = 1; d <= WIDEN_PLAIN_ROWS && plainRow < 0; d++) {
                        if (ty - d >= top && WidenLinePlain(e, bg, bgcnt, dispcnt, fill, ty - d, mapW)) {
                            plainRow = ty - d;
                        } else if (ty + d < bottom && WidenLinePlain(e, bg, bgcnt, dispcnt, fill, ty + d, mapW)) {
                            plainRow = ty + d;
                        }
                    }
                    if (plainRow >= 0) {
                        u16 plain = TextBgPixel(e, bg, bgcnt, dispcnt, fill & (mapW - 1), plainRow);

                        for (k = 1; plain != c0 && fill - k >= m0 + fl; k++) {
                            if (TextBgPixel(e, bg, bgcnt, dispcnt, (fill - k) & (mapW - 1), ty) == plain) {
                                fill -= k;
                                break;
                            }
                        }
                    }
                }
                segs[n].x0 = (short)(in1 - ind);
                segs[n].x1 = (short)(width - fr - ind);
                segs[n].off = 0;
                segs[n].fixed = (short)(fill & (mapW - 1));
                n++;
            }
            segs[n].x0 = (short)(width - fr - ind);
            segs[n].x1 = (short)width;
            segs[n].off = (short)(m1 - width);
            segs[n].fixed = -1;
            n++;
            return n;
        }
        /* Where it is on the DS's screen (left of its first column). */
        a = ((wins[i].left * 8 - hofs) % mapW + mapW) % mapW;
        if (a >= 256) {
            a -= mapW;   /* (partly left of the screen) */
        }
        b = a + wins[i].width * 8;
        if (b <= 0 || a >= 256) {
            continue;
        }
        if (wins[i].anchor < 0) {
            shift = -origin;                 /* to the left edge */
        } else {
            shift = width - 256 - origin;    /* to the right edge */
        }
        moved[nmoved].x0 = a + origin;
        moved[nmoved].x1 = b + origin;
        moved[nmoved].shift = shift;
        moved[nmoved].off = hofs - origin - shift;
        nmoved++;
    }
    /* The BG's own pixels, less where the windows were and where they went;
     * beside them, its edge's colour when its edge is plain on this line
     * (a picture's border, say: widened without anything stretched).
     * (ownOnly: as if without clip, its map going on past the DS's edges
     * and no colour beside it, nor split: the BG's own pixels as a capture's
     * bg<N>_map.png has them, what a picture's pixels are told from.) */
    {
        int clip = e->clip[bg] && !ownOnly;
        int bx0 = clip ? origin : 0, bx1 = clip ? origin + 256 : width;
        int cuts[2 * NITRO_WIDE_MAX_WINDOWS][2], ncuts = 0, x, run = PlainRun(e);
        /* (the colour beside it: worked out for the frame, DecideBandFills,
         * or looked at here) */
        u16 bandL = e->bandFills[bg] ? e->bandFill[bg][0][y] : 0, bandR = e->bandFills[bg] ? e->bandFill[bg][1][y] : 0;
        int fillLeft = clip && origin > 0 &&
                       (e->bandFills[bg] ? bandL != 0 : TextBgPlain(e, bg, bgcnt, dispcnt, hofs, ty, 0, run));
        int fillRight = clip && origin + 256 < width &&
                        (e->bandFills[bg] ? bandR != 0 : TextBgPlain(e, bg, bgcnt, dispcnt, hofs, ty, 256 - run, run));

        if (fillLeft) {
            bx0 = 0;
        }
        if (fillRight) {
            bx1 = width;
        }

        for (i = 0; i < nmoved; i++) {
            cuts[ncuts][0] = moved[i].x0;
            cuts[ncuts][1] = moved[i].x1;
            ncuts++;
            cuts[ncuts][0] = moved[i].x0 + moved[i].shift;
            cuts[ncuts][1] = moved[i].x1 + moved[i].shift;
            ncuts++;
        }
        x = bx0;
        while (x < bx1 && n < MAX_SEGMENTS - nmoved) {
            int next = bx1, skip = -1;

            /* the nearest cut at or after x */
            for (k = 0; k < ncuts; k++) {
                if (cuts[k][1] <= x) {
                    continue;
                }
                if (cuts[k][0] <= x) {
                    skip = skip < 0 || cuts[k][1] > skip ? cuts[k][1] : skip;
                } else if (cuts[k][0] < next) {
                    next = cuts[k][0];
                }
            }
            if (skip >= 0) {
                x = skip;
                continue;
            }
            /* (split at the DS's edges: the bands repeat its edge pixel) */
            if (x < origin && next > origin) {
                next = origin;
            } else if (x < origin + 256 && next > origin + 256) {
                next = origin + 256;
            }
            if (!clip && (x < origin || x >= origin + 256)) {
                /* A BG whose map goes on past the DS's edges (the battle's
                 * background): there, tile by tile, the map's own pixels
                 * where it has a picture of its own (the player's
                 * platform's left part, which the game puts there; it was
                 * drawn out from the DS's edge into lines, every terrain's,
                 * 2026-10-16), and where the map only has the picture
                 * mirrored, the map's pixel next to the DS's edge
                 * repeated (nothing mirrored): that's the background's own
                 * edge, as it was before the game drew the platforms into
                 * it (the DS's edge pixel is the platform's, where a
                 * platform reaches the edge: the Elite Four's). */
                short edge = (short)((x < origin ? hofs - 1 : 256 + hofs) & (mapW - 1));

                while (x < next && n < MAX_SEGMENTS - nmoved) {
                    int mx = x + hofs - origin, end = x + 8 - (mx & 7);
                    short fixed = TextBgTileMirrored(e, bgcnt, dispcnt, mx, ty) ? edge : -1;

                    if (end > next) {
                        end = next;
                    }
                    if (n > 0 && segs[n - 1].x1 == x && segs[n - 1].fixed == fixed) {
                        segs[n - 1].x1 = (short)end;
                    } else {
                        segs[n].x0 = (short)x;
                        segs[n].x1 = (short)end;
                        segs[n].off = (short)(hofs - origin);
                        segs[n].fixed = fixed;
                        n++;
                    }
                    x = end;
                }
                continue;
            }
            segs[n].x0 = (short)x;
            segs[n].x1 = (short)next;
            segs[n].off = (short)(hofs - origin);
            if (x < origin && e->bandFills[bg] && clip) {
                segs[n].fixed = SEG_COLOR;
                segs[n].color = bandL;
            } else if (x >= origin + 256 && e->bandFills[bg] && clip) {
                segs[n].fixed = SEG_COLOR;
                segs[n].color = bandR;
            } else if (x < origin) {
                segs[n].fixed = (short)(hofs & (mapW - 1));
            } else if (x >= origin + 256) {
                segs[n].fixed = (short)((255 + hofs) & (mapW - 1));
            } else {
                segs[n].fixed = -1;
            }
            n++;
            x = next;
        }
    }
    for (i = 0; i < nmoved; i++) {
        int x0 = moved[i].x0 + moved[i].shift, x1 = moved[i].x1 + moved[i].shift;

        if (x0 < 0) {
            x0 = 0;
        }
        if (x1 > width) {
            x1 = width;
        }
        if (x0 < x1) {
            segs[n].x0 = (short)x0;
            segs[n].x1 = (short)x1;
            segs[n].off = (short)moved[i].off;
            segs[n].fixed = -1;
            n++;
        }
    }
    return n;
}

/* A place in a hand-drawn picture (size pixels across) where the BG's map
 * wraps every period pixels: a place past the picture's edge is the same
 * place of the map a period on, if that's in the picture. -1 if none. */
static inline int ArtWrap(int a, int size, int period)
{
    if (a >= 0 && a < size) {
        return a;
    }
    a %= period;
    if (a < 0) {
        a += period;
    }
    return a < size ? a : -1;
}

/* ArtWrap of a, a + 1, a + 2, ... along a line: the first worked out, the
 * rest stepped. (A division a pixel past a picture's edge: the 3DS's ARM11
 * has no divide instruction, and the opening's pictures did tens of
 * thousands a frame.) */
typedef struct ArtRun {
    int a, m, size, period;
} ArtRun;

static inline void ArtRunStart(ArtRun *r, int a, int size, int period)
{
    r->a = a;
    r->m = a % period;
    if (r->m < 0) {
        r->m += period;
    }
    r->size = size;
    r->period = period;
}

static inline int ArtRunNext(ArtRun *r)
{
    int v = (unsigned)r->a < (unsigned)r->size ? r->a : r->m < r->size ? r->m : -1;

    r->a++;
    if (++r->m == r->period) {
        r->m = 0;
    }
    return v;
}

/* A text BG's line, a tile (or the part of one on screen) at a time. */
static inline __attribute__((always_inline)) void DrawTextBgT(const Engine *e, int bg, u16 bgcnt, u32 dispcnt,
                                                              int y, Target *t, int flags)
{
    static const int sizes[4][2] = { { 256, 256 }, { 512, 256 }, { 256, 512 }, { 512, 512 } };
    int mapW = sizes[bgcnt >> 14][0];
    int mapH = sizes[bgcnt >> 14][1];
    const u8 *io = e->io;
    const u8 *vram = e->bgVram;
    u32 mask = e->bgMask;
    u32 charBase = CharBase(e, bgcnt, dispcnt);
    u32 screenBase = ScreenBase(e, bgcnt, dispcnt);
    BOOL bpp8 = (bgcnt & 0x80) != 0;
    const u8 *ext = (bpp8 && (dispcnt & 0x40000000)) ? BgExtSlot(e, bg, bgcnt) : NULL;
    int hofs = Rd16(io, 0x10 + bg * 4) & 0x1FF;
    int ty = (y + (Rd16(io, 0x12 + bg * 4) & 0x1FF)) & (mapH - 1);
    /* The map row this line is in: its address for the left and the right
     * 256-pixel half of the map. */
    u32 rowAddr = screenBase + (u32)((ty >> 8) * (mapW >> 8)) * 0x800 + (u32)((ty & 255) >> 3) * 64;
    Segment segs[MAX_SEGMENTS];
    OwnRow own;   /* (the BG's runs where its picture was made, for ArtTextPixel) */
    int nsegs, seg;
    TARGET_LOCALS(t);

    OwnRowStart(&own);

    /* (a mosaic: each block of the MOSAIC register's size shows its top
     * left pixel; the BG's mosaic bit says whether it takes part. The
     * DS's own screen only: the wide canvas' segments and hand-drawn
     * pictures keep their own drawing.) */
    {
        u16 mreg = Rd16(io, 0x4C);
        int mw = mreg & 15, mh = (mreg >> 4) & 15;

        if ((bgcnt & 0x40) && mw && mh && e->width == W && e->origin == 0 && !e->anchorWindows &&
            e->art[bg] == NULL) {
            int y0 = y - y % (mh + 1);
            int ty0 = (y0 + (Rd16(io, 0x12 + bg * 4) & 0x1FF)) & (mapH - 1);
            int x;

            for (x = 0; x < W; x++) {
                int x0 = x - x % (mw + 1);

                PUT(x, TextBgPixel(e, bg, bgcnt, dispcnt, (x0 + hofs) & (mapW - 1), ty0), flags);
            }
            t->filled = filled;
            t->secondFilled = secondFilled;
            return;
        }
    }

    if (e->width == W && e->origin == 0 && !e->anchorWindows) {
        /* the DS's own screen: one run */
        segs[0].x0 = 0;
        segs[0].x1 = W;
        segs[0].off = (short)hofs;
        segs[0].fixed = -1;
        nsegs = 1;
    } else {
        nsegs = TextBgSegments(e, bg, bgcnt, dispcnt, y, ty, hofs, mapW, segs, 0);
        if (flags & T_PLAIN) {
            memset(row, 0, (size_t)e->width * 2);
        }
    }
    for (seg = 0; seg < nsegs; seg++) {
    int x = segs[seg].x0, xe = segs[seg].x1, off = segs[seg].off;

    if (segs[seg].fixed >= 0) {
        /* one pixel of the map, repeated */
        u16 c = TextBgPixel(e, bg, bgcnt, dispcnt, segs[seg].fixed, ty);

        for (; x < xe; x++) {
            PUT(x, c, flags);
        }
        continue;
    }
    if (segs[seg].fixed == SEG_ART) {
        /* the hand-drawn picture, moved by the scroll since it was made;
         * past its edge, round the map as the BG itself goes (a scrolling
         * strip goes on). A strip's picture of its bands only, moved so far
         * that its middle comes in: there the BG's own pixels, what the
         * middle was (the opening's blue strip: else nothing beside the
         * DS's screen but where its bands had come round, 2026-10-23). */
        const u16 *art = e->art[bg];
        int ay = ArtWrap(y + e->artDy[bg], H, mapH);
        int loop = e->artLoopBands[bg];
        ArtRun run;

        if (ay < 0 || (e->artRows[bg] != NULL && !e->artRows[bg][ay])) {
            continue;   /* (nothing on this row of it: nothing to put) */
        }
        ArtRunStart(&run, x + e->artDx[bg], NITRO_WIDE_ART_W, mapW);
        (void)art;
        for (; x < xe; x++) {
            int ax = ArtRunNext(&run);

            if (COVERED(x, flags)) {
                continue;
            }
            if (loop && ax >= e->origin && ax < e->origin + W) {
                PUT(x, TextBgPixel(e, bg, bgcnt, dispcnt, (x + hofs - e->origin) & (mapW - 1), ty), flags);
                continue;
            }
            PUT(x,
                (ay >= 0 && ax >= 0)
                    ? ArtTextPixel(e, bg, bgcnt, dispcnt, ax, ay, mapW, mapH, &own)
                    : 0,
                flags);
        }
        continue;
    }
    if (segs[seg].fixed == SEG_CLEAR) {
        for (; x < xe; x++) {
            PUT(x, 0, flags);
        }
        continue;
    }
    if (segs[seg].fixed == SEG_COLOR) {
        u16 c = segs[seg].color;

        for (; x < xe; x++) {
            PUT(x, c, flags);
        }
        continue;
    }
    if (segs[seg].fixed == SEG_ART_MID) {
        /* Over the DS's part, only what the picture has of the DS's part
         * (its middle when it was made): what was drawn in its bands is
         * made up, and scrolled in here it would show where the DS shows
         * the map (the opening's trees, drawn on in the bands, came in
         * when their layer scrolled away). Elsewhere the BG's own. */
        const u16 *art = e->art[bg];
        int ay = ArtWrap(y + e->artDy[bg], H, mapH);
        ArtRun run;

        int lo = ay >= 0 ? e->origin : 0, hi = ay >= 0 ? e->origin + W : 0;
        /* (nothing on this row of it: nothing where it's the picture's) */
        BOOL empty = ay >= 0 && e->artRows[bg] != NULL && !e->artRows[bg][ay];
        int dx = e->artDx[bg];

        if (empty && x + dx >= 0 && xe - 1 + dx < NITRO_WIDE_ART_W) {
            /* (an empty row of it, not going round: the picture's part,
             * x lo - dx .. hi - dx, has nothing; the rest is the BG's own) */
            int m0 = lo - dx, m1 = hi - dx;

            for (; x < xe; x++) {
                if (x >= m0 && x < m1) {
                    x = m1 - 1;
                    continue;
                }
                if (!COVERED(x, flags)) {
                    PUT(x, TextBgPixel(e, bg, bgcnt, dispcnt, (x + off) & (mapW - 1), ty), flags);
                }
            }
            continue;
        }
        ArtRunStart(&run, x + dx, NITRO_WIDE_ART_W, mapW);
        (void)art;
        for (; x < xe; x++) {
            int ax = ArtRunNext(&run);

            if (COVERED(x, flags)) {
                continue;
            }
            if (ax >= lo && ax < hi) {
                if (!empty) {
                    PUT(x, ArtTextPixel(e, bg, bgcnt, dispcnt, ax, ay, mapW, mapH, &own), flags);
                }
            } else {
                PUT(x, TextBgPixel(e, bg, bgcnt, dispcnt, (x + off) & (mapW - 1), ty), flags);
            }
        }
        continue;
    }
    if (segs[seg].fixed == SEG_ART_MOVED) {
        /* the whole layer from its picture, moved; past the picture's
         * edges the BG's own pixels (when moved as far as the BG: the
         * picture is of the map there), else nothing */
        const u16 *art = e->art[bg];
        int ay = ArtWrap(y + e->artDy[bg], H, mapH);

        BOOL empty = ay >= 0 && e->artRows[bg] != NULL && !e->artRows[bg][ay];

        for (; x < xe; x++) {
            int ax = x + e->artDx[bg];

            (void)art;
            if (COVERED(x, flags)) {
                continue;
            }
            if (ay >= 0 && ax >= 0 && ax < NITRO_WIDE_ART_W) {
                if (!empty) {
                    PUT(x, ArtTextPixel(e, bg, bgcnt, dispcnt, ax, ay, mapW, mapH, &own), flags);
                }
            } else if (e->artExact[bg]) {
                PUT(x, TextBgPixel(e, bg, bgcnt, dispcnt, (x + off) & (mapW - 1), ty), flags);
            } else {
                PUT(x, 0, flags);
            }
        }
        continue;
    }
    while (x < xe) {
        int tx = (x + off) & (mapW - 1);
        int px0 = tx & 7;
        int n = 8 - px0;
        u32 entryAddr = rowAddr + (u32)(tx >> 8) * 0x800 + (u32)((tx & 255) >> 3) * 2;
        u32 entry = Rd16(e->mapVram, entryAddr & mask);
        u32 tile = entry & 0x3FF;
        int py = (entry & 0x800) ? 7 - (ty & 7) : (ty & 7);
        int flip = (entry & 0x400) ? 7 : 0;   /* pixel px of the tile is at px ^ flip */
        int i;

        if (n > xe - x) {
            n = xe - x;
        }
        if (bpp8) {
            const u8 *chars = vram + ((charBase + tile * 64 + (u32)py * 8) & mask);

            if (ext != NULL) {
                const u8 *pltt = ext + ((entry >> 12) << 9);

                for (i = 0; i < n; i++) {
                    u32 index = chars[(px0 + i) ^ flip];

                    PUT(x + i, index ? (u16)(PlttColor(pltt, index) | OPAQUE) : 0, flags);
                }
            } else if (n == 8) {
                /* a whole tile's row: its 8 bytes as two words (the
                 * battles' backgrounds) */
                u32 lo = Rd32(chars, 0), hi = Rd32(chars, 4);
                const u16 *pal8 = e->bgPal8;

                if ((lo | hi) == 0) {
                    if (flags & T_PLAIN) {
                        memset(row + x, 0, 16);
                    }
                } else if (!flip) {
                    PUT(x + 0, pal8[lo & 255], flags);
                    PUT(x + 1, pal8[(lo >> 8) & 255], flags);
                    PUT(x + 2, pal8[(lo >> 16) & 255], flags);
                    PUT(x + 3, pal8[lo >> 24], flags);
                    PUT(x + 4, pal8[hi & 255], flags);
                    PUT(x + 5, pal8[(hi >> 8) & 255], flags);
                    PUT(x + 6, pal8[(hi >> 16) & 255], flags);
                    PUT(x + 7, pal8[hi >> 24], flags);
                } else {
                    PUT(x + 0, pal8[hi >> 24], flags);
                    PUT(x + 1, pal8[(hi >> 16) & 255], flags);
                    PUT(x + 2, pal8[(hi >> 8) & 255], flags);
                    PUT(x + 3, pal8[hi & 255], flags);
                    PUT(x + 4, pal8[lo >> 24], flags);
                    PUT(x + 5, pal8[(lo >> 16) & 255], flags);
                    PUT(x + 6, pal8[(lo >> 8) & 255], flags);
                    PUT(x + 7, pal8[lo & 255], flags);
                }
            } else {
                for (i = 0; i < n; i++) {
                    PUT(x + i, e->bgPal8[chars[(px0 + i) ^ flip]], flags);
                }
            }
        } else {
            u32 bits = Rd32(vram, (charBase + tile * 32 + (u32)py * 4) & mask);
            const u16 *pal = BgPal4(e, bg) + ((entry >> 12) << 4);

            if (bits == 0) {
                /* all transparent */
                if (flags & T_PLAIN) {
                    memset(row + x, 0, (size_t)n * 2);
                }
            } else if (n == 8) {
                if (flip) {
                    /* the pixels right to left: the nibbles high to low */
                    bits = ((bits >> 4) & 0x0F0F0F0Fu) | ((bits & 0x0F0F0F0Fu) << 4);
                    bits = (bits >> 24) | ((bits >> 8) & 0xFF00u) | ((bits << 8) & 0xFF0000u) | (bits << 24);
                }
                PUT(x + 0, pal[bits & 15], flags);
                PUT(x + 1, pal[(bits >> 4) & 15], flags);
                PUT(x + 2, pal[(bits >> 8) & 15], flags);
                PUT(x + 3, pal[(bits >> 12) & 15], flags);
                PUT(x + 4, pal[(bits >> 16) & 15], flags);
                PUT(x + 5, pal[(bits >> 20) & 15], flags);
                PUT(x + 6, pal[(bits >> 24) & 15], flags);
                PUT(x + 7, pal[bits >> 28], flags);
            } else {
                for (i = 0; i < n; i++) {
                    PUT(x + i, pal[(bits >> (((px0 + i) ^ flip) * 4)) & 0xF], flags);
                }
            }
        }
        x += n;
    }
    }
    t->filled = filled;
    t->secondFilled = secondFilled;
}

/* (a tall field) The line of a BG drawn on the picture's line y: y, or
 * for a clipped BG past the DS's lines, its DS's first or last (tallEdge),
 * or -1: nothing. */
static inline int TallLineOf(const Engine *e, int bg, int y)
{
    if (e->top != 0 && ((e->tallMoved >> bg) & 1)) {
        y = e->tallSrc[bg][y];   /* (its windows moved to the picture's top or bottom) */
        if (y < 0) {
            return -1;
        }
    }
    if (e->top == 0 || !e->clip[bg] || (y >= e->top && y < e->top + H)) {
        return y;
    }
    return y < e->top ? (e->tallEdge[bg][0] ? e->top : -1) : (e->tallEdge[bg][1] ? e->top + H - 1 : -1);
}

/* (a tall field) Which clipped text BGs' first and last DS lines go on
 * past them: one colour across the DS's 256 columns. */
static void DecideTallEdges(Engine *e, const int *kind, const u16 *bgcnt, u32 dispcnt)
{
    int bg, side;

    memset(e->tallEdge, 0, sizeof(e->tallEdge));
    if (e->top == 0) {
        return;
    }
    for (bg = 0; bg < 4; bg++) {
        int mapH, hofs, vofs;

        if (kind[bg] != BG_TEXT || !e->clip[bg]) {
            continue;
        }
        mapH = sTextSizes[bgcnt[bg] >> 14][1];
        hofs = Rd16(e->io, 0x10 + bg * 4) & 0x1FF;
        vofs = Rd16(e->io, 0x12 + bg * 4) & 0x1FF;
        for (side = 0; side < 2; side++) {
            int ty = ((side ? e->top + H - 1 : e->top) + vofs) & (mapH - 1);

            e->tallEdge[bg][side] = (u8)TextBgPlain(e, bg, bgcnt[bg], dispcnt, hofs, ty, 0, W);
        }
    }
}

/* (a tall field) The game's windows on each text BG (NitroPort_WideWindows)
 * to the picture's top or bottom: those wholly in the DS's lower half down
 * by top (to the bottom: a text box, YES/NO above it), wholly in its upper
 * half up by top (the place name sign); the BG's lines they leave drawn
 * from nowhere (the rest of such a line is the BG's own, usually clear).
 * The OBJs over them go with them (objMove's dy). */
static void DecideTallWindows(Engine *e, const int *kind)
{
    int bg;

    e->tallMoved = 0;
    if (e->top == 0 || !e->anchorWindows) {
        return;
    }
    for (bg = 0; bg < 4; bg++) {
        NitroWideWindow wins[NITRO_WIDE_MAX_WINDOWS];
        int n, i, y, moved = 0, vofs;

        if (kind[bg] != BG_TEXT) {
            continue;
        }
        n = EngineWindows(e, bg, wins);
        vofs = Rd16(e->io, 0x12 + bg * 4) & 0x1FF;   /* (the picture's lines: the DS's less top) */
        for (y = 0; y < e->height; y++) {
            e->tallSrc[bg][y] = (short)y;
        }
        /* where they were: none of them there now */
        for (i = 0; i < n; i++) {
            int y0 = ((wins[i].top * 8 - vofs) & 0x1FF) - (((wins[i].top * 8 - vofs) & 0x100) ? 512 : 0);
            int y1 = y0 + wins[i].height * 8, ds0 = y0 - e->top, ds1 = y1 - e->top;
            int dy = ds0 >= H / 2 ? e->top : ds1 <= H / 2 ? -e->top : 0;

            if (dy == 0) {
                continue;
            }
            for (y = y0 < 0 ? 0 : y0; y < y1 && y < e->height; y++) {
                e->tallSrc[bg][y] = -1;
            }
            moved = 1;
        }
        /* where they go */
        for (i = 0; i < n; i++) {
            int y0 = ((wins[i].top * 8 - vofs) & 0x1FF) - (((wins[i].top * 8 - vofs) & 0x100) ? 512 : 0);
            int y1 = y0 + wins[i].height * 8, ds0 = y0 - e->top, ds1 = y1 - e->top;
            int dy = ds0 >= H / 2 ? e->top : ds1 <= H / 2 ? -e->top : 0;

            if (dy == 0) {
                continue;
            }
            for (y = y0; y < y1; y++) {
                if (y + dy >= 0 && y + dy < e->height) {
                    e->tallSrc[bg][y + dy] = (short)y;
                }
            }
            if (e->nObjMove < OBJ_MOVES_MAX) {
                int hofs = Rd16(e->io, 0x10 + bg * 4) & 0x1FF;

                e->objMove[e->nObjMove].x0 = (short)(wins[i].left * 8 - hofs);
                e->objMove[e->nObjMove].x1 = (short)((wins[i].left + wins[i].width) * 8 - hofs);
                e->objMove[e->nObjMove].y0 = (short)y0;
                e->objMove[e->nObjMove].y1 = (short)y1;
                e->objMove[e->nObjMove].shift = 0;
                e->objMove[e->nObjMove].stretch = 0;
                e->objMove[e->nObjMove].dy = (short)dy;
                e->nObjMove++;
            }
        }
        if (moved) {
            e->tallMoved |= (u8)(1 << bg);
        }
    }
}

static void DrawTextBg(const Engine *e, int bg, u16 bgcnt, u32 dispcnt, int y, Target *t, int flags)
{
    y = TallLineOf(e, bg, y);
    if (y < 0) {
        return;
    }
    switch (flags) {
    case T_PLAIN:
        DrawTextBgT(e, bg, bgcnt, dispcnt, y, t, T_PLAIN);
        break;
    case 0:
        DrawTextBgT(e, bg, bgcnt, dispcnt, y, t, 0);
        break;
    case T_WINDOW:
        DrawTextBgT(e, bg, bgcnt, dispcnt, y, t, T_WINDOW);
        break;
    case T_LAYER:
        DrawTextBgT(e, bg, bgcnt, dispcnt, y, t, T_LAYER);
        break;
    case T_LAYER | T_SECOND:
        DrawTextBgT(e, bg, bgcnt, dispcnt, y, t, T_LAYER | T_SECOND);
        break;
    case T_WINDOW | T_LAYER | T_SECOND:
        DrawTextBgT(e, bg, bgcnt, dispcnt, y, t, T_WINDOW | T_LAYER | T_SECOND);
        break;
    default:
        DrawTextBgT(e, bg, bgcnt, dispcnt, y, t, T_WINDOW | T_LAYER);
        break;
    }
}

/* A layer's own line (T_PLAIN) into the screen's line, from x0 to x1; for
 * the OBJ line, only the pixels of priority prio. */
static inline __attribute__((always_inline)) void MergeT(Target *t, const u16 *line, const u8 *prioOf,
                                                         int prio, int x0, int x1, int flags)
{
    int x;
    TARGET_LOCALS(t);

    for (x = x0; x < x1; x++) {
        /* (a 3D pixel of alpha 0 can have a colour, but no OPAQUE) */
        if ((line[x] & OPAQUE) && (prioOf == NULL || prioOf[x] == prio)) {
            PUT(x, line[x], flags);
        }
    }
    t->filled = filled;
    t->secondFilled = secondFilled;
}

static void Merge(Target *t, const u16 *line, const u8 *prioOf, int prio, int x0, int x1, int flags)
{
    switch (flags) {
    case 0:
        MergeT(t, line, prioOf, prio, x0, x1, 0);
        break;
    case T_WINDOW:
        MergeT(t, line, prioOf, prio, x0, x1, T_WINDOW);
        break;
    case T_LAYER:
        MergeT(t, line, prioOf, prio, x0, x1, T_LAYER);
        break;
    case T_LAYER | T_SECOND:
        MergeT(t, line, prioOf, prio, x0, x1, T_LAYER | T_SECOND);
        break;
    case T_WINDOW | T_LAYER | T_SECOND:
        MergeT(t, line, prioOf, prio, x0, x1, T_WINDOW | T_LAYER | T_SECOND);
        break;
    default:
        MergeT(t, line, prioOf, prio, x0, x1, T_WINDOW | T_LAYER);
        break;
    }
}

/* Affine and extended BGs: the texture coordinate of each pixel comes from
 * the reference point and the 2x2 matrix (8 fractional bits). */
/* An affine (or extended, or bitmap) BG's pixel at its map's (tx, ty), as
 * its kind (mode: 0 affine, 1 extended tiles, 2 256-colour bitmap, 3
 * direct colour) has it: colour | OPAQUE, or 0 (off its map, unwrapped). */
static inline u16 AffineSample(const Engine *e, int mode, const u8 *ext, u32 charBase, u32 screenBase, int mapW,
                               int mapH, BOOL wrap, s32 tx, s32 ty, const u8 *dcVram, u32 dcMask)
{
    const u8 *vram = mode == 3 ? dcVram : e->bgVram;
    u32 mask = mode == 3 ? dcMask : e->bgMask;

    if (wrap) {
        tx &= mapW - 1;
        ty &= mapH - 1;
    } else if (tx < 0 || ty < 0 || tx >= mapW || ty >= mapH) {
        return 0;
    }
    switch (mode) {
    case 3: {
        u16 c = Rd16(vram, (screenBase + ((u32)ty * (u32)mapW + (u32)tx) * 2) & mask);

        return (c & 0x8000) ? c : 0;   /* colour | OPAQUE */
    }
    case 2:
        return e->bgPal8[vram[(screenBase + (u32)ty * (u32)mapW + (u32)tx) & mask]];
    case 0: {
        u32 tile = e->mapVram[(screenBase + (u32)(ty >> 3) * (u32)(mapW >> 3) + (u32)(tx >> 3)) & mask];

        return e->bgPal8[vram[(charBase + tile * 64 + (u32)(ty & 7) * 8 + (u32)(tx & 7)) & mask]];
    }
    default: {
        u32 entry = Rd16(e->mapVram, (screenBase + ((u32)(ty >> 3) * (u32)(mapW >> 3) + (u32)(tx >> 3)) * 2) & mask);
        int px = tx & 7;
        int py = ty & 7;
        u32 index;

        if (entry & 0x400) {
            px = 7 - px;
        }
        if (entry & 0x800) {
            py = 7 - py;
        }
        index = vram[(charBase + (entry & 0x3FF) * 64 + (u32)py * 8 + (u32)px) & mask];
        if (index == 0) {
            return 0;
        }
        return (u16)((ext != NULL ? PlttColor(ext, ((entry >> 12) << 8) | index) : PlttColor(e->bgPltt, index)) |
                     OPAQUE);
    }
    }
}

static void DrawAffineBg(const Engine *e, int bg, int kind, u16 bgcnt, u32 dispcnt, int y, u16 *out)
{
    const u8 *io = e->io;

    if (TallLineOf(e, bg, y) < 0) {
        memset(out, 0, (size_t)e->width * sizeof(u16));   /* (a tall field: nothing past the DS's lines) */
        return;
    }
    u32 base = bg == 2 ? 0x20 : 0x30;
    s32 pa = (s16)Rd16(io, base + 0);
    s32 pb = (s16)Rd16(io, base + 2);
    s32 pc = (s16)Rd16(io, base + 4);
    s32 pd = (s16)Rd16(io, base + 6);
    s32 refX = (s32)(Rd32(io, base + 8) << 4) >> 4;    /* 28-bit signed */
    s32 refY = (s32)(Rd32(io, base + 12) << 4) >> 4;
    /* (a wider canvas: the DS's x = 0 at e->origin; without clip, the BG
     * goes on past the DS's edges as its matrix takes it; split, across
     * the canvas: its parts, moved, wherever they are) */
    int splitHere = (e->partBgs >> bg) & 1;
    int xs = e->clip[bg] && !splitHere ? e->origin : 0, xe = e->clip[bg] && !splitHere ? e->origin + W : e->width;
    PartRun runs[PART_RUNS_MAX];
    int nruns = -1, run = 0;
    s32 splitTy = -0x7FFFFFFF;
    const u16 *art = splitHere ? e->art[bg] : NULL;
    /* (a mosaic: the BG's mosaic bit and the MOSAIC register's size; each
     * block shows the BG's pixel at its top left, the whole line from the
     * block's top) */
    u16 mreg = Rd16(io, 0x4C);
    int mw = mreg & 15, mh = (mreg >> 4) & 15;
    int bgMosaic = (bgcnt & 0x40) && mw && mh && e->width == W && e->origin == 0 && !e->anchorWindows &&
                   art == NULL && !splitHere;
    int my = bgMosaic ? y - y % (mh + 1) : y;
    s32 fx = refX + pb * (my - e->top) + pa * (xs - e->origin);
    s32 fy = refY + pd * (my - e->top) + pc * (xs - e->origin);
    BOOL wrap = (bgcnt & 0x2000) != 0;
    int size = bgcnt >> 14;
    u32 charBase = CharBase(e, bgcnt, dispcnt);
    u32 screenBase = ScreenBase(e, bgcnt, dispcnt);
    int mode;   /* 0: affine (8-bit map), 1: extended tiles, 2: 256-colour bitmap, 3: direct colour */
    int mapW, mapH, x;
    const u8 *ext = NULL;

    if (kind == BG_AFFINE) {
        mode = 0;
        mapW = mapH = 128 << size;
    } else if (!(bgcnt & 0x80)) {
        mode = 1;
        mapW = mapH = 128 << size;
        if (dispcnt & 0x40000000) {
            ext = BgExtSlot(e, bg, bgcnt);
        }
    } else {
        static const int bmp[4][2] = { { 128, 128 }, { 256, 256 }, { 512, 256 }, { 512, 512 } };

        mode = (bgcnt & 0x4) ? 3 : 2;
        mapW = bmp[size][0];
        mapH = bmp[size][1];
        screenBase = ((bgcnt >> 8) & 0x1F) * 0x4000;   /* bitmaps: 16 KB units */
    }

    if (xs > 0 || xe < e->width) {
        memset(out, 0, (size_t)e->width * 2);
    }
    {
        /* The direct-colour bitmap's 128 KB block, named by DISPCNT bits
         * 18-19: the engine's own BG view on the main engine, the LCDC
         * on the sub (which is how a capture is shown). */
        const u8 *dcVram = e->isA ? NitroPort_BgVram + ((dispcnt >> 18) & 3u) * 0x20000u
                                  : NitroPort_LcdcVram + ((dispcnt >> 18) & 3u) * 0x20000u;
        u32 dcMask = 0x1FFFFu;
        int mx = bgMosaic ? xs % (mw + 1) : 0;
        s32 fxBlock = fx - mx * pa;
        s32 fyBlock = fy - mx * pc;

        if (mode == 3 && pa == 256 && pc == 0 && !bgMosaic && !splitHere) {
            /* A direct-colour bitmap shown as it is (no turn, no scale, no
             * mosaic): its row of VRAM, a pixel each, without the matrix's
             * steps and AffineSample's choices per pixel. The intro's two
             * bitmaps, swapped every other frame, drawn whole 30 times a
             * second at ~10 ms each, 2026-12-03. */
            s32 ty = fy >> 8, tx = fx >> 8;

            if (wrap) {
                ty &= mapH - 1;
            }
            if (!wrap && (ty < 0 || ty >= mapH)) {
                memset(out + xs, 0, (size_t)(xe - xs) * 2u);
            } else {
                u32 row = screenBase + (u32)ty * (u32)mapW * 2u;

                for (x = xs; x < xe; x++, tx++) {
                    s32 cx = wrap ? (tx & (mapW - 1)) : tx;
                    u16 c;

                    if (cx < 0 || cx >= mapW) {
                        out[x] = 0;
                        continue;
                    }
                    c = Rd16(dcVram, (row + (u32)cx * 2u) & dcMask);
                    out[x] = (u16)(c & (u16)-(s16)(c >> 15));   /* (colour | OPAQUE, or 0) */
                }
            }
        } else
        for (x = xs; x < xe; x++, fx += pa, fy += pc) {
        s32 tx, ty;

        if (bgMosaic) {
            tx = fxBlock >> 8;
            ty = fyBlock >> 8;
            if (mx == mw) {
                mx = 0;
                fxBlock = fx + pa;
                fyBlock = fy + pc;
            } else {
                mx++;
            }
        } else {
            tx = fx >> 8;
            ty = fy >> 8;
        }

        out[x] = 0;
        if (splitHere) {
            /* Where the matrix takes this pixel is a place on the split
             * picture (laid out across the canvas: x -origin.. at rest);
             * from that, the BG's own pixel it shows (or its hand-drawn
             * picture's, made at rest). */
            if (art != NULL && (e->artFull[bg] || tx < 0 || tx >= W)) {
                s32 ax = tx + e->origin;
                u16 c = 0;

                if (ax >= 0 && ax < NITRO_WIDE_ART_W && ty >= 0 && ty < H) {
                    c = art[ty * NITRO_WIDE_ART_W + ax];
                }
                if (!NitroPort_WideArtIsGame(c)) {
                    out[x] = c;
                    continue;
                }
                /* (the game's own there, as far back as the picture moved
                 * it: as the split draws it) */
                tx -= NitroPort_WideArtGameDx(c);
                ty -= NitroPort_WideArtGameDy(c);
            }
            if (ty != splitTy) {
                nruns = PartRuns(e, bg, ty, 0, runs);
                splitTy = ty;
                run = 0;
            }
            if (nruns < 0) {
                if (tx < 0 || tx >= W) {
                    continue;   /* (a line without parts: the DS's part only) */
                }
            } else {
                /* the run this place is in (the place goes on from the last
                 * pixel's, mostly: look from that run) */
                s32 c = tx + e->origin;

                if (run >= nruns || c < runs[run].c0 || c >= runs[run].c1) {
                    for (run = 0; run < nruns && !(c >= runs[run].c0 && c < runs[run].c1); run++) {
                    }
                    if (run == nruns) {
                        continue;
                    }
                }
                tx = runs[run].col >= 0 ? runs[run].col : tx - runs[run].shift;
                if (tx < 0 || tx >= W) {
                    continue;
                }
            }
        }
            out[x] = AffineSample(e, mode, ext, charBase, screenBase, mapW, mapH, wrap, tx, ty, dcVram,
                                   dcMask);
        }
    }
    /* (wider canvas) beside the DS's screen, the edge's colour when the
     * edge is plain on this line (PlainRun) */
    if (xs > 0 && xe - xs >= PlainRun(e)) {
        int i, run = PlainRun(e);
        BOOL plain = (out[xs] & OPAQUE) != 0;

        for (i = 1; i < run && plain; i++) {
            plain = out[xs + i] == out[xs];
        }
        if (plain) {
            for (i = 0; i < xs; i++) {
                out[i] = out[xs];
            }
        }
    }
    if (xe < e->width && xe - xs >= PlainRun(e)) {
        int i, run = PlainRun(e);
        BOOL plain = (out[xe - 1] & OPAQUE) != 0;

        for (i = 2; i <= run && plain; i++) {
            plain = out[xe - i] == out[xe - 1];
        }
        if (plain) {
            for (i = xe; i < e->width; i++) {
                out[i] = out[xe - 1];
            }
        }
    }
    /* a hand-drawn picture: the bands (or all of it) from that (a split
     * BG's, above: where its matrix takes it) */
    if (e->art[bg] != NULL && !splitHere) {
        const u16 *line = e->art[bg] + y * NITRO_WIDE_ART_W;
        int i;

        for (i = 0; i < e->width && i < NITRO_WIDE_ART_W; i++) {
            if (e->artFull[bg] || i < e->origin || i >= e->origin + W) {
                u16 c = line[i];

                if (NitroPort_WideArtIsGame(c)) {
                    /* the game's own, as far back as the picture moved it:
                     * the BG's pixel there (drawn above over the DS's part
                     * when it's there; beside it, where the matrix takes
                     * it past the DS's edge) */
                    int gx = i - NitroPort_WideArtGameDx(c), gy = y - NitroPort_WideArtGameDy(c);

                    if (gx == i && gy == y && i >= xs && i < xe) {
                        continue;
                    }
                    c = AffineSample(e, mode, ext, charBase, screenBase, mapW, mapH, wrap,
                                     (refX + pb * gy + pa * (gx - e->origin)) >> 8,
                                     (refY + pd * gy + pc * (gx - e->origin)) >> 8,
                                     e->isA ? NitroPort_BgVram + ((dispcnt >> 18) & 3u) * 0x20000u
                                            : NitroPort_LcdcVram + ((dispcnt >> 18) & 3u) * 0x20000u,
                                     0x1FFFFu);
                }
                out[i] = c;
            }
        }
    }
}

/* ------------------------------------------------------- hand-drawn art */

/* FNV-1a, 64 bits. */
#define KEY_START 0xcbf29ce484222325ull
static inline u64 KeyAdd(u64 h, u32 v)
{
    int i;

    for (i = 0; i < 4; i++) {
        h = (h ^ (v & 0xFF)) * 0x100000001b3ull;
        v >>= 8;
    }
    return h;
}

/* A quicker hash of the same words (two 32-bit lanes, a word at a time):
 * BgKeyCached's check that nothing BgKey reads changed. */
static inline u64 QuickAdd(u64 h, u32 v)
{
    u32 a = (u32)h, b = (u32)(h >> 32);

    a = (a ^ v) * 0x9E3779B1u;
    a = (a << 15) | (a >> 17);
    b = (b + v) * 0x85EBCA77u;
    b = ((b << 13) | (b >> 19)) ^ a;
    return ((u64)b << 32) | a;
}

/* A BG's key (nitro_port_wideart.h): its kind and size, its whole map, the
 * tiles the map uses (each once, by number) and the palettes they're in.
 * Not where its map and tiles are in VRAM, nor its scroll: the same art is
 * the same key wherever the game put it. 0 for a BG with none (a bitmap).
 * quick: QuickAdd's hash of the same words instead (not a key). */
static inline __attribute__((always_inline)) u64 BgKeyT(const Engine *e, int bg, int kind, u16 bgcnt,
                                                        u32 dispcnt, int quick)
{
    const u8 *vram = e->bgVram;
    u32 mask = e->bgMask, charBase = CharBase(e, bgcnt, dispcnt), screenBase = ScreenBase(e, bgcnt, dispcnt);
    u32 used[1024 / 32];
    u32 banks = 0, entries, i;
    int bpp8, wide16;   /* 8-bit tiles; 16-bit map entries */
    u64 h = KEY_START;
#define ADD(h, v) (quick ? QuickAdd(h, v) : KeyAdd(h, v))

    if (kind == BG_TEXT) {
        bpp8 = (bgcnt & 0x80) != 0;
        wide16 = 1;
        entries = (u32)(sTextSizes[bgcnt >> 14][0] / 8) * (u32)(sTextSizes[bgcnt >> 14][1] / 8);
    } else if (kind == BG_AFFINE || (kind == BG_EXTENDED && !(bgcnt & 0x80))) {
        bpp8 = 1;
        wide16 = kind == BG_EXTENDED;
        entries = (u32)((128 << (bgcnt >> 14)) / 8) * (u32)((128 << (bgcnt >> 14)) / 8);
    } else {
        return 0;   /* a bitmap, the 3D */
    }
    h = ADD(h, (u32)kind | ((u32)(bgcnt & 0xC080) << 8));
    memset(used, 0, sizeof(used));
    /* the map (a text BG's in its 2 KB blocks, in order: the same bytes) */
    for (i = 0; i < entries; i++) {
        u32 entry = wide16 ? Rd16(e->mapVram, (screenBase + i * 2) & mask) : e->mapVram[(screenBase + i) & mask];
        u32 tile = wide16 ? entry & 0x3FF : entry;

        h = ADD(h, entry);
        used[tile >> 5] |= 1u << (tile & 31);
        if (wide16) {
            banks |= 1u << (entry >> 12);
        }
    }
    /* the tiles used */
    for (i = 0; i < 1024; i++) {
        u32 size = bpp8 ? 64 : 32, k;

        if (!(used[i >> 5] & (1u << (i & 31)))) {
            continue;
        }
        for (k = 0; k < size; k += 4) {
            h = ADD(h, Rd32(vram, (charBase + i * size + k) & mask));
        }
    }
    /* their palettes */
    if (!bpp8) {
        for (i = 0; i < 16; i++) {
            if (banks & (1u << i)) {
                u32 k;

                for (k = 0; k < 16; k++) {
                    h = ADD(h, PlttColor(e->bgPltt, i * 16 + k));
                }
            }
        }
    } else {
        const u8 *ext = (dispcnt & 0x40000000) && wide16 ? BgExtSlot(e, bg, bgcnt) : NULL;

        if (ext != NULL) {
            for (i = 0; i < 16; i++) {
                if (banks & (1u << i)) {
                    u32 k;

                    for (k = 0; k < 256; k++) {
                        h = ADD(h, PlttColor(ext + (i << 9), k));
                    }
                }
            }
        } else {
            for (i = 0; i < 256; i++) {
                h = ADD(h, PlttColor(e->bgPltt, i));
            }
        }
    }
#undef ADD
    return h ? h : 1;
}


static u64 BgKey(const Engine *e, int bg, int kind, u16 bgcnt, u32 dispcnt)
{
    return BgKeyT(e, bg, kind, bgcnt, dispcnt, 0);
}

/* BgKey for drawing, worked out again only when what it reads changed
 * (QuickAdd's hash of it differs): FNV-1a's 64-bit multiply a byte took a
 * sixth of drawing the opening's screens with pictures, every frame. Each
 * engine's BGs, under a lock (an engine is drawn by one thread at a time,
 * but the PC's tools may draw one besides). */
static struct {
    u64 quick, key;
    u8 kind, valid;
    u16 bgcnt;
} sKeyCache[2][4];
static volatile int sKeyCacheLock[2];

static u64 BgKeyCached(const Engine *e, int bg, int kind, u16 bgcnt, u32 dispcnt)
{
    int eng = e->isA ? 0 : 1;
    u64 quick = BgKeyT(e, bg, kind, bgcnt, dispcnt, 1), key;

    while (__atomic_test_and_set(&sKeyCacheLock[eng], __ATOMIC_ACQUIRE)) {
    }
    if (sKeyCache[eng][bg].valid && sKeyCache[eng][bg].quick == quick && sKeyCache[eng][bg].kind == (u8)kind &&
        sKeyCache[eng][bg].bgcnt == bgcnt) {
        key = sKeyCache[eng][bg].key;
        __atomic_clear(&sKeyCacheLock[eng], __ATOMIC_RELEASE);
        return key;
    }
    __atomic_clear(&sKeyCacheLock[eng], __ATOMIC_RELEASE);
    key = BgKey(e, bg, kind, bgcnt, dispcnt);
    while (__atomic_test_and_set(&sKeyCacheLock[eng], __ATOMIC_ACQUIRE)) {
    }
    sKeyCache[eng][bg].quick = quick;
    sKeyCache[eng][bg].key = key;
    sKeyCache[eng][bg].kind = (u8)kind;
    sKeyCache[eng][bg].bgcnt = bgcnt;
    sKeyCache[eng][bg].valid = 1;
    __atomic_clear(&sKeyCacheLock[eng], __ATOMIC_RELEASE);
    return key;
}

/* (wider canvas) each BG's hand-drawn picture, if there's one made where
 * the BG is now: of a text BG's pictures, the one made at the scroll
 * nearest its scroll now, less than a screen away (a picture of what's on
 * screen, not of another part of the map). */
#define ART_REST 8   /* pixels from where a picture was made that are still there */
static void LookUpArt(Engine *e, const int *kind, const u16 *bgcnt, u32 dispcnt)
{
    int bg;

    if (e->width != NITRO_WIDE_ART_W || NitroPort_WideArtCount() == 0) {
        return;
    }
    for (bg = 0; bg < 4; bg++) {
        u64 key;
        int hofs, vofs, full, moved = (e->movedBgs >> bg) & 1;
        const u16 *art;

        if (kind[bg] == BG_NONE || kind[bg] == BG_3D || !e->clip[bg] || (moved && kind[bg] != BG_TEXT) ||
            ((e->noArtBgs >> bg) & 1)) {
            continue;   /* (a BG the screen's parts move: its own pixels; NO_ART: no picture) */
        }
        key = BgKeyCached(e, bg, kind[bg], bgcnt[bg], dispcnt);
        if (key == 0) {
            continue;
        }
        if (kind[bg] == BG_TEXT) {
            int mapW = sTextSizes[bgcnt[bg] >> 14][0], mapH = sTextSizes[bgcnt[bg] >> 14][1];
            int curH = Rd16(e->io, 0x10 + bg * 4) & 0x1FF, curV = Rd16(e->io, 0x12 + bg * 4) & 0x1FF;
            int dx, dy;

            if (moved) {
                /* A BG the screen's parts move: a picture made right where
                 * it is (a capture of the screen as the parts lay it out,
                 * drawn on: the boxes' panel's edges, 2026-10-16), else its
                 * own pixels as the parts move them (scrolled elsewhere, the
                 * parts' columns are another picture's). */
                art = NitroPort_WideArtFindNear(key, curH, curV, mapW, mapH, 1, 1, &hofs, &vofs, &full);
                if (art == NULL) {
                    continue;
                }
                e->artDx[bg] = e->artDy[bg] = 0;
                e->artH[bg] = (short)hofs;
                e->artV[bg] = (short)vofs;
                e->artBands[bg] = 1;
                e->art[bg] = art;
                e->artRows[bg] = NitroPort_WideArtRows(art);
                e->artFull[bg] = (u8)(full & NITRO_WIDE_ART_FULL);
                e->artLoopBands[bg] = 0;
                continue;
            }
            art = NitroPort_WideArtFindNear(key, curH, curV, mapW, mapH, W, H, &hofs, &vofs, &full);
            if (art == NULL) {
                continue;
            }
            e->artH[bg] = (short)hofs;
            e->artV[bg] = (short)vofs;
            /* how far it has scrolled since, the shorter way round its map */
            dx = ((curH - hofs) % mapW + mapW) % mapW;
            dy = ((curV - vofs) % mapH + mapH) % mapH;
            e->artDx[bg] = (short)(dx >= mapW / 2 ? dx - mapW : dx);
            e->artDy[bg] = (short)(dy >= mapH / 2 ? dy - mapH : dy);
            /* Its bands while it's across where the picture was made (a
             * few pixels either way), or always for a strip that scrolls
             * round (_loop). Up and down doesn't matter (the running
             * scene's city bobs 13-22 pixels from its picture's place).
             * Elsewhere sideways, a whole picture is the whole layer, moved
             * with it: a Pokemon sliding in shows whole, not cut at the
             * DS's edge (2026-10-14), its slide widened so that it comes
             * in from the wide screen's edge: what the DS hides beyond its
             * edge, waiting to come in, stays hidden (Chimchar's hand
             * showed beside the DS's screen before he came in). A picture
             * of the bands only shows nothing there. */
            e->artBands[bg] = (u8)((full & NITRO_WIDE_ART_LOOP) ||
                                   (e->artDx[bg] >= -ART_REST && e->artDx[bg] <= ART_REST));
            if (!e->artBands[bg] && (full & NITRO_WIDE_ART_FULL)) {
                int left, right, moved = -e->artDx[bg], widened = moved;

                if (NitroPort_WideArtExtent(art, &left, &right)) {
                    widened = NitroPort_WideArtMovedOffset(moved, left, right);
                }
                e->artMoved[bg] = 1;
                e->artExact[bg] = (u8)(widened == moved);
                e->artDx[bg] = (short)-widened;
            }
        } else {
            art = NitroPort_WideArtFindNear(key, 0, 0, 512, 512, 0, 0, &hofs, &vofs, &full);
            if (art == NULL) {
                continue;
            }
        }
        e->art[bg] = art;
        e->artRows[bg] = NitroPort_WideArtRows(art);
        e->artFull[bg] = (u8)(full & NITRO_WIDE_ART_FULL);
        e->artLoopBands[bg] = (u8)(kind[bg] == BG_TEXT && (full & NITRO_WIDE_ART_LOOP) && !(full & NITRO_WIDE_ART_FULL));
        if (kind[bg] != BG_TEXT) {
            e->artBands[bg] = 1;
        }
    }
}

/* ---------------------------------------------------------------- OBJs */

/* (each engine's last picture drawn taller than the DS's: lines below
 * line 192 shown, where a sprite there would be; SetUpEngine) */
static int sEngineTall[2];

static const u8 sObjSize[3][4][2] = {
    { { 8, 8 }, { 16, 16 }, { 32, 32 }, { 64, 64 } },     /* square */
    { { 16, 8 }, { 32, 8 }, { 32, 16 }, { 64, 32 } },     /* wide */
    { { 8, 16 }, { 8, 32 }, { 16, 32 }, { 32, 64 } },     /* tall */
};

/* (GpuSignOf) Whether an OAM entry shows on any of a picture's lines (as
 * ReadObj places it: a tall field's lines from the DS's -top; picH lines). */
static int GpuSignObjShown(u16 a0, u16 a1, int top, int picH)
{
    int shape = (a0 >> 14) & 3, y = a0 & 0xFF, h, y0;

    if ((!(a0 & 0x100) && (a0 & 0x200)) || shape == 3) {
        return 0;   /* (hidden) */
    }
    h = sObjSize[shape][(a1 >> 14) & 3][1];
    if ((a0 & 0x100) && (a0 & 0x200)) {
        h *= 2;     /* (double size) */
    }
    if (top) {
        y0 = (y >= H && (y + h > 256 || y >= 256 - top) ? y - 256 : y) + top;
        return y0 < picH && y0 + h > 0;
    }
    return y < picH || y + h > 256;
}

/* An OBJ that shows, as OAM describes it, worked out once a frame. */
typedef struct Obj {
    s16 ox;                /* left edge, -256..255 */
    s16 stretch;           /* (moved by a screen's part) its edge column drawn on over this many pixels back
                            * to where it was: its first column left of it (> 0), its last right of it (< 0) */
    u8 oy;
    short oyTall;          /* (a tall field: Engine.top) its top line on the picture, signed: no wrapping */
    u8 w, h;
    u16 boxW, boxH;        /* doubled for double-size affine OBJs */
    u8 affine, hflip, vflip, bpp8;
    u8 mode;               /* 0 normal, 1 semi-transparent, 2 window, 3 bitmap */
    u8 mosaic;             /* OAM attribute 0, bit 12: the OBJ mosaic */
    u8 prio;
    u8 pal;
    u16 tile;
    s32 pa, pb, pc, pd;
    s16 mid2;              /* (Engine.squeeze) twice the x it's drawn narrower round: its sprite's middle */
} Obj;

/* (wider canvas) a group of OBJs' hand-drawn picture (see ObjGroups):
 * drawn into the OBJ layer where no OBJ is, at the group's priority. */
typedef struct ObjArt {
    const u16 *art;
    const u8 *rows;        /* (its rows with anything: NitroPort_WideArtRows) */
    short dx, dy;          /* how far the group has moved since its capture */
    u8 prio, full;
} ObjArt;
#define OBJ_ART_MAX 4

/* This frame's OBJs, and which of them are on each line (in OAM order). */
typedef struct ObjFrame {
    Obj obj[128];
    u8 count;
    u8 blends;             /* some are semi-transparent or bitmap OBJs */
    u8 hasMosaic;          /* some have OAM's mosaic bit */
    u8 artCount;
    ObjArt art[OBJ_ART_MAX];
    u8 onLine[HMAX][128];
    u8 lineCount[HMAX];
} ObjFrame;

/* OAM entry i as an Obj (its left edge on the canvas): FALSE if it's
 * hidden (or of the shape that doesn't exist). */
static BOOL ReadObj(const Engine *e, int i, Obj *obj)
{
    const u8 *o = e->oam + i * 8;
    u16 a0 = Rd16(o, 0), a1 = Rd16(o, 2), a2 = Rd16(o, 4);
    int shape = (a0 >> 14) & 3;

    if (!(a0 & 0x100) && (a0 & 0x200)) {
        return FALSE;                       /* hidden */
    }
    if (shape == 3) {
        return FALSE;
    }
    obj->affine = (a0 & 0x100) != 0;
    obj->stretch = 0;
    obj->w = sObjSize[shape][(a1 >> 14) & 3][0];
    obj->h = sObjSize[shape][(a1 >> 14) & 3][1];
    obj->boxW = obj->w;
    obj->boxH = obj->h;
    obj->pa = 256;
    obj->pb = 0;
    obj->pc = 0;
    obj->pd = 256;
    if (obj->affine) {
        int p = (a1 >> 9) & 0x1F;

        obj->pa = (s16)Rd16(e->oam, (u32)p * 32 + 6);
        obj->pb = (s16)Rd16(e->oam, (u32)p * 32 + 14);
        obj->pc = (s16)Rd16(e->oam, (u32)p * 32 + 22);
        obj->pd = (s16)Rd16(e->oam, (u32)p * 32 + 30);
        if (a0 & 0x200) {               /* double size */
            obj->boxW *= 2;
            obj->boxH *= 2;
        }
    }
    obj->oy = (u8)(a0 & 0xFF);
    if (e->top) {
        /* (a tall field's lines above the DS's: moved down by them. On
         * the DS one from y 192 comes round to the top only where it goes
         * past 256; one above 192 never does, however tall: its lines past
         * the DS's are below it here, not at the picture's top) */
        int y = a0 & 0xFF;

        obj->oyTall = (short)((y >= H && (y + obj->boxH > 256 || y >= 256 - e->top) ? y - 256 : y) + e->top);
        obj->oy = (u8)obj->oyTall;
    }
    obj->ox = (s16)(a1 & 0x1FF);
    /* (x 256-511 is left of the screen; on a wider canvas the first of
     * those are right of the DS's screen, where the canvas goes on) */
    if (obj->ox >= 256 + (e->width - W - e->origin)) {
        obj->ox -= 512;
    }
    if (e->nObjMove && !e->objsStay) {
        /* (over a window moved to an edge: with it) */
        int cx = obj->ox + obj->boxW / 2, cy = e->top ? obj->oyTall + obj->boxH / 2 : (obj->oy + obj->boxH / 2) & 255, k;

        for (k = 0; k < e->nObjMove; k++) {
            if (e->objMove[k].dy == 0 && cx >= e->objMove[k].x0 && cx < e->objMove[k].x1 &&
                cy >= e->objMove[k].y0 && cy < e->objMove[k].y1) {
                obj->ox += e->objMove[k].shift;
                if (e->objMove[k].stretch && !obj->affine && obj->mode != 2) {
                    obj->stretch = e->objMove[k].shift;
                }
                break;
            }
        }
        /* (a tall field: over a window moved to the picture's top or
         * bottom, with it; the window's x as the DS has it) */
        for (k = 0; k < e->nObjMove; k++) {
            if (e->objMove[k].dy != 0 && cx >= e->objMove[k].x0 && cx < e->objMove[k].x1 &&
                cy >= e->objMove[k].y0 && cy < e->objMove[k].y1) {
                obj->oyTall = (short)(obj->oyTall + e->objMove[k].dy);
                obj->oy = (u8)obj->oyTall;
                break;
            }
        }
    }
    obj->ox += e->origin;
    obj->hflip = !obj->affine && (a1 & 0x1000) != 0;
    obj->vflip = !obj->affine && (a1 & 0x2000) != 0;
    obj->bpp8 = (a0 & 0x2000) != 0;
    obj->mode = (a0 >> 10) & 3;
    obj->mosaic = (u8)((a0 & 0x1000) != 0);
    obj->tile = a2 & 0x3FF;
    obj->prio = (a2 >> 10) & 3;
    obj->pal = a2 >> 12;
    return TRUE;
}

static void SortObjs(const Engine *e, ObjFrame *f)
{
    int i, y;

    f->count = 0;
    f->blends = 0;
    f->hasMosaic = 0;
    f->artCount = 0;
    memset(f->lineCount, 0, sizeof(f->lineCount));
    for (i = 0; i < 128; i++) {
        Obj *obj = &f->obj[f->count];

        if (!ReadObj(e, i, obj)) {
            continue;
        }
        if (obj->ox >= e->width || obj->ox + obj->boxW <= 0) {
            continue;                       /* off the sides */
        }

        /* The lines it's on: (y - oy) & 255 < boxH. */
        if (e->top) {
            for (y = 0; y < e->height; y++) {
                if (y - obj->oyTall >= 0 && y - obj->oyTall < obj->boxH) {
                    f->onLine[y][f->lineCount[y]++] = f->count;
                }
            }
        } else {
            /* (its own lines alone, each line 256 apart: every line looked
             * at for each sprite was most of the setup, 2026-12-14) */
            int k;

            for (k = 0; k < obj->boxH && k < 256; k++) {
                for (y = (obj->oy + k) & 0xFF; y < e->height; y += 256) {
                    f->onLine[y][f->lineCount[y]++] = f->count;
                }
            }
        }
        if (obj->mode == 1 || obj->mode == 3) {
            f->blends = 1;
        }
        if (obj->mosaic) {
            f->hasMosaic = 1;
        }
        f->count++;
    }
    if (e->squeeze) {
        /* (Engine.squeeze) each sprite drawn narrower round its middle: the
         * OBJs touching or overlapping one another one sprite (a big
         * picture made of several), so its pieces stay together */
        u8 root[128];
        int j, k;

        for (i = 0; i < f->count; i++) {
            root[i] = (u8)i;
        }
        for (i = 0; i < f->count; i++) {
            const Obj *a = &f->obj[i];

            for (j = i + 1; j < f->count; j++) {
                const Obj *b = &f->obj[j];
                int ra, rb;

                if (a->mode == 2 || b->mode == 2 || a->ox > b->ox + b->boxW || b->ox > a->ox + a->boxW ||
                    a->oy > b->oy + b->boxH || b->oy > a->oy + a->boxH) {
                    continue;
                }
                for (ra = i; root[ra] != ra; ra = root[ra]) { }
                for (rb = j; root[rb] != rb; rb = root[rb]) { }
                if (ra != rb) {
                    root[ra > rb ? ra : rb] = (u8)(ra < rb ? ra : rb);
                }
            }
        }
        for (i = 0; i < f->count; i++) {
            int r, lo = 32767, hi = -32768;

            for (r = i; root[r] != r; r = root[r]) { }
            for (k = 0; k < f->count; k++) {
                int rk;

                for (rk = k; root[rk] != rk; rk = root[rk]) { }
                if (rk == r) {
                    if (f->obj[k].ox < lo) {
                        lo = f->obj[k].ox;
                    }
                    if (f->obj[k].ox + f->obj[k].boxW > hi) {
                        hi = f->obj[k].ox + f->obj[k].boxW;
                    }
                }
            }
            f->obj[i].mid2 = (s16)(lo + hi);
        }
    }
}

/* The address of an OBJ's pixel row in its graphics: a tile's row of 8
 * pixels (tx a multiple of 8), or for bitmap OBJs the pixel itself. */
static u32 ObjCharAddr(const Obj *obj, u32 dispcnt, int tx, int ty)
{
    if (obj->mode == 3) {
        if (dispcnt & 0x40) {       /* 1D */
            return (u32)obj->tile * ((dispcnt & 0x400000) ? 256u : 128u) + ((u32)ty * obj->w + (u32)tx) * 2;
        } else if (dispcnt & 0x20) {    /* 2D, 256 dots wide */
            return (u32)(obj->tile & 0x1F) * 0x10 + (u32)(obj->tile & ~0x1F) * 0x80 + ((u32)ty * 256 + (u32)tx) * 2;
        } else {                    /* 2D, 128 dots wide */
            return (u32)(obj->tile & 0x0F) * 0x10 + (u32)(obj->tile & ~0x0F) * 0x80 + ((u32)ty * 128 + (u32)tx) * 2;
        }
    } else {
        u32 addr;
        int tileX = tx >> 3, tileY = ty >> 3;

        if (dispcnt & 0x10) {       /* 1D character mapping */
            u32 unit = 32u << ((dispcnt >> 20) & 3);
            u32 n = (u32)(tileY * (obj->w >> 3) + tileX);

            addr = (u32)obj->tile * unit + n * (obj->bpp8 ? 64u : 32u);
        } else {                    /* 2D: 32 characters per row */
            addr = (u32)obj->tile * 32 + (u32)tileY * 1024 + (u32)tileX * (obj->bpp8 ? 64u : 32u);
        }
        return addr + (u32)(ty & 7) * (obj->bpp8 ? 8u : 4u);
    }
}

/* One pixel of an OBJ's graphics, at (tx, ty) in it: its colour | OPAQUE
 * and *alpha, or 0 where it's transparent. */
static u16 ObjPixel(const Engine *e, const Obj *obj, u32 dispcnt, int tx, int ty, int *alpha)
{
    u32 addr;

    *alpha = 16;
    if (obj->mode == 3) {                /* bitmap OBJ: 15-bit colour */
        u16 rgb = Rd16(e->objVram, ObjCharAddr(obj, dispcnt, tx, ty) & e->objMask);

        if (!(rgb & 0x8000) || obj->pal == 0) {
            return 0;
        }
        *alpha = obj->pal + 1;
        return rgb;
    }
    addr = ObjCharAddr(obj, dispcnt, tx & ~7, ty);
    if (obj->bpp8) {
        u32 index = e->objVram[(addr + (u32)(tx & 7)) & e->objMask];

        if (index == 0) {
            return 0;
        }
        return ((e->objExt != NULL && (dispcnt & 0x80000000))
                    ? PlttColor(e->objExt, ((u32)obj->pal << 8) | index)
                    : PlttColor(e->objPltt, index)) | OPAQUE;
    } else {
        u8 pair = e->objVram[(addr + (u32)((tx & 7) >> 1)) & e->objMask];
        u32 index = (tx & 1) ? (pair >> 4) : (pair & 0xF);

        if (index == 0) {
            return 0;
        }
        return PlttColor(e->objPltt, ((u32)obj->pal << 4) | index) | OPAQUE;
    }
}

/* ------------------------------------- the sprites the compositor draws */

static int BgTextBlank(const u8 *io, const u8 *vram, int bg);

/* (NitroRender2DSplit.gpuObjs) Whether engine A's sprites can be left out
 * of the picture, from its registers and OAM: all in front of everything,
 * as the compositor draws them over the picture. Without sprites shown,
 * they can (nothing to draw). A weather's (mode 2: NitroPort_GpuSprites):
 * a BG showing nothing doesn't count (the message box's once it's closed,
 * in front of the rain's drops), nor the BG left out as the place name
 * sign (signBg: drawn over them by the compositor, each sprite behind it
 * then). Nor the BG of a band the compositor draws (bandBg, gpuCircleOn 3:
 * the HM cut-in's; -1 none), shown inside the band alone: the sprites
 * behind it (a weather's drops) drawn by the compositor under the band,
 * those in front of it over it. A weather's, without the sign: sprites
 * behind every BG in front of the 3D (the text box's, over the rain's
 * drops) and in front of the 3D can be left out too, drawn under that
 * layer (the picture's over), when no alpha blending is on any of those
 * BGs (the DS would blend them with the sprites). *under (if not NULL):
 * 1 + the priority some are behind (NitroRender2DSplit.gpuObjsUnder), or
 * 0.
 * vram: the BGs' maps and tiles. */
static int GpuObjsOf(const u8 *io, const u8 *oam, int lines, const u8 *vram, int mode, int signBg, int bandBg,
                     int *under)
{
    u32 dispcnt = Rd32(io, 0);
    u16 bldcnt = Rd16(io, 0x50), winin = Rd16(io, 0x48), winout = Rd16(io, 0x4A);
    int bg, i, front = 3, behind = -1, prio3d = Rd16(io, 8) & 3, overMax = -1, overBlended = 0, anyUnder = 0;

    if (under != NULL) {
        *under = 0;
    }

    if (lines || (dispcnt & 0x8000) || ((dispcnt >> 16) & 3) != 1 || (dispcnt & 0x108) != 0x108) {
        return 0;   /* (an H-blank effect, the OBJ window, not the normal display, no 3D) */
    }
    if (!(dispcnt & 0x1000)) {
        return 1;
    }
    if (((bldcnt >> 6) & 3) != 0 && (bldcnt & 0x10)) {
        return 0;   /* (a colour effect on them) */
    }
    if (dispcnt & 0xE000) {
        if (!(winout & 0x10) || ((dispcnt & 0x2000) && !(winin & 0x10)) || ((dispcnt & 0x4000) && !(winin & 0x1000))) {
            return 0;   /* (a window hides them somewhere) */
        }
    }
    if (mode == 2 && signBg >= 1 && signBg <= 3 && (dispcnt & (0x100u << signBg))) {
        behind = Rd16(io, 8 + signBg * 2) & 3;   /* (each sprite behind the sign) */
    }
    for (bg = 0; bg < 4; bg++) {
        int prio = Rd16(io, 8 + bg * 2) & 3;

        if (mode == 2 && bg > 0 && (bg == signBg || BgTextBlank(io, vram, bg))) {
            continue;   /* (a weather's: the sign, or a BG showing nothing) */
        }
        if (bg > 0 && bg == bandBg) {
            overMax = prio > overMax ? prio : overMax;
            continue;   /* (the band's: the compositor draws them under it or over it) */
        }
        if (!(dispcnt & (0x100u << bg))) {
            continue;
        }
        if (prio < front) {
            front = prio;
        }
        if (bg > 0 && prio * 4 + bg < prio3d * 4) {
            /* (in front of the 3D: in the picture's over) */
            overMax = prio > overMax ? prio : overMax;
            if (((bldcnt >> 6) & 3) == 1 && (bldcnt & (1u << bg))) {
                overBlended = 1;
            }
        }
    }
    for (i = 0; i < 128; i++) {
        u16 a0 = Rd16(oam, (u32)i * 8), a2 = Rd16(oam, (u32)i * 8 + 4);
        int prio = (a2 >> 10) & 3;

        if ((!(a0 & 0x100) && (a0 & 0x200)) || (a0 >> 14) == 3) {
            continue;   /* (hidden) */
        }
        if ((a0 & 0x100) || (a0 & 0x1000) || ((a0 >> 10) & 3) != 0 || (behind >= 0 && prio <= behind)) {
            return 0;   /* (affine, mosaic, not a normal one; or in front of the sign) */
        }
        if (prio > front && (mode != 2 || behind >= 0 || overBlended || bandBg >= 0 || overMax < 0 ||
                             prio <= overMax || prio > prio3d)) {
            return 0;   /* (behind a BG: not a weather's behind all those in front of the 3D alone, and in front of it) */
        }
        if (overMax >= 0 && prio > overMax) {
            anyUnder = 1;
        }
    }
    if (under != NULL && anyUnder) {
        *under = 1 + overMax;
    }
    return 1;
}

/* (a sprite's OAM, but where it is: which it is, to find it again) */
static u32 GpuObjKey(const u8 *o)
{
    return ((u32)(Rd16(o, 0) & 0xFF00) << 16) | ((u32)(Rd16(o, 2) & 0xF000) << 4) | Rd16(o, 4);
}

/* (EngineSmallSignature, MakeGpuObjs) A key into keys, sorted, each once:
 * the count after. */
static int AddObjKey(u32 *keys, int n, u32 key)
{
    int j;

    for (j = n; j > 0 && keys[j - 1] > key; j--) {
    }
    if (j > 0 && keys[j - 1] == key) {
        return n;
    }
    memmove(&keys[j + 1], &keys[j], (size_t)(n - j) * sizeof(keys[0]));
    keys[j] = key;
    return n + 1;
}

static u32 ObjKeysHash(const u32 *keys, int n)
{
    u32 h = 0x0B15u;
    int i;

    for (i = 0; i < n; i++) {
        h = (h ^ keys[i]) * 16777619u;
    }
    return h;
}

/* (MakeGpuObjs) What the sprites engine A's last picture left out show:
 * their keys, sorted (the compositor has a picture of each), hashed. */
static struct {
    int valid, n;
    u32 keys[128];
    u32 hash;
} sObjKeysMade;

/* OAM entry i as a sprite the compositor draws (its atlas place not set):
 * FALSE if it's hidden, or (onPicture) off the picture. */
static BOOL GpuObjPlace(const Engine *e, int i, Obj *obj, NitroGpuObj *out, BOOL onPicture)
{
    const u8 *o = e->oam + i * 8;
    int y;

    if (!ReadObj(e, i, obj) || (onPicture && (obj->ox >= e->width || obj->ox + obj->boxW <= 0))) {
        return FALSE;
    }
    if (e->top) {
        y = obj->oyTall;
    } else {
        y = obj->oy + obj->boxH > 256 ? obj->oy - 256 : obj->oy;   /* (the DS's lines wrap round 256) */
    }
    if (onPicture && (y >= e->height || y + obj->boxH <= 0)) {
        return FALSE;
    }
    memset(out, 0, sizeof(*out));
    out->key = GpuObjKey(o);
    out->x = obj->ox;
    out->y = (short)y;
    out->rawX = (short)(Rd16(o, 2) & 0x1FF);
    out->rawY = (short)(Rd16(o, 0) & 0xFF);
    out->w = obj->w;
    out->h = obj->h;
    out->hflip = obj->hflip;
    out->vflip = obj->vflip;
    return TRUE;
}

/* (the canvas the last picture that left the sprites out had: for
 * NitroPort_Render2DObjPlaces, on the game's thread) */
static struct {
    volatile int valid;
    int width, origin, top, height;
} sGpuObjCanvas;
/* (a picture couldn't leave them out after all, as the registers said it
 * could: their places count as a change again, till they're not asked for) */
static int sGpuObjsRefused;

/* (GpuBgRowsOf) Whether the sprites are asked to be left out of the picture
 * and haven't been refused: the compositor draws them, in front of it all. */
static int GpuBandObjsOut(const NitroRender2DSplit *split)
{
    return split->gpuObjs && split->gpuObj != NULL && split->gpuObjAtlas != NULL && !split->stretch && !sGpuObjsRefused;
}

/* The sprites into split->gpuObj, back to front, their pixels into the
 * atlas (each picture once, a pixel apart, in shelves): FALSE if they
 * don't fit. Those off the picture too (one sliding on from beyond it
 * shows where it is in a later frame, the picture not drawn again for
 * that); none with the sprites' layer off. */
static BOOL MakeGpuObjs(const Engine *e, u32 dispcnt, NitroRender2DSplit *split)
{
    struct {
        u32 art;
        u16 ax, ay;
    } seen[NITRO_GPU_OBJ_MAX];
    u8 prioOf[NITRO_GPU_OBJ_MAX];
    int nSeen = 0, n = 0, i, j, shelfX = 0, shelfY = 0, shelfH = 0;
    u16 *atlas = split->gpuObjAtlas;

    memset(atlas, 0, (size_t)NITRO_GPU_OBJ_ATLAS_W * NITRO_GPU_OBJ_ATLAS_H * sizeof(u16));
    for (i = 0; i < 128 && (dispcnt & 0x1000); i++) {
        NitroGpuObj *g = &split->gpuObj[n];
        Obj obj;
        u32 art;
        int k, tx, ty;

        if (!GpuObjPlace(e, i, &obj, g, FALSE)) {
            continue;
        }
        art = (u32)obj.tile | ((u32)obj.pal << 10) | ((u32)obj.bpp8 << 14) | ((u32)(obj.w / 8) << 15) |
              ((u32)(obj.h / 8) << 19);
        for (k = 0; k < nSeen && seen[k].art != art; k++) {
        }
        if (k == nSeen) {
            if (shelfX + obj.w > NITRO_GPU_OBJ_ATLAS_W) {
                shelfX = 0;
                shelfY += shelfH + 1;
                shelfH = 0;
            }
            if (shelfY + obj.h > NITRO_GPU_OBJ_ATLAS_H) {
                return FALSE;
            }
            seen[k].art = art;
            seen[k].ax = (u16)shelfX;
            seen[k].ay = (u16)shelfY;
            for (ty = 0; ty < obj.h; ty++) {
                u16 *row = atlas + (shelfY + ty) * NITRO_GPU_OBJ_ATLAS_W + shelfX;

                for (tx = 0; tx < obj.w; tx++) {
                    int alpha;
                    u16 c = ObjPixel(e, &obj, dispcnt, tx, ty, &alpha);

                    row[tx] = c ? (u16)(((c & 31) << 11) | (((c >> 5) & 31) << 6) | (((c >> 10) & 31) << 1) | 1) : 0;
                }
            }
            shelfX += obj.w + 1;
            if (obj.h > shelfH) {
                shelfH = obj.h;
            }
            nSeen++;
        }
        g->ax = seen[k].ax;
        g->ay = seen[k].ay;
        prioOf[n] = obj.prio;
        n++;
    }
    /* back to front: the DS's lower priorities in front, and of one
     * priority the first in OAM (an insertion sort: of one priority, the
     * last in OAM first) */
    for (i = 1; i < n; i++) {
        NitroGpuObj g = split->gpuObj[i];
        u8 p = prioOf[i];

        for (j = i; j > 0 && prioOf[j - 1] <= p; j--) {
            split->gpuObj[j] = split->gpuObj[j - 1];
            prioOf[j] = prioOf[j - 1];
        }
        split->gpuObj[j] = g;
        prioOf[j] = p;
    }
    split->gpuObjCount = n;
    /* (what they show, for the change check: EngineSmallSignature) */
    sObjKeysMade.n = 0;
    for (i = 0; i < n; i++) {
        sObjKeysMade.n = AddObjKey(sObjKeysMade.keys, sObjKeysMade.n, split->gpuObj[i].key);
    }
    sObjKeysMade.hash = ObjKeysHash(sObjKeysMade.keys, sObjKeysMade.n);
    sObjKeysMade.valid = 1;
    return TRUE;
}

static uint64_t sObjTicks[2];   /* (NitroPort_Render2DTimes, below) */
static uint64_t ClockNow(void);
/* (DrawChanged, below: Render asked for the sprites alone, DrawEngineT
 * stopping once they're left out, and whether it did) */
static int sObjsOnly[2], sObjsOnlyDone[2];
/* (DrawChanged) The last picture drawn whole with its sprites left out: its
 * layers, what it was drawn from but the sprites, its lines' 3D scrolls */
static struct {
    int valid;
    u16 *under, *over;
    u32 small, vram;
    int scroll3dLines;
    short scroll3dLine[192];
} sPicture[2];
/* (drawing a picture: NitroRender2DSplit.gpuObjs) The sprites left out of
 * it, when they can be: TRUE then, with them in split. */
static BOOL GpuObjsLeaveOut(const Engine *e, const ObjFrame *f, u32 dispcnt, NitroRender2DSplit *split)
{
    int under = 0;

    if (e->isA && !split->gpuObjs) {
        __atomic_store_n(&sGpuObjCanvas.valid, 0, __ATOMIC_RELEASE);   /* (not asked for: no places) */
    }
    if (e->isA) {
        sObjKeysMade.valid = 0;   /* (made again below, if they're left out) */
    }
    /* (a weather's tried again each picture: it goes on for minutes, one
     * that couldn't be left out a while ago may be now) */
    if (!split->gpuObjs || split->gpuObj == NULL || split->gpuObjAtlas == NULL || !e->isA || !split->has3d ||
        e->squeeze || (sGpuObjsRefused && split->gpuObjs != 2) ||
        !GpuObjsOf(e->io, e->oam, e->lines != NULL, e->bgVram, split->gpuObjs,
                   split->gpuSignLeftOut ? __builtin_ctz((unsigned)split->gpuSignLeftOut) : -1, e->rowsBg, &under)) {
        return FALSE;
    }
    uint64_t objStart = ClockNow();
    BOOL made = (e->nObjMove == 0 || e->objsStay) && f->artCount == 0 && MakeGpuObjs(e, dispcnt, split);

    __atomic_fetch_add(&sObjTicks[0], ClockNow() - objStart, __ATOMIC_RELAXED);
    if (!made) {
        sGpuObjsRefused = 1;
        split->gpuObjCount = 0;
        return FALSE;
    }
    if (split->gpuObjs == 2) {
        sGpuObjsRefused = 0;   /* (a weather's left out again: their places not a change again) */
    }
    /* (any behind a band's BG the compositor draws, or behind the BGs in
     * front of the 3D: under that layer) */
    split->gpuObjsUnder = under;
    split->gpuObjsLeftOut = 1;
    sGpuObjCanvas.width = e->width;
    sGpuObjCanvas.origin = e->origin;
    sGpuObjCanvas.top = e->top;
    sGpuObjCanvas.height = e->height;
    __atomic_store_n(&sGpuObjCanvas.valid, 1, __ATOMIC_RELEASE);
    return TRUE;
}

/* (NitroPort_SetOamMoves) What the game told of each OAM entry, as it last
 * handed OAM over. */
static uint8_t sOamMoveTold[128];
static int16_t sOamMoveX[128], sOamMoveY[128];

void NitroPort_SetOamMoves(const uint8_t told[128], const int16_t dx[128], const int16_t dy[128])
{
    memcpy(sOamMoveTold, told, sizeof(sOamMoveTold));
    memcpy(sOamMoveX, dx, sizeof(sOamMoveX));
    memcpy(sOamMoveY, dy, sizeof(sOamMoveY));
}

int NitroPort_Render2DObjPlaces(int engine, NitroGpuObj *out, int max)
{
    Engine e;
    Obj obj;
    int i, n = 0;

    if (engine != 0 || !__atomic_load_n(&sGpuObjCanvas.valid, __ATOMIC_ACQUIRE)) {
        return -1;
    }
    if (!(Rd32(NitroPort_IoReg, 0) & 0x1000)) {
        return 0;   /* (the sprites' layer off) */
    }
    memset(&e, 0, sizeof(e));
    e.oam = NitroPort_Oam;
    e.isA = TRUE;
    e.width = sGpuObjCanvas.width;
    e.origin = sGpuObjCanvas.origin;
    e.top = sGpuObjCanvas.top;
    e.height = sGpuObjCanvas.height;
    for (i = 0; i < 128 && n < max; i++) {
        if (GpuObjPlace(&e, i, &obj, &out[n], TRUE)) {
            if (sOamMoveTold[i] == 1 || sOamMoveTold[i] == 2) {
                out[n].moved = sOamMoveTold[i];
                out[n].mdx = sOamMoveTold[i] == 1 ? sOamMoveX[i] : 0;
                out[n].mdy = sOamMoveTold[i] == 1 ? sOamMoveY[i] : 0;
            }
            n++;
        }
    }
    return n;
}

/* (NitroPort_GpuObjsBetween) The nearest sprite of o's key in a list (at
 * most 96 pixels across, 32 down: OAM's x round 512, its y round 256),
 * and how far from o: -1 if none. */
static int NearestGpuObj(const NitroGpuObj *o, const NitroGpuObj *list, int n, int *dx, int *dy, int *cost)
{
    int i, best = -1;

    for (i = 0; i < n; i++) {
        int ddx = ((list[i].rawX - o->rawX + 256) & 511) - 256, ddy = ((list[i].rawY - o->rawY + 128) & 255) - 128;
        int c = (ddx < 0 ? -ddx : ddx) + 4 * (ddy < 0 ? -ddy : ddy);

        if (list[i].key != o->key || list[i].moved != o->moved || ddx > 96 || ddx < -96 || ddy > 32 || ddy < -32 ||
            (best >= 0 && c >= *cost)) {
            continue;
        }
        best = i;
        *cost = c;
        *dx = ddx;
        *dy = ddy;
    }
    return best;
}

/* (NitroPort_GpuObjsBetween) The usual move of a list's sprites of a key
 * whose moves the game told (NitroGpuObj.moved 1: their middle one, each
 * way): 0, 0 when none was. */
static void TypicalToldMove(const NitroGpuObj *list, int n, uint32_t key, int *mx, int *my)
{
    short xs[NITRO_GPU_OBJ_MAX], ys[NITRO_GPU_OBJ_MAX];
    int i, j, c = 0;

    for (i = 0; i < n && c < NITRO_GPU_OBJ_MAX; i++) {
        if (list[i].moved == 1 && list[i].key == key) {
            /* (in order as they come: an insertion each way) */
            for (j = c; j > 0 && xs[j - 1] > list[i].mdx; j--) {
                xs[j] = xs[j - 1];
            }
            xs[j] = list[i].mdx;
            for (j = c; j > 0 && ys[j - 1] > list[i].mdy; j--) {
                ys[j] = ys[j - 1];
            }
            ys[j] = list[i].mdy;
            c++;
        }
    }
    *mx = c ? xs[c / 2] : 0;
    *my = c ? ys[c / 2] : 0;
}

int NitroPort_GpuObjsBetween(const NitroGpuObj *before, int nBefore, const NitroGpuObj *after, int nAfter,
                             NitroGpuObj *out, int max)
{
    /* each sprite's partner in the other frame (-1: none), and each kind's
     * usual move (the wind's streaks all blow one way) */
    short partnerOf[NITRO_GPU_OBJ_MAX], partnerIn[NITRO_GPU_OBJ_MAX];
    struct {
        u32 key;
        short dx, dy;
        int votes;
    } moves[NITRO_GPU_OBJ_MAX];
    int nMoves = 0, i, j, k, p, n = 0;

    if (nAfter > NITRO_GPU_OBJ_MAX) {
        nAfter = NITRO_GPU_OBJ_MAX;
    }
    if (nBefore > NITRO_GPU_OBJ_MAX) {
        nBefore = NITRO_GPU_OBJ_MAX;
    }
    for (j = 0; j < nAfter; j++) {
        partnerIn[j] = -1;
    }
    for (i = 0; i < nBefore; i++) {
        int dx = 0, dy = 0, cost = 0, back, bdx, bdy, bcost = 0;

        partnerOf[i] = -1;
        if (before[i].moved) {
            continue;   /* (its move told: drawn from after's, below) */
        }
        j = NearestGpuObj(&before[i], after, nAfter, &dx, &dy, &cost);
        if (j < 0) {
            continue;
        }
        /* (each the other's nearest: one leaving, another of its kind
         * coming on, aren't one moving) */
        back = NearestGpuObj(&after[j], before, nBefore, &bdx, &bdy, &bcost);
        if (back != i && bcost < cost) {
            continue;
        }
        partnerOf[i] = (short)j;
        partnerIn[j] = (short)i;
        for (k = 0; k < nMoves && !(moves[k].key == before[i].key && moves[k].dx == dx && moves[k].dy == dy); k++) {
        }
        if (k == nMoves) {
            moves[k].key = before[i].key;
            moves[k].dx = (short)dx;
            moves[k].dy = (short)dy;
            moves[k].votes = 0;
            nMoves++;
        }
        moves[k].votes++;
    }
    /* (one whose picture changed between them, an animation's next frame:
     * the nearest of its size left over in after, at most 32 pixels across
     * and 16 down, its picture then, each the other's nearest of those) */
    for (i = 0; i < nBefore; i++) {
        int best = -1, bestCost = 0, dx, dy, c;

        if (partnerOf[i] >= 0 || before[i].moved) {
            continue;
        }
        for (j = 0; j < nAfter; j++) {
            dx = ((after[j].rawX - before[i].rawX + 256) & 511) - 256;
            dy = ((after[j].rawY - before[i].rawY + 128) & 255) - 128;
            c = (dx < 0 ? -dx : dx) + 4 * (dy < 0 ? -dy : dy);
            if (partnerIn[j] >= 0 || after[j].moved || after[j].w != before[i].w || after[j].h != before[i].h || dx > 32 || dx < -32 ||
                dy > 16 || dy < -16 || (best >= 0 && c >= bestCost)) {
                continue;
            }
            best = j;
            bestCost = c;
        }
        if (best < 0) {
            continue;
        }
        for (k = 0; k < nBefore; k++) {
            if (k == i || partnerOf[k] >= 0 || before[k].moved || before[k].w != before[i].w || before[k].h != before[i].h) {
                continue;
            }
            dx = ((after[best].rawX - before[k].rawX + 256) & 511) - 256;
            dy = ((after[best].rawY - before[k].rawY + 128) & 255) - 128;
            if (dx <= 32 && dx >= -32 && dy <= 16 && dy >= -16 && (dx < 0 ? -dx : dx) + 4 * (dy < 0 ? -dy : dy) < bestCost) {
                break;
            }
        }
        if (k == nBefore) {
            partnerOf[i] = (short)best;
            partnerIn[best] = (short)i;
        }
    }
    /* back to front: of each priority (the DS's lowest first), the last in
     * OAM first; those coming on behind those already there */
    for (p = 3; p >= 0; p--) {
        for (k = 0; k < 2; k++) {
            const NitroGpuObj *list = k == 0 ? after : before;
            int count = k == 0 ? nAfter : nBefore;

            for (i = count - 1; i >= 0 && n < max; i--) {
                const NitroGpuObj *o = &list[i];
                int dx = 0, dy = 0, m, best = -1;

                if ((int)((o->key >> 10) & 3) != p || (k == 0 && nBefore >= 0 && partnerIn[i] >= 0)) {
                    continue;
                }
                if (k == 0 && nBefore < 0) {
                    out[n++] = *o;   /* (no frame before: as it is) */
                    continue;
                }
                if (o->moved) {
                    /* (told of, a weather's drop: half its move back, one
                     * just come on half its kind's usual move; the frame
                     * before's not drawn, each its own move on in after's) */
                    if (k == 0) {
                        int mx = o->mdx, my = o->mdy;

                        if (o->moved == 2) {
                            TypicalToldMove(after, nAfter, o->key, &mx, &my);
                        }
                        out[n] = *o;
                        out[n].x = (short)(o->x - mx / 2);
                        out[n].y = (short)(o->y - my / 2);
                        n++;
                    }
                    continue;
                }
                if (k == 1 && partnerOf[i] >= 0) {
                    const NitroGpuObj *a = &after[partnerOf[i]];

                    dx = ((a->rawX - o->rawX + 256) & 511) - 256;
                    dy = ((a->rawY - o->rawY + 128) & 255) - 128;
                    if (a->key != o->key) {
                        /* (its picture changed: the newer one, as the
                         * picture shown with it has) */
                        out[n] = *a;
                        out[n].x = (short)(o->x + dx / 2);
                        out[n].y = (short)(o->y + dy / 2);
                        n++;
                        continue;
                    }
                } else {
                    /* (on its own: going off, or just come on; moved as
                     * most of its kind, if they move, half of that) */
                    for (m = 0; m < nMoves; m++) {
                        if (moves[m].key == o->key && (best < 0 || moves[m].votes > moves[best].votes)) {
                            best = m;
                        }
                    }
                    if (best < 0) {
                        if (k == 0) {
                            continue;   /* (just come on: not yet) */
                        }
                    } else {
                        dx = k == 0 ? -moves[best].dx : moves[best].dx;
                        dy = k == 0 ? -moves[best].dy : moves[best].dy;
                    }
                }
                out[n] = *o;
                out[n].x = (short)(o->x + dx / 2);
                out[n].y = (short)(o->y + dy / 2);
                n++;
            }
        }
    }
    return n;
}

/* ---------------------------------------------- OBJ groups' hand-drawn art */

/* The OBJs are put in groups for wide art (nitro_port_wideart.h): those of
 * one priority and one palette (the 8-bit ones of a priority together); a
 * scene's sprite background (the intro's strip behind the Pokemon) is
 * usually one, the sprites in front of it others. The window and bitmap
 * OBJs aren't in any. */
static inline int ObjGroupOf(const Obj *obj)
{
    return (obj->prio << 5) | (obj->bpp8 ? 16 : obj->pal);
}

/* A fingerprint of an OBJ's first tile (its pixels): which of a group's
 * OBJs its position is taken from. */
static u64 ObjFirstTile(const Engine *e, const Obj *obj, u32 dispcnt)
{
    u32 addr = ObjCharAddr(obj, dispcnt, 0, 0) & e->objMask & ~3u, k;
    u64 h = KEY_START;

    for (k = 0; k < (obj->bpp8 ? 64u : 32u); k += 4) {
        h = (h ^ Rd32(e->objVram, (addr + k) & e->objMask)) * 0x100000001b3ull;
    }
    return h;
}

/* The OBJ groups shown (all of OAM's, on screen or not): each one's key and
 * where it is. The key is a fingerprint of the tiles its OBJs use (each
 * once, in VRAM's order: their pixels, not where they are) and its
 * palette: so not of how many OBJs show them, nor their shapes or places
 * (a strip of sprites scrolling round, its sprites cut differently as they
 * go, keeps its key). Where it is: the position (OAM's x 0-511, y 0-255)
 * of the OBJ whose first tile has the smallest fingerprint, the first of
 * those. */
static int ObjGroups(const Engine *e, u32 dispcnt, NitroObjGroup *out, int max)
{
    struct {
        u64 anchor;
        u16 count, x, y;
    } g[128];
    s8 groupOf[128];
    u32 used[0x40000 / 32 / 32];   /* the 32-byte tile units used, of OBJ VRAM */
    int i, k, n = 0;

    memset(g, 0, sizeof(g));
    for (i = 0; i < 128; i++) {
        Obj obj;
        u64 h;

        groupOf[i] = -1;
        if (!ReadObj(e, i, &obj) || obj.mode >= 2) {
            continue;
        }
        k = ObjGroupOf(&obj);
        groupOf[i] = (s8)k;
        h = ObjFirstTile(e, &obj, dispcnt);
        if (g[k].count == 0 || h < g[k].anchor) {
            g[k].anchor = h;
            g[k].x = Rd16(e->oam, (u32)i * 8 + 2) & 0x1FF;
            g[k].y = Rd16(e->oam, (u32)i * 8) & 0xFF;
        }
        g[k].count++;
    }
    for (k = 0; k < 128 && n < max; k++) {
        u64 key;
        u32 units = (e->objMask + 1) / 32, u, c;

        if (g[k].count == 0) {
            continue;
        }
        /* the tiles its OBJs use */
        memset(used, 0, sizeof(used));
        for (i = 0; i < 128; i++) {
            Obj obj;
            int tx, ty;

            if (groupOf[i] != k || !ReadObj(e, i, &obj)) {
                continue;
            }
            for (ty = 0; ty < obj.h; ty += 8) {
                for (tx = 0; tx < obj.w; tx += 8) {
                    u = (ObjCharAddr(&obj, dispcnt, tx, ty) & e->objMask) >> 5;
                    used[u >> 5] |= 1u << (u & 31);
                    if (obj.bpp8 && u + 1 < units) {
                        used[(u + 1) >> 5] |= 1u << ((u + 1) & 31);
                    }
                }
            }
        }
        key = KeyAdd(KEY_START, 0x4F420000u | (u32)(k >> 5));   /* "OB", the priority */
        for (u = 0; u < units; u++) {
            if (used[u >> 5] == 0) {
                u += 31;
                continue;
            }
            if (used[u >> 5] & (1u << (u & 31))) {
                for (c = 0; c < 32; c += 4) {
                    key = (key ^ Rd32(e->objVram, u * 32 + c)) * 0x100000001b3ull;
                }
            }
        }
        /* its colours */
        if (!(k & 16)) {
            for (c = 0; c < 16; c++) {
                key = (key ^ PlttColor(e->objPltt, ((u32)(k & 15) << 4) | c)) * 0x100000001b3ull;
            }
        } else {
            for (c = 0; c < 256; c++) {
                key = (key ^ PlttColor(e->objPltt, c)) * 0x100000001b3ull;
            }
        }
        out[n].key = key ? key : 1;
        out[n].group = k;
        out[n].prio = k >> 5;
        out[n].x = g[k].x;
        out[n].y = g[k].y;
        out[n].count = g[k].count;
        n++;
    }
    return n;
}

/* (wider canvas) the OBJ groups' hand-drawn pictures, if there are any (all
 * groups', or only's: -1 for all). */
static void LookUpObjArt(const Engine *e, ObjFrame *f, u32 dispcnt, int only)
{
    NitroObjGroup groups[32];
    int n, i;

    f->artCount = 0;
    if (e->width != NITRO_WIDE_ART_W || NitroPort_WideArtCount() == 0 || !(dispcnt & 0x1000) || e->objsMoved) {
        return;   /* (sprites the screen's parts move: themselves) */
    }
    n = ObjGroups(e, dispcnt, groups, 32);
    for (i = 0; i < n && f->artCount < OBJ_ART_MAX; i++) {
        int x, y, full, dx, dy;
        const u16 *art;
        ObjArt *a;

        if (only >= 0 && groups[i].group != only) {
            continue;
        }
        art = NitroPort_WideArtFindNear(groups[i].key, groups[i].x, groups[i].y, 512, 256, 0, 0, &x, &y, &full);
        if (art == NULL) {
            continue;
        }
        dx = (groups[i].x - x + 512) & 511;
        dy = (groups[i].y - y + 256) & 255;
        a = &f->art[f->artCount++];
        a->art = art;
        a->rows = NitroPort_WideArtRows(art);
        a->dx = (short)(dx >= 256 ? dx - 512 : dx);
        a->dy = (short)(dy >= 128 ? dy - 256 : dy);
        a->prio = (u8)groups[i].prio;
        a->full = (u8)(full & NITRO_WIDE_ART_FULL);
    }
}

/* Put one OBJ pixel on the line (lower-numbered OBJs, drawn first, stay in
 * front; the window OBJs only mark the OBJ window). */
static inline void PutObjPixel(const Obj *obj, ObjLine *out, int x, u16 rgb, int alpha)
{
    if (obj->mode == 2) {
        out->window[x] = 1;
        return;
    }
    out->color[x] = rgb | OPAQUE;
    out->prio[x] = obj->prio;
    out->prios |= (u8)(1 << obj->prio);
    out->semi[x] = obj->mode == 1;
    out->alpha[x] = (u8)alpha;
    out->mosaic[x] = obj->mosaic;
}

/* (NitroPort_Render2DSmoothObjs) */
static volatile int sSmoothObjs[2];

void NitroPort_Render2DSmoothObjs(int engine, int on)
{
    __atomic_store_n(&sSmoothObjs[engine ? 1 : 0], on ? 1 : 0, __ATOMIC_RELEASE);
}

/* An affine OBJ's pixel drawn smoothly: (u, v) where its middle falls in
 * the OBJ's texels, in 256ths, from the top-left texel's middle; the four
 * texels round it blended by how near each is, the clear ones left out (a
 * pixel mostly clear: clear). 0: clear. */
static u16 SmoothObjPixel(const Engine *e, const Obj *obj, u32 dispcnt, s32 u, s32 v, int *alpha)
{
    int tx = u >> 8, ty = v >> 8, ax = u & 255, ay = v & 255, k, weights = 0, a = 16, best = 0;
    u32 r = 0, g = 0, b = 0;

    for (k = 0; k < 4; k++) {
        int px = tx + (k & 1), py = ty + (k >> 1);
        int weight = ((k & 1) ? ax : 256 - ax) * ((k >> 1) ? ay : 256 - ay);
        int texelAlpha;
        u16 c;

        if (weight == 0 || px < 0 || py < 0 || px >= obj->w || py >= obj->h) {
            continue;
        }
        c = ObjPixel(e, obj, dispcnt, px, py, &texelAlpha);
        if (c == 0) {
            continue;
        }
        if (weight > best) {
            best = weight;   /* (a bitmap OBJ's alpha: the nearest shown texel's) */
            a = texelAlpha;
        }
        weights += weight;
        r += (u32)(c & 31) * (u32)weight;
        g += (u32)((c >> 5) & 31) * (u32)weight;
        b += (u32)((c >> 10) & 31) * (u32)weight;
    }
    *alpha = a;
    if (weights * 2 < 256 * 256) {
        return 0;
    }
    r = (r + (u32)weights / 2) / (u32)weights;
    g = (g + (u32)weights / 2) / (u32)weights;
    b = (b + (u32)weights / 2) / (u32)weights;
    return (u16)(r | (g << 5) | (b << 10) | OPAQUE);
}

/* The OBJ layer's line; returns whether any OBJ is on it. */
static BOOL DrawObjs(const Engine *e, const ObjFrame *f, u32 dispcnt, int y, ObjLine *out)
{
    int smooth = __atomic_load_n(&sSmoothObjs[e->isA ? 0 : 1], __ATOMIC_ACQUIRE);

    u16 sprites[WMAX];
    int k;
    /* (the MOSAIC register: the BG mosaic's size in bits 0-7, the OBJ
     * mosaic's in 8-15; each 0-15, one more pixel a block) */
    u16 mreg = Rd16(e->io, 0x4C);
    int mw = (mreg >> 8) & 15, mh = (mreg >> 12) & 15;
    int my = (mw && mh) ? y - y % (mh + 1) : y;   /* (the mosaic block's top line) */
    int x;

    if (!(dispcnt & 0x1000) || (f->lineCount[y] == 0 && f->artCount == 0)) {
        return FALSE;
    }
    memset(out->color, 0, (size_t)e->width * sizeof(out->color[0]));
    memset(out->window, 0, (size_t)e->width);
    memset(out->mosaic, 0, (size_t)e->width);
    out->prios = 0;
    out->x0 = (short)e->width;
    out->x1 = 0;

    for (k = 0; k < f->lineCount[y]; k++) {
        const Obj *obj = &f->obj[f->onLine[y][k]];
        int oy = (obj->mosaic && mh) ? my : y;
        int ly = e->top ? oy - obj->oyTall : (oy - obj->oy) & 0xFF;
        int sx = obj->ox < 0 ? -obj->ox : 0;
        int end = obj->ox + obj->boxW > e->width ? e->width - obj->ox : obj->boxW;

        if (obj->ox + sx < out->x0) {
            out->x0 = (short)(obj->ox + sx);
        }
        if (obj->ox + end > out->x1) {
            out->x1 = (short)(obj->ox + end);
        }

        if (e->squeeze && obj->mode != 2) {
            /* (Engine.squeeze) its sprite 4/5 as wide round the sprite's
             * middle (window OBJs stretch with the windows): each pixel's
             * middle 5/4 as far from it, in 1/256 pixels; through its
             * matrix if it has one */
            s32 dy = ly - obj->boxH / 2;
            s32 mid = obj->mid2 * 128;
            int x0 = (int)((mid + (obj->ox * 256 - mid) * 4 / 5) >> 8);
            int x1 = (int)((mid + ((obj->ox + obj->boxW) * 256 - mid) * 4 / 5 + 255) >> 8);
            int x;

            if (x0 < 0) {
                x0 = 0;
            }
            if (x1 > e->width) {
                x1 = e->width;
            }
            if (x0 < out->x0) {
                out->x0 = (short)x0;
            }
            if (x1 > out->x1) {
                out->x1 = (short)x1;
            }
            for (x = x0; x < x1; x++) {
                s32 rel = mid + (x * 256 + 128 - mid) * 5 / 4 - 128 - obj->ox * 256;
                int tx, ty, alpha;
                u16 rgb;

                if (out->color[x] & OPAQUE) {
                    continue;
                }
                if (obj->affine) {
                    s32 dx = rel - (obj->boxW / 2) * 256;
                    s32 fx = ((obj->pa * dx) >> 8) + obj->pb * dy;
                    s32 fy = ((obj->pc * dx) >> 8) + obj->pd * dy;

                    tx = (fx >> 8) + obj->w / 2;
                    ty = (fy >> 8) + obj->h / 2;
                } else {
                    tx = rel >> 8;
                    ty = ly;
                    if (obj->hflip) {
                        tx = obj->w - 1 - tx;
                    }
                    if (obj->vflip) {
                        ty = obj->h - 1 - ty;
                    }
                }
                if (tx < 0 || ty < 0 || tx >= obj->w || ty >= obj->h) {
                    continue;
                }
                rgb = ObjPixel(e, obj, dispcnt, tx, ty, &alpha);
                if (rgb) {
                    PutObjPixel(obj, out, x, rgb, alpha);
                }
            }
        } else if (obj->affine && smooth && obj->mode != 2) {
            /* (NitroPort_Render2DSmoothObjs: the pixel's middle mapped,
             * the texels round it blended) */
            s32 dy = ly - obj->boxH / 2;
            s32 dx = sx - obj->boxW / 2;
            s32 fx = obj->pa * dx + obj->pb * dy + (obj->pa + obj->pb) / 2 + (obj->w << 7) - 128;
            s32 fy = obj->pc * dx + obj->pd * dy + (obj->pc + obj->pd) / 2 + (obj->h << 7) - 128;

            for (; sx < end; sx++, fx += obj->pa, fy += obj->pc) {
                int x = obj->ox + sx;
                int alpha;
                u16 rgb;

                if ((out->color[x] & OPAQUE) && obj->mode != 2) {
                    continue;
                }
                if (fx < -256 || fy < -256 || fx >= obj->w << 8 || fy >= obj->h << 8) {
                    continue;
                }
                rgb = SmoothObjPixel(e, obj, dispcnt, fx, fy, &alpha);
                if (rgb) {
                    PutObjPixel(obj, out, x, rgb, alpha);
                }
            }
        } else if (obj->affine) {
            s32 dy = ly - obj->boxH / 2;
            s32 dx = sx - obj->boxW / 2;
            s32 fx = obj->pa * dx + obj->pb * dy;
            s32 fy = obj->pc * dx + obj->pd * dy;

            for (; sx < end; sx++, fx += obj->pa, fy += obj->pc) {
                int x = obj->ox + sx;
                int tx = (fx >> 8) + obj->w / 2;
                int ty = (fy >> 8) + obj->h / 2;
                int alpha;
                u16 rgb;

                if ((out->color[x] & OPAQUE) && obj->mode != 2) {
                    continue;
                }
                if (tx < 0 || ty < 0 || tx >= obj->w || ty >= obj->h) {
                    continue;
                }
                rgb = ObjPixel(e, obj, dispcnt, tx, ty, &alpha);
                if (rgb) {
                    PutObjPixel(obj, out, x, rgb, alpha);
                }
            }
        } else if (obj->mode == 3) {
            int ty = obj->vflip ? obj->h - 1 - ly : ly;

            for (; sx < end; sx++) {
                int x = obj->ox + sx;
                int tx = obj->hflip ? obj->w - 1 - sx : sx;
                int alpha;
                u16 rgb;

                if (out->color[x] & OPAQUE) {
                    continue;
                }
                rgb = ObjPixel(e, obj, dispcnt, tx, ty, &alpha);
                if (rgb) {
                    PutObjPixel(obj, out, x, rgb, alpha);
                }
            }
        } else {
            /* A row of tiles: each tile's row of 8 pixels read once. */
            int ty = obj->vflip ? obj->h - 1 - ly : ly;
            const u8 *vram = e->objVram;
            u32 mask = e->objMask;
            const u8 *ext = obj->bpp8 && e->objExt != NULL && (dispcnt & 0x80000000)
                                ? e->objExt + ((u32)obj->pal << 9) : NULL;
            const u16 *pal = obj->bpp8 ? e->objPal8 : e->objPal4 + ((u32)obj->pal << 4);
            while (sx < end) {
                int tx = obj->hflip ? obj->w - 1 - sx : sx;
                u32 addr = ObjCharAddr(obj, dispcnt, tx & ~7, ty);
                /* the pixels of this tile on the line, left to right */
                int n = obj->hflip ? (tx & 7) + 1 : 8 - (tx & 7);
                int step = obj->hflip ? -1 : 1;
                int i;

                if (n > end - sx) {
                    n = end - sx;
                }
                if (obj->mode == 2 && !obj->bpp8) {
                    /* (a window's sprite, 4 bits a pixel: only which of
                     * its pixels aren't clear, from the tile's row read
                     * once; the place name sign's masks, 2026-12-30) */
                    u32 row = (u32)vram[addr & mask] | (u32)vram[(addr + 1u) & mask] << 8 |
                              (u32)vram[(addr + 2u) & mask] << 16 | (u32)vram[(addr + 3u) & mask] << 24;
                    u8 *win = out->window + obj->ox + sx;

                    if (n == 8 && ((row - 0x11111111u) & ~row & 0x88888888u) == 0) {
                        memset(win, 1, 8);   /* (no clear pixel: all of them) */
                    } else {
                        for (i = 0; i < n; i++, tx += step) {
                            if ((row >> ((tx & 7) * 4)) & 0xFu) {
                                win[i] = 1;
                            }
                        }
                    }
                    sx += n;
                    continue;
                }
                for (i = 0; i < n; i++, tx += step) {
                    int x = obj->ox + sx + i;
                    u32 index;

                    if ((out->color[x] & OPAQUE) && obj->mode != 2) {
                        continue;
                    }
                    if (obj->bpp8) {
                        index = vram[(addr + (u32)(tx & 7)) & mask];
                    } else {
                        u8 pair = vram[(addr + (u32)((tx & 7) >> 1)) & mask];

                        index = (tx & 1) ? (pair >> 4) : (pair & 0xF);
                    }
                    if (index != 0) {
                        PutObjPixel(obj, out, x, ext != NULL ? PlttColor(ext, index) : pal[index], 16);
                    }
                }
                sx += n;
            }
        }
        if (obj->stretch) {
            /* moved by a screen's part, stretched: its edge column drawn
             * on back to where it was (a cursor made of two halves,
             * widened with its row) */
            int ty = obj->vflip ? obj->h - 1 - ly : ly;
            int edge = obj->stretch > 0 ? 0 : obj->w - 1;
            int tx = obj->hflip ? obj->w - 1 - edge : edge;
            int x0 = obj->stretch > 0 ? obj->ox - obj->stretch : obj->ox + obj->w;
            int x1 = obj->stretch > 0 ? obj->ox : obj->ox + obj->w - obj->stretch;
            int alpha, x;
            u16 rgb = ObjPixel(e, obj, dispcnt, tx, ty, &alpha);

            if (x0 < 0) {
                x0 = 0;
            }
            if (x1 > e->width) {
                x1 = e->width;
            }
            for (x = x0; rgb && x < x1; x++) {
                if (!(out->color[x] & OPAQUE)) {
                    PutObjPixel(obj, out, x, rgb, alpha);
                }
            }
            if (x0 < out->x0) {
                out->x0 = (short)x0;
            }
            if (x1 > out->x1) {
                out->x1 = (short)x1;
            }
        }
    }
    /* (the sprites' mosaic: each block of the MOSAIC register's width shows
     * the pixel it starts with, as melonDS's ApplySpriteMosaicX: a pixel
     * that isn't a mosaiced sprite's, or one in front of the latched one,
     * starts a block of its own) */
    if (mw && mh && f->hasMosaic) {
        u16 latchColor = 0;
        u8 latchPrio = 0, latchSemi = 0, latchAlpha = 0, latchMosaic = 0;
        int mosx = 0;

        for (x = 0; x < e->width; x++) {
            int curMosaic = out->mosaic[x];
            int latch = mosx == 0 || !curMosaic || !latchMosaic || out->prio[x] < latchPrio;

            if (latch) {
                latchColor = out->color[x];
                latchPrio = out->prio[x];
                latchSemi = out->semi[x];
                latchAlpha = out->alpha[x];
                latchMosaic = (u8)curMosaic;
            }
            out->color[x] = latchColor;
            out->prio[x] = latchPrio;
            out->semi[x] = latchSemi;
            out->alpha[x] = latchAlpha;
            out->mosaic[x] = latchMosaic;
            if (mosx == mw) {
                mosx = 0;
            } else {
                mosx++;
            }
        }
        if (out->x1 < e->width) {
            out->x1 = (short)(out->x1 + mw < e->width ? out->x1 + mw : e->width);
        }
    }
    if (f->artCount > 0) {
        /* (the sprites' own pixels, before any picture goes on: a picture's
         * pixel that's a sprite's moved along is drawn from them) */
        memcpy(sprites, out->color, (size_t)e->width * sizeof(u16));
    }
    for (k = 0; k < f->artCount; k++) {
        /* a group's picture where no OBJ is (in the bands beside the DS's
         * screen, or all over) */
        const ObjArt *a = &f->art[k];
        int ay = ArtWrap(y - a->dy, H, 256), x;
        const u16 *row;
        ArtRun run;

        if (ay < 0 || (a->rows != NULL && !a->rows[ay])) {
            continue;
        }
        row = a->art + ay * NITRO_WIDE_ART_W;
        ArtRunStart(&run, -a->dx, NITRO_WIDE_ART_W, 256);
        for (x = 0; x < e->width; x++) {
            /* (past the picture's edge: a screen's width on, as a strip of
             * sprites that scrolls round goes on) */
            int ax = ArtRunNext(&run);
            u16 c;

            if (ax < 0 || (out->color[x] & OPAQUE) ||
                (!a->full && x >= e->origin && x < e->origin + W)) {
                continue;
            }
            c = row[ax];
            if (NitroPort_WideArtIsGame(c)) {
                /* the sprites' own pixel that far back on the row (the
                 * picture had it there, moved) */
                int gx = x - NitroPort_WideArtGameDx(c);

                c = (gx >= 0 && gx < e->width && gx != x) ? sprites[gx] : 0;
            }
            if (!(c & 0x8000)) {
                continue;
            }
            out->color[x] = c | OPAQUE;
            out->prio[x] = a->prio;
            out->prios |= (u8)(1 << a->prio);
            out->semi[x] = 0;
            out->alpha[x] = 16;
            if (x < out->x0) {
                out->x0 = (short)x;
            }
            if (x + 1 > out->x1) {
                out->x1 = (short)(x + 1);
            }
        }
    }
    return out->x0 < out->x1 || f->lineCount[y] > 0;
}

/* ------------------------------------------------------------ the frame */

/* The debug switches that find which layer a picture's fault is in (the
 * start menu's column every four pixels, 2026-11-25, was one BG's tile
 * holding an earlier screen's leftovers): one line of engine A's layers
 * logged pixel by pixel, and the BGs drawn alone or left out. Any thread. */
static volatile int sDebugLine = -1;   /* the line to log, or -1 */
static int sDebugLineX;                /* its first pixel, 16 logged from there */
static int sDebugBgOnly = -1;          /* 0-3: that BG alone, no OBJs; -2: the OBJs alone over white */
static int sDebugBgOff = -1;           /* 0-3: without that BG */
static volatile int sDebugRedraw;      /* the next picture drawn whole, whatever the caches say */

void NitroPort_Render2DDebugLine(int y, int x0)
{
    sDebugLineX = x0;
    sDebugLine = y;
}

static u16 Blend(u16 a, u16 b, int eva, int evb)
{
    /* The three parts side by side in one word (red at bit 0, blue at 10,
     * green at 21), so two multiplications do all six; each sum is under
     * 1024 and can't run into the next part. */
    u32 pa = (a & 0x7C1Fu) | ((u32)(a & 0x03E0u) << 16);
    u32 pb = (b & 0x7C1Fu) | ((u32)(b & 0x03E0u) << 16);
    u32 sum = pa * (u32)eva + pb * (u32)evb;
    int r = (sum & 0x3FF) >> 4;
    int bl = ((sum >> 10) & 0x3FF) >> 4;
    int g = ((sum >> 21) & 0x3FF) >> 4;

    if (r > 31) {
        r = 31;
    }
    if (g > 31) {
        g = 31;
    }
    if (bl > 31) {
        bl = 31;
    }
    return (u16)(r | (g << 5) | (bl << 10));
}

/* Blend() when eva + evb <= 16 (always for a 3D or bitmap OBJ pixel's own
 * alpha, a and 16 - a): no part can go over 31, so nothing to clamp, and
 * the parts come out of the sum with a shift and two masks. */
static inline u16 BlendIn16(u16 a, u16 b, u32 eva, u32 evb)
{
    u32 pa = (a & 0x7C1Fu) | ((u32)(a & 0x03E0u) << 16);
    u32 pb = (b & 0x7C1Fu) | ((u32)(b & 0x03E0u) << 16);
    u32 sum = (pa * eva + pb * evb) >> 4;

    return (u16)((sum & 0x7C1Fu) | ((sum >> 16) & 0x03E0u));
}

static u16 Brighten(u16 c, int evy)
{
    int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;

    r += ((31 - r) * evy) >> 4;
    g += ((31 - g) * evy) >> 4;
    b += ((31 - b) * evy) >> 4;
    return (u16)(r | (g << 5) | (b << 10));
}

static u16 Darken(u16 c, int evy)
{
    int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;

    r -= (r * evy) >> 4;
    g -= (g * evy) >> 4;
    b -= (b * evy) >> 4;
    return (u16)(r | (g << 5) | (b << 10));
}

static BOOL InRange(int v, int lo, int hi)
{
    /* hi is exclusive; lo > hi wraps around the screen edge */
    return lo <= hi ? (v >= lo && v < hi) : (v >= lo || v < hi);
}

/* Set enable[x] = value for the x in a window's horizontal range (the DS's
 * x, at origin on the canvas; beyond the DS's screen is outside). */
/* The DS's windows are rectangles of its screen, x lo to hi (hi = 0: its
 * right edge). On a wider canvas (origin > 0, width > 256) a window at
 * the DS's left or right edge goes on to the canvas's (the intro's
 * letterbox, a window over the whole screen: the bands beside the DS's
 * picture are in it too). */
static void FillRange(u8 *enable, int lo, int hi, u8 value, int origin, int width, BOOL toEdge)
{
    /* An empty window (lo = hi: the circle wipes' lines past the circle are
     * 0-0) covers nothing, the bands beside the DS's picture included: a
     * window from x 0 reaches the left edge only when it covers x 0. (The
     * Town Map's circle closing left its blue side bars showing in the
     * bands, 2026-10-24.) */
    if (lo == hi) {
        return;
    }
    /* (the wider canvas, or toEdge: NitroRender2DSplit.windowsToEdge) A
     * window a pixel short of an edge is at it: games cover the screen
     * with 0-255 (the right end is exclusive, and 256 doesn't fit in the
     * register), leaving the DS's last column out. On the wider screen
     * that column and the band beyond it went black (the intro's city); on
     * the remaster's lower screen, drawn 1.25 times bigger, a black strip
     * down its right edge (the intro's girl running, 2026-10-21). The DS's
     * own picture keeps the DS's column. */
    if ((toEdge || origin > 0) && lo < hi) {
        if (hi == 255) {
            hi = W;
        }
        if (lo == 1) {
            lo = 0;
        }
    }
    if (origin > 0 && lo < hi) {
        memset(enable + origin + lo, value, (size_t)(hi - lo));
        if (lo == 0) {
            memset(enable, value, (size_t)origin);
        }
        if (hi == W && origin + W < width) {
            memset(enable + origin + W, value, (size_t)(width - origin - W));
        }
        return;
    }
    if (lo <= hi) {
        if (hi > lo) {
            memset(enable + origin + lo, value, (size_t)(hi - lo));
        }
        if (lo == 0 && origin > 0) {
            memset(enable, value, (size_t)origin);
        }
        if (hi == 0 && origin + W < width) {
            memset(enable + origin + W, value, (size_t)(width - origin - W));
        }
    } else {
        memset(enable + origin + lo, value, (size_t)(W - lo));   /* lo <= 255 */
        memset(enable + origin, value, (size_t)hi);
        if (origin + W < width) {
            memset(enable + origin + W, value, (size_t)(width - origin - W));
        }
        if (hi == 0 && origin > 0) {
            memset(enable, value, (size_t)origin);
        }
    }
}

/* A circle fade's window on one line (dsY: the DS's line; the lines of a
 * tall field above and below the DS's count on), across the whole canvas:
 * the half chord as the game works it out (the square root of r^2 less
 * the line's distance squared, rounded down), from x - half to x + half.
 * (The game's own windows per line stop at the DS's columns and lines:
 * walking into Eterna Forest the circle was cut flat at the DS's sides,
 * a band of the lines it covered whole reached the screen's edges, and
 * the lines above and below the DS's had its first and last line's.) */
static void CircleRange(u8 *enable, const WindowCircle *c, int dsY, u8 value, int origin, int width)
{
    int dy = dsY - c->cy, lo, hi;
    long rr = (long)c->r * c->r, q;
    int half;

    if (dy < 0) {
        dy = -dy;
    }
    if (dy >= c->r) {
        return;
    }
    q = rr - (long)dy * dy;
    {
        /* (the integer square root, rounded down) */
        int lo2 = 0, hi2 = c->r;

        while (lo2 < hi2) {
            int mid = (lo2 + hi2 + 1) / 2;

            if ((long)mid * mid <= q) {
                lo2 = mid;
            } else {
                hi2 = mid - 1;
            }
        }
        half = lo2;
    }
    lo = origin + c->cx - half;
    hi = origin + c->cx + half;
    if (lo < 0) {
        lo = 0;
    }
    if (hi > width) {
        hi = width;
    }
    if (lo < hi) {
        memset(enable + lo, value, (size_t)(hi - lo));
    }
}

/* (NitroRender2DSplit.gpuSpans) The part of a line its windows show, on
 * the DS's 256 pixels (line y, regs its registers, toEdge as windowsToEdge:
 * as DrawEngineT works the windows out on a canvas of the DS's width): 1
 * when each pixel of it shows everything, the colour effects too, or
 * nothing, in one part at most (lo to hi - 1; lo == hi: none), without an
 * OBJ window; else 0. */
static int LineSpanOf(const u8 *regs, int y, BOOL toEdge, short *lo, short *hi)
{
    u8 enable[W];
    u32 dispcnt = Rd32(regs, 0);
    u16 win0h = Rd16(regs, 0x40), win1h = Rd16(regs, 0x42);
    u16 win0v = Rd16(regs, 0x44), win1v = Rd16(regs, 0x46);
    u16 winin = Rd16(regs, 0x48), winout = Rd16(regs, 0x4A);
    int x, first = -1, end = -1;

    if (!(dispcnt & 0xE000)) {
        *lo = 0;   /* (no window: all of it) */
        *hi = W;
        return 1;
    }
    if (dispcnt & 0x8000) {
        return 0;
    }
    memset(enable, winout & 0x3F, sizeof(enable));
    if ((dispcnt & 0x4000) && InRange(y, win1v >> 8, win1v & 0xFF)) {
        FillRange(enable, win1h >> 8, win1h & 0xFF, (winin >> 8) & 0x3F, 0, W, toEdge);
    }
    if ((dispcnt & 0x2000) && InRange(y, win0v >> 8, win0v & 0xFF)) {
        FillRange(enable, win0h >> 8, win0h & 0xFF, winin & 0x3F, 0, W, toEdge);
    }
    for (x = 0; x < W; x++) {
        if (enable[x] == 0x3F) {
            if (first < 0) {
                first = x;
            } else if (end != x) {
                return 0;   /* (a second part) */
            }
            end = x + 1;
        } else if (enable[x] != 0) {
            return 0;
        }
    }
    *lo = (short)(first < 0 ? 0 : first);
    *hi = (short)(first < 0 ? 0 : end);
    return 1;
}

/* (NitroRender2DSplit.gpuSpans) A frame's lines (an H-blank effect's
 * registers, line 0 the DS's) as the compositor would draw their windows
 * itself: each line's shown part (LineSpanOf) into lo and hi, and (scroll:
 * NULL for none) its 3D's scroll (BG0HOFS, 0-511). Whether it can: every
 * line as LineSpanOf has it; and (*slices) whether they're left out of the
 * picture so: something hidden on some line, and the 3D's lines scrolled
 * apart (not all the same: the slices, not a wipe). */
static int LinesSpans(const u8 (*lines)[NITRO_LINE_REGS], BOOL toEdge, short *lo, short *hi, short *scroll,
                      int *slices)
{
    int y, hidden = 0, apart = 0, first = Rd16(lines[0], 0x10) & 0x1FF;

    *slices = 0;
    for (y = 0; y < H; y++) {
        int s = Rd16(lines[y], 0x10) & 0x1FF;

        if (!LineSpanOf(lines[y], y, toEdge, &lo[y], &hi[y])) {
            return 0;
        }
        hidden |= lo[y] > 0 || hi[y] < W;
        apart |= s != first;
        if (scroll != NULL) {
            scroll[y] = (short)s;
        }
    }
    *slices = hidden && apart;
    return 1;
}

/* The layers of a line, front to back: the OBJs of priority 0, the BGs of
 * priority 0 (by number), the OBJs of priority 1, and so on. */
#define SLOT_OBJ 4

/* (PORT_2D_SECOND=0, a diagnosis: the layer behind each blending pixel
 * searched for, as before Target.second) */
static int SecondOn(void)
{
    static int on = -1;

    if (on < 0) {
        const char *v = getenv("PORT_2D_SECOND");

        on = v == NULL || v[0] != '0';
    }
    return on;
}

/* What drawing one engine works with, line by line. */
typedef struct EngineWork {
    u16 lineOf[4][WMAX];  /* each BG's own line, when it isn't drawn into the screen's */
    ObjLine objLine;
    ObjFrame objFrame;
    u8 enableLine[WMAX];
    u8 layer1[WMAX];      /* each pixel's front layer (0-3 BG, 4 OBJ), for the effects */
    u16 second[WMAX];     /* (alpha blending) each pixel's layer behind its front one: Target.second */
    u8 secondLayer[WMAX];
    u8 alpha3d[WMAX];     /* BG0's 3D alpha (0-31) on this line, when scrolled */
    u16 picLine[WMAX];    /* the pictures drawn with a BG on this line (PicturesOnLine) */
    u8 lineIo[0x2000];    /* (an H-blank effect) the registers as they are on the line being drawn */
} EngineWork;

static EngineWork sWork[2];

/* A layer of the line being drawn, in the order the layers are in front of
 * each other: its own line (NULL: not drawn yet) and, for the OBJ layer,
 * the priority its pixels must have to be in this place. */
typedef struct LineLayer {
    const u16 *px;
    const u8 *prioOf;
    short x0, x1;
    u8 layer, p;
} LineLayer;

/* A BG's line in its own buffer (the 3D: the image's own line, unless
 * scrolled), and for the 3D its alpha. */
static const u16 *LayerLine(const Engine *e, EngineWork *work, int bg, int kind, u16 bgcnt,
                            u32 dispcnt, int y, const u16 *gx3dPixels, const u8 *gx3dAlpha,
                            const u8 **alpha3d)
{
    u16 *line = work->lineOf[bg];
    int x;

    if (kind != BG_3D && TallLineOf(e, bg, y) < 0) {
        memset(line, 0, (size_t)e->width * sizeof(u16));   /* (a tall field: nothing past the DS's lines) */
        return line;
    }
    if (kind == BG_TEXT) {
        Target t = { 0 };

        t.row = line;
        t.layerOf = NULL;
        t.enable = NULL;
        t.layer = (u8)bg;
        t.bit = (u8)(1 << bg);
        t.filled = 0;
        DrawTextBg(e, bg, bgcnt, dispcnt, y, &t, T_PLAIN);
    } else if (kind == BG_3D) {
        int scroll = Rd16(e->io, 0x10) & 0x1FF;

        if (scroll == 0 && gx3dPixels != NULL && gx3dAlpha != NULL) {
            /* The image's own line, no copy. */
            *alpha3d = gx3dAlpha + y * W;
            return gx3dPixels + y * W;
        }
        for (x = 0; x < W; ++x) {
            int sx = (x + scroll) & 0x1FF;

            line[x] = (sx < W && gx3dPixels != NULL) ? gx3dPixels[y * W + sx] : 0;
            work->alpha3d[x] = (sx < W && gx3dAlpha != NULL) ? gx3dAlpha[y * W + sx] : 31;
        }
        *alpha3d = work->alpha3d;
    } else {
        DrawAffineBg(e, bg, kind, bgcnt, dispcnt, y, line);
    }
    if ((e->picBgs >> bg) & 1) {
        int x0, x1;

        (void)PicturesOnLine(e, bg, y, line, FALSE, &x0, &x1);
    }
    return line;
}

/* What a line that may blend two layers needs (DrawEngine's, for
 * BlendLine). */
typedef struct BlendLineState {
    const Engine *e;
    EngineWork *work;
    const int *kind;
    const u16 *bgcnt;
    u32 dispcnt;
    int y;
    const u16 *gx3dPixels;
    const u8 *gx3dAlpha;
    const u8 **alpha3d;
    LineLayer *list;
    int nlist;
    const s8 *entryOf;
    const ObjLine *objLine;
    u32 special;
    u32 bldcnt;
    u16 backdrop;
    int effect, eva, evb, evy;
    /* (split) each pixel's alpha over the 3D, 0-16: see DrawEngine. */
    u8 *alphaOut;
    int width;
    /* (a line without the 3D, every layer drawn) each pixel's layer behind
     * its front one, recorded as the line was drawn (Target.second): no
     * search through the layers for it; NULL: searched */
    const u16 *second;
    const u8 *secondLayer;
} BlendLineState;

/* Engine A's picture as its alpha blending's strengths change (BLDALPHA):
 * the fades of a 2D layer over the 3D (the game's around map changes,
 * BLDCNT 1148: BG3 over BG0) change it every frame, and the picture was
 * drawn whole each time, ~21 ms on the display's core (14 of them finding
 * what's behind each fading pixel: 2026-12-03). Where a pixel in front of
 * the 3D blends with the 3D by EVA alone (its alpha over the 3D, the
 * compositor's), its colour doesn't change with BLDALPHA, only that alpha:
 * those pixels are marked here (sEvaMark, as in split->overAlpha), and the
 * lines where the CPU blended two 2D layers by EVA and EVB (colours that
 * would change) noted (sEvaCpuLine). With none of those, a picture whose
 * only change is BLDALPHA has its marked alphas set to the new EVA instead
 * of being drawn again (SplitIfChanged). */
static u8 sEvaMark[NITRO_RENDER2D_MAX_H * 512];
static u8 sEvaCpuLine[NITRO_RENDER2D_MAX_H];
static u8 sEvaMarkLine[NITRO_RENDER2D_MAX_H];   /* (lines with a mark) */
/* (the marks' picture: drawn by DrawEngineT into this overAlpha, at this
 * size; sEvaOk: the last picture of engine A was that one) */
static const u8 *sEvaOver;
static int sEvaW, sEvaH, sEvaMarked, sEvaOk;
/* (PORT_EVA_CHECK=1, a diagnosis: each picture made by its alphas alone
 * drawn whole as well, and the two compared: the [evacheck] lines) */
static int sEvaCheck = -1, sEvaCheckPending;
static u16 sEvaCheckOver[NITRO_RENDER2D_MAX_H * 512], sEvaCheckUnder[NITRO_RENDER2D_MAX_H * 512];
static u8 sEvaCheckAlpha[NITRO_RENDER2D_MAX_H * 512];
static unsigned sEvaFast;   /* (pictures made by the alphas alone: the [2dstage] line) */
/* Engine A's picture as its brightness effect's strength changes (BLDY):
 * the fades to black or white around menus and map changes change it every
 * few frames, and the picture was drawn whole each time, 11-14 ms on the
 * display's core, a frame missed for several of them (2026-12-04). Each
 * pixel the effect brightened or darkened has its colour before it noted
 * (sEvyUnder for the picture behind the 3D, sEvyOver for the one in front:
 * the colour | OPAQUE, 0 where the effect left it), and its line marked
 * (sEvyLine: 1 under, 2 over; 4 a colour by BLDY not noted, as where a
 * pixel blended two layers too). A picture whose only change is BLDY has
 * the noted pixels made again from their colours (SplitIfChanged). */
static u16 sEvyUnder[NITRO_RENDER2D_MAX_H * 512], sEvyOver[NITRO_RENDER2D_MAX_H * 512];
static u8 sEvyLine[NITRO_RENDER2D_MAX_H];
static const u16 *sEvyOut, *sEvyOverOut;
static int sEvyOk;
static unsigned sEvyFast;   /* (pictures made by BLDY alone) */
/* (PORT_SNAP_FADE=n, a diagnosis: a snapshot asked for (1) at the n-th
 * picture made by its alphas alone, mid-fade, for render2d_replay) */
volatile int NitroPort_Render2DWantSnap;
static int sSnapFadeAt = -1;
static unsigned sSnapFadeCount;
/* Engine A drawn again on the lines its changes reach alone (SplitIfChanged:
 * sprites, BG maps and tiles, priorities, palettes): PORT_OBJLINES=0 turns
 * it off, PORT_OBJLINES_CHECK=1 compares each with a whole draw */
static int ObjLinesOn(void)
{
    static int on = -1;

    if (on < 0) {
        const char *v = getenv("PORT_OBJLINES");

        /* (on unless PORT_OBJLINES=0: its check mode found no line differing
         * from a whole draw in 100+ checks of the replayed map changes,
         * title, menus and panels, 2026-12-03) */
        on = v == NULL || v[0] != '0';
        if (on && getenv("PORT_OBJLINES_CHECK") != NULL) {
            on = 2;   /* (and the checks: [objwhy], [objcheck]) */
        }
    }
    return on;
}

/* (engine A's pictures drawn on its changed sprites' lines alone: the
 * [2dstage] line) */
static unsigned sObjLinesA;
unsigned NitroPort_Render2DObjLinesA(void)
{
    return __atomic_exchange_n(&sObjLinesA, 0u, __ATOMIC_ACQ_REL);
}
unsigned NitroPort_Render2DEvaFast(void)
{
    return __atomic_exchange_n(&sEvaFast, 0u, __ATOMIC_ACQ_REL);
}
unsigned NitroPort_Render2DEvyFast(void)
{
    return __atomic_exchange_n(&sEvyFast, 0u, __ATOMIC_ACQ_REL);
}

/* Each pixel of a line whose front layers are drawn (row, layer1): one that
 * blends with what's behind it (a first target of alpha blending, a partly
 * transparent 3D pixel, a semi-transparent OBJ) takes the next layer that
 * covers it, or the backdrop. windows: some window is on (enableLine says
 * which layers and effects each pixel shows); without, all of them. */
static inline __attribute__((always_inline)) void BlendLineT(const BlendLineState *b, u16 *row,
                                                             const u8 *enableLine, const u8 *layer1,
                                                             int windows, int split)
{
    u8 *alphaOut = b->alphaOut;
    /* (engine A: the line's marks, sEvaMark; and whether it blended two 2D
     * layers by EVA and EVB) */
    u8 *evaMark = b->e->isA && split ? sEvaMark + b->y * b->width : NULL;
    int evaCpu = 0;
    const ObjLine *objLine = b->objLine;
    const int nlist = b->nlist;
    const u32 special = b->special;
    const u32 bldcnt = b->bldcnt;
    const u32 seconds = (bldcnt >> 8) & 0x3F;   /* the second targets, by layer */
    /* The first targets of alpha blending (when the windows let them). */
    const u32 firsts = b->effect == 1 ? bldcnt & 0x3F : 0;
    const u16 backdrop = b->backdrop;
    const int effect = b->effect;
    const u32 eva = (u32)b->eva, evb = (u32)b->evb;
    const int evy = b->evy;
    const BOOL in16 = eva + evb <= 16;   /* alpha blending can't go over 31 */
    const BOOL has3d = b->kind[0] == BG_3D;
    const u8 *alpha3dLine = *b->alpha3d;
    const u16 *secondRow = b->second;
    const u8 *secondLayerRow = b->secondLayer;
    /* The line's layers, copied where the compiler can keep them: the
     * pixels written don't change them (as far as it can tell). */
    const u16 *px[8];
    const u8 *prioOf[8];
    int x0[8], x1[8];
    u8 layerOf[8], prio[8], entryOf[8];
    int x, k;

    for (k = 0; k < nlist; k++) {
        px[k] = b->list[k].px;
        prioOf[k] = b->list[k].prioOf;
        x0[k] = b->list[k].x0;
        x1[k] = b->list[k].x1;
        layerOf[k] = b->list[k].layer;
        prio[k] = b->list[k].p;
    }
    memcpy(entryOf, b->entryOf, sizeof(entryOf));
    for (x = 0; x < b->width; x++) {
        u32 c = row[x];
        u32 enable = windows ? enableLine[x] : 0x3F;
        int top = 5, second = 5;          /* 5: the backdrop */
        u16 topColor = backdrop, secondColor = backdrop;
        BOOL alpha3d = FALSE, objAlpha = FALSE;

        if (split) {
            if (!(c & OPAQUE)) {
                continue;   /* (the 3D, or what's behind it) */
            }
            alphaOut[x] = 16;
        }
        if (c & OPAQUE) {
            top = layer1[x];
            topColor = (u16)(c & 0x7FFF);
            if (!((special >> top) & 1)) {
                /* (most pixels) shown as they are */
                row[x] = split ? (u16)c : topColor;
                continue;
            }
            alpha3d = top == 0 && has3d && alpha3dLine[x] < 31;
            objAlpha = top == SLOT_OBJ && (objLine->semi[x] || objLine->alpha[x] < 16);
            if (secondRow != NULL && (alpha3d || objAlpha || (((firsts >> top) & 1) && (enable & 0x20)))) {
                /* (noted as the line was drawn) */
                if (secondRow[x] & OPAQUE) {
                    second = secondLayerRow[x];
                    secondColor = secondRow[x] & 0x7FFF;
                }
            } else if (alpha3d || objAlpha || (((firsts >> top) & 1) && (enable & 0x20))) {
                /* The layers behind the front one, in order. */
                for (k = entryOf[top == SLOT_OBJ ? 4 + objLine->prio[x] : top] + 1; k < nlist; k++) {
                    u16 lc;

                    if (x < x0[k] || x >= x1[k] || (windows && !((enable >> layerOf[k]) & 1))) {
                        continue;
                    }
                    if (px[k] == NULL) {
                        px[k] = b->list[k].px =
                            LayerLine(b->e, b->work, layerOf[k], b->kind[layerOf[k]],
                                      b->bgcnt[layerOf[k]], b->dispcnt, b->y, b->gx3dPixels,
                                      b->gx3dAlpha, b->alpha3d);
                    }
                    lc = px[k][x];
                    if (!(lc & OPAQUE) || (prioOf[k] != NULL && prioOf[k][x] != prio[k])) {
                        continue;
                    }
                    second = layerOf[k];
                    secondColor = lc & 0x7FFF;
                    break;
                }
            }
        }
        if (split && second == 5) {
            /* (the layers in front of the 3D) nothing in front of the 3D
             * behind this pixel: the 3D is, and BLDCNT's second-target
             * bit for BG0 says whether the pixel blends with it. Blended
             * by the compositor, by the alpha noted here. */
            if (objAlpha && (seconds & 1)) {
                u32 a = objLine->alpha[x];

                alphaOut[x] = (u8)(a < 16 ? a : eva);
                if (a >= 16 && evaMark != NULL) {
                    evaMark[x] = 1;
                    sEvaMarkLine[b->y] = 1;
                }
                c = topColor;
            } else if ((enable & 0x20) && (bldcnt & (1u << top))) {
                if (effect == 1 && (seconds & 1)) {
                    alphaOut[x] = (u8)eva;
                    if (evaMark != NULL) {
                        evaMark[x] = 1;
                        sEvaMarkLine[b->y] = 1;
                    }
                    c = topColor;
                } else if (effect == 2) {
                    c = Brighten(topColor, evy);
                } else if (effect == 3) {
                    c = Darken(topColor, evy);
                } else {
                    c = topColor;
                }
            } else {
                c = topColor;
            }
            row[x] = (u16)(c | OPAQUE);
            continue;
        }
        if (alpha3d && ((seconds >> second) & 1)) {
            /* A partly transparent 3D pixel blends with what's below by
             * its own alpha, whatever the effect setting. */
            u32 a = ((u32)alpha3dLine[x] * 16 + 15) / 31;

            c = BlendIn16(topColor, secondColor, a, 16 - a);
        } else if (objAlpha && ((seconds >> second) & 1)) {
            /* Semi-transparent and bitmap OBJs blend with what's below,
             * whatever the effect setting. */
            u32 a = objLine->alpha[x];

            if (a < 16) {
                c = BlendIn16(topColor, secondColor, a, 16 - a);
            } else {
                c = in16 ? BlendIn16(topColor, secondColor, eva, evb)
                         : Blend(topColor, secondColor, (int)eva, (int)evb);
                evaCpu = 1;
            }
        } else if ((enable & 0x20) && (bldcnt & (1u << top))) {
            if (effect == 1 && ((seconds >> second) & 1)) {
                c = in16 ? BlendIn16(topColor, secondColor, eva, evb)
                         : Blend(topColor, secondColor, (int)eva, (int)evb);
                evaCpu = 1;
            } else if (effect == 2) {
                c = Brighten(topColor, evy);
            } else if (effect == 3) {
                c = Darken(topColor, evy);
            } else {
                c = topColor;
            }
        } else {
            c = topColor;
        }
        row[x] = (u16)(split ? c | OPAQUE : c);
    }
    if (evaCpu && b->e->isA) {
        sEvaCpuLine[b->y] = 1;
    }
}

static void BlendLine(const BlendLineState *b, u16 *row, const u8 *enableLine, const u8 *layer1,
                      BOOL windows)
{
    if (b->nlist == 0 && (b->effect == 0 || !(b->bldcnt & 0x20))) {
        /* (no layer on the line: each pixel the backdrop, which no effect
         * takes; a fade's line behind the 3D, 2026-12-03) */
        const u16 backdrop = b->backdrop;
        int x;

        for (x = 0; x < b->width; x++) {
            row[x] = backdrop;
        }
        return;
    }
    if (windows) {
        BlendLineT(b, row, enableLine, layer1, 1, 0);
    } else {
        BlendLineT(b, row, enableLine, layer1, 0, 0);
    }
}

/* (BlendLineOver) BlendLineT's split pass for the fades' case: alpha
 * blending, no window, no sprite among the layers that blend (the first
 * targets' BGs only) and no 3D among the line's layers (it's the
 * compositor's). The same result, in a loop small enough for the compiler
 * to keep it in registers: BlendLineT's, general, kept most of its values
 * on the stack, ~100 instructions a pixel, 58% of a fade's picture (a BG
 * over the 3D, 2026-12-03). */
static __attribute__((noinline)) void BlendLineOverFade(const BlendLineState *b, u16 *row, const u8 *layer1)
{
    u8 *alphaOut = b->alphaOut;
    u8 *evaMark = b->e->isA ? sEvaMark + b->y * b->width : NULL;
    const int nlist = b->nlist;
    const u32 firsts = b->bldcnt & 0x1F & b->special;
    const u32 seconds = (b->bldcnt >> 8) & 0x3F;
    const u32 eva = (u32)b->eva, evb = (u32)b->evb;
    const BOOL in16 = eva + evb <= 16;
    const int width = b->width;
    /* (the layers behind the first targets, their lines drawn first: a
     * fade's line needs them, and a call in the loop below would have the
     * compiler keep its values on the stack) */
    const u16 *px[8];
    const u8 *prioOf[8];
    int x0[8], x1[8];
    u8 layerOf[8], prio[8];
    int kmin = nlist, lastTop = -1, k0 = 0, marked = 0, evaCpu = 0;
    int x, k, bg;

    int spanLo = 0, spanHi = width;   /* (one first target: the pixels it's in front on) */

    for (bg = 0; bg < 4; bg++) {
        if (((firsts >> bg) & 1) && b->entryOf[bg] >= 0 && b->entryOf[bg] + 1 < kmin) {
            kmin = b->entryOf[bg] + 1;
        }
    }
    if (NitroPort_Render2DFast && firsts != 0 && (firsts & (firsts - 1)) == 0 && width <= 512) {
        /* (the layers behind it are needed only where it's in front:
         * worked out, and drawn, on those columns alone; on a line where
         * it's nowhere, not at all. A battle's HP boxes blend over the 3D:
         * every layer's whole line drawn and painted for them on each line,
         * most of a battle's picture, 2026-12-14) */
        const u32 target = (u32)__builtin_ctz(firsts);

        for (x = 0; x < width && !((row[x] & OPAQUE) && layer1[x] == target); x++) {
        }
        spanLo = x;
        for (x = width - 1; x >= spanLo && !((row[x] & OPAQUE) && layer1[x] == target); x--) {
        }
        spanHi = x + 1;
        if (spanLo >= spanHi) {
            for (x = 0; x < width; x++) {
                if (row[x] & OPAQUE) {
                    alphaOut[x] = 16;
                }
            }
            return;
        }
    }
    for (k = kmin; k < nlist; k++) {
        LineLayer *l = &b->list[k];

        if (l->px == NULL && l->x0 < l->x1) {
            l->px = LayerLine(b->e, b->work, l->layer, b->kind[l->layer], b->bgcnt[l->layer], b->dispcnt, b->y,
                              b->gx3dPixels, b->gx3dAlpha, b->alpha3d);
        }
        px[k] = l->px;
        prioOf[k] = l->prioOf;
        x0[k] = l->x0;
        x1[k] = l->x1;
        layerOf[k] = l->layer;
        prio[k] = l->p;
    }
    if (firsts != 0 && (firsts & (firsts - 1)) == 0 && width <= 512) {
        /* One first target: what's behind each of its pixels, the layers
         * after it painted back to front (the front one last), then each
         * pixel in one pass. */
        const u32 target = (u32)__builtin_ctz(firsts);
        u8 secondOf[512];
        u16 colorOf[512];

        memset(secondOf, 5, (size_t)width);
        for (k = nlist - 1; k >= kmin; k--) {
            const u16 *line = px[k];
            const u8 *po = prioOf[k];
            const u8 layer = layerOf[k], p = prio[k];
            int hi = x1[k] < spanHi ? x1[k] : spanHi, lo = x0[k] > spanLo ? x0[k] : spanLo;

            for (x = lo; x < hi; x++) {
                u16 lc = line[x];

                if ((lc & OPAQUE) && (po == NULL || po[x] == p)) {
                    secondOf[x] = layer;
                    colorOf[x] = lc & 0x7FFF;
                }
            }
        }
        for (x = 0; x < width; x++) {
            u32 c = row[x];
            u32 second;

            if (!(c & OPAQUE)) {
                continue;   /* (the 3D, or what's behind it) */
            }
            alphaOut[x] = 16;
            if (layer1[x] != target) {
                continue;   /* (shown as it is) */
            }
            second = secondOf[x];
            if (second == 5) {
                /* (the 3D behind it: blended by the compositor, by EVA) */
                if (seconds & 1) {
                    alphaOut[x] = (u8)eva;
                    if (evaMark != NULL) {
                        evaMark[x] = 1;
                        marked = 1;
                    }
                }
            } else if ((seconds >> second) & 1) {
                u16 top16 = (u16)(c & 0x7FFF);

                row[x] = (u16)((in16 ? BlendIn16(top16, colorOf[x], eva, evb)
                                     : Blend(top16, colorOf[x], (int)eva, (int)evb)) |
                               OPAQUE);
                evaCpu = 1;
            }
        }
        x = width;   /* (done: the general loop below skipped) */
    } else {
        x = 0;
    }
    for (; x < width; x++) {
        u32 c = row[x];
        int top, second = 5;
        u16 secondColor = 0;

        if (!(c & OPAQUE)) {
            continue;   /* (the 3D, or what's behind it) */
        }
        alphaOut[x] = 16;
        top = layer1[x];
        if (!((firsts >> top) & 1)) {
            continue;   /* (shown as it is) */
        }
        if (top != lastTop) {
            lastTop = top;
            k0 = b->entryOf[top] + 1;
        }
        for (k = k0; k < nlist; k++) {
            u16 lc;

            if (x < x0[k] || x >= x1[k]) {
                continue;
            }
            lc = px[k][x];
            if (!(lc & OPAQUE) || (prioOf[k] != NULL && prioOf[k][x] != prio[k])) {
                continue;
            }
            second = layerOf[k];
            secondColor = lc & 0x7FFF;
            break;
        }
        if (second == 5) {
            /* (the 3D behind it: blended by the compositor, by EVA) */
            if (seconds & 1) {
                alphaOut[x] = (u8)eva;
                if (evaMark != NULL) {
                    evaMark[x] = 1;
                    marked = 1;
                }
            }
        } else if ((seconds >> second) & 1) {
            u16 top16 = (u16)(c & 0x7FFF);

            row[x] = (u16)((in16 ? BlendIn16(top16, secondColor, eva, evb)
                                 : Blend(top16, secondColor, (int)eva, (int)evb)) |
                           OPAQUE);
            evaCpu = 1;
        }
    }
    if (marked) {
        sEvaMarkLine[b->y] = 1;
    }
    if (evaCpu && b->e->isA) {
        sEvaCpuLine[b->y] = 1;
    }
}

/* (split) The layers in front of the 3D: each drawn pixel keeps its OPAQUE
 * bit, the others stay 0, and b->alphaOut gets each drawn pixel's alpha
 * over the 3D (16: opaque). The line's layers (b->list) are those in
 * front of the 3D only. */
static void BlendLineOver(const BlendLineState *b, u16 *row, const u8 *enableLine, const u8 *layer1,
                          BOOL windows)
{
    if (!windows && b->effect == 1 && !(b->special & ~(b->bldcnt & 0x0Fu)) && b->kind[0] != BG_3D) {
        static int check = -1;

        if (check < 0) {
            const char *v = getenv("PORT_BLEND_CHECK");

            check = v != NULL && v[0] == '1';
        }
        if (check && b->width <= 512) {
            /* (PORT_BLEND_CHECK=1, a diagnosis: the line drawn by the
             * general loop too, and the two compared: [blendcheck]) */
            static unsigned lines, bad;
            u16 row0[512], rowF[512];
            u8 alpha0[512], alphaF[512], markF[512];
            u8 *mark = b->e->isA ? sEvaMark + b->y * b->width : NULL;
            int n = b->width, x, d = 0, first = -1;

            memcpy(row0, row, (size_t)n * 2);
            memcpy(alpha0, b->alphaOut, (size_t)n);
            if (mark != NULL) {
                memset(mark, 0, (size_t)n);
            }
            BlendLineOverFade(b, row, layer1);
            memcpy(rowF, row, (size_t)n * 2);
            memcpy(alphaF, b->alphaOut, (size_t)n);
            if (mark != NULL) {
                memcpy(markF, mark, (size_t)n);
                memset(mark, 0, (size_t)n);
            }
            memcpy(row, row0, (size_t)n * 2);
            memcpy(b->alphaOut, alpha0, (size_t)n);
            BlendLineT(b, row, enableLine, layer1, 0, 1);
            for (x = 0; x < n; x++) {
                if (rowF[x] != row[x] || ((row[x] & OPAQUE) && alphaF[x] != b->alphaOut[x]) ||
                    (mark != NULL && markF[x] != mark[x])) {
                    d++;
                    if (first < 0) {
                        first = x;
                    }
                }
            }
            lines++;
            if (d) {
                bad++;
            }
            if (d && bad <= 30) {
                NitroPort_Log("[blendcheck] line %d: %d pixels differ, first x %d: %04x/%04x alpha %u/%u mark %u/%u "
                              "(fast/general); %u of %u lines",
                              b->y, d, first, rowF[first], row[first], alphaF[first], b->alphaOut[first],
                              mark != NULL ? markF[first] : 0, mark != NULL ? mark[first] : 0, bad, lines);
            } else if (lines % 5000u == 1) {
                NitroPort_Log("[blendcheck] %u lines checked, %u differed", lines, bad);
            }
            return;
        }
        BlendLineOverFade(b, row, layer1);
        return;
    }
    if (windows) {
        BlendLineT(b, row, enableLine, layer1, 1, 1);
    } else {
        BlendLineT(b, row, enableLine, layer1, 0, 1);
    }
}

/* BG0 acquires the newest finished image on both platforms. PC fills it
 * with the Stage 1 software rasterizer, 3DS with the PICA off-screen worker.
 * A held image is never overwritten by its producer during DrawEngine. */

/* (a diagnosis: engine A's drawing by stage, in ticks, while
 * NitroPort_Render2DStageOn: the setup before the lines, the sprites'
 * lines, the snapshots of what's in front of the 3D, the blends, all the
 * lines; and [5] the drawings counted) */
int NitroPort_Render2DStageOn;
uint64_t NitroPort_Render2DStage[8];   /* (6: each line's start, its marks; 7: its end, the backdrop) */
/* (the setup by part: the palettes, the BGs' decisions, the sign's and a GPU
 * BG's and the 3D's, the sprites' sort and art, the rest; 5-9 the decisions'
 * own: splits, the pictures' look-up, band fills, tall edges, tall windows) */
uint64_t NitroPort_Render2DSetupPart[10];
#define STAGE_T0(v) uint64_t v = (e->isA && NitroPort_Render2DStageOn) ? ClockNow() : 0
#define STAGE_ADD(k, v) \
    do { \
        if (v) NitroPort_Render2DStage[k] += ClockNow() - (v); \
    } while (0)

/* (split) The layers in front of the 3D, from the line as drawn so far
 * (row, with each pixel's layer in layer1): into split->over and
 * split->overAlpha, blended among themselves or marked to blend with the
 * 3D (BlendLineOver), or brightened or darkened. */
static void SnapshotOver(NitroRender2DSplit *split, BlendLineState *blendState, const u16 *row,
                         int y, int nlist, BOOL blend2, int flags, int effect, int evy,
                         u16 bldcnt, const u8 *enableLine, const u8 *layer1)
{
    int w = blendState->width;
    u16 *over = split->over + y * w;
    u8 *alpha = split->overAlpha + y * w;
    int x;

    memcpy(over, row, (size_t)w * sizeof(u16));
    if (blend2) {
        blendState->y = y;
        blendState->nlist = nlist;
        blendState->alphaOut = alpha;
        BlendLineOver(blendState, over, enableLine, layer1, (flags & T_WINDOW) != 0);
        if (blendState->e->isA && effect >= 2) {
            sEvyLine[y] |= 4;
        }
        return;
    }
    if (NitroPort_Render2DFast && (effect < 2 || !(bldcnt & 0x1F))) {
        /* (no brightness effect on them: each pixel's alpha 16, nothing
         * noted; the field's lines, every one drawn: 2026-12-14) */
        memset(alpha, 16, (size_t)w);
        return;
    }
    {
        /* (engine A: the colours before the effect noted, sEvyOver) */
        u16 *before = blendState->e->isA && effect >= 2 ? sEvyOver + y * w : NULL;
        int noted = 0;

        for (x = 0; x < w; x++) {
            u16 c = over[x];

            alpha[x] = 16;
            if ((c & OPAQUE) && effect >= 2 && (enableLine[x] & 0x20) && (bldcnt & (1 << layer1[x]))) {
                if (before != NULL) {
                    before[x] = c;
                    noted = 1;
                }
                over[x] = (u16)((effect == 2 ? Brighten(c & 0x7FFF, evy) : Darken(c & 0x7FFF, evy)) | OPAQUE);
            } else if (before != NULL) {
                before[x] = 0;
            }
        }
        if (noted) {
            sEvyLine[y] |= 2;
        }
    }
}

/* Drawn in two layers for a compositor that puts the 3D in between
 * (split != NULL): out gets what's behind the 3D (the picture without BG0),
 * split->over the layers in front of it (OPAQUE where they cover it, 0
 * elsewhere) with each pixel's alpha over the 3D in split->overAlpha. Where
 * a window hides the 3D, over shows what's behind it. Brightness effects
 * on the 3D itself and the master brightness are left to the compositor
 * (split->tint3d, split->masterBright). */

void NitroPort_Render2DDebugBgOnly(int bg)
{
    sDebugBgOnly = bg;
    sDebugRedraw = 1;
}

void NitroPort_Render2DDebugBgOff(int bg)
{
    sDebugBgOff = bg;
    sDebugRedraw = 1;
}

static inline __attribute__((always_inline)) void DrawEngineT(Engine *e, u16 *out, NitroRender2DSplit *split,
                                                              int fixedWidth)
{
    /* Each engine has its own (they may be drawn at the same time, on two
     * CPU cores). */
    EngineWork *work = &sWork[e->isA ? 0 : 1];
    ObjLine *objLine = &work->objLine;
    ObjFrame *objFrame = &work->objFrame;
    u8 *enableLine = work->enableLine;
    u8 *layer1 = work->layer1;
    LineLayer list[8];   /* the line's layers, front to back */
    int nlist;
    s8 entryOf[5 + 3];   /* (blend2) each BG's place in the list; the OBJs' at 4 + priority */
    const u8 *io = e->io;
    u32 dispcnt = Rd32(io, 0);
    u16 bgcnt[4];
    int kind[4];
    const u16 *gx3dPixels = NULL;
    const u8 *gx3dAlpha = NULL;
    const u8 *alpha3d = work->alpha3d;   /* BG0's 3D alpha on the line being drawn */
    int gx3dTranslucent = 0;   /* the 3D image has pixels of alpha 1-30 */
    u16 bldcnt = Rd16(io, 0x50);
    u16 bldalpha = Rd16(io, 0x52);
    int eva = bldalpha & 31, evb = (bldalpha >> 8) & 31;
    int evy = Rd16(io, 0x54) & 31;
    int effect = (bldcnt >> 6) & 3;
    u16 win0h = Rd16(io, 0x40), win1h = Rd16(io, 0x42);
    u16 win0v = Rd16(io, 0x44), win1v = Rd16(io, 0x46);
    u16 winin = Rd16(io, 0x48), winout = Rd16(io, 0x4A);
    BOOL anyWindow = (dispcnt & 0xE000) != 0;
    u16 backdrop = PlttColor(e->bgPltt, 0);
    BOOL blend2;   /* some pixels may blend two layers */
    BOOL recordSecond = FALSE;   /* (the line's) Target.second noted */
    u32 special;   /* (blend2) the layers whose pixels may not just show as they are */
    int flags;     /* how layers go into the line, when only the front one matters */
    BlendLineState blendState;
    /* (the DS's own width known to the compiler: its loops as before) */
    const int width = fixedWidth ? fixedWidth : e->width;
    BOOL snapped;  /* (split) this line's layers in front of the 3D are noted */
    int y, x, bg, p;

    STAGE_T0(stSetup);
    /* (and the setup by part: the palettes; the BGs' decisions; the sign's,
     * a GPU BG's and the 3D's; the sprites' sort and art; the rest) */
    uint64_t setupAt = stSetup;
#define SETUP_PART(k)                                                        \
    do {                                                                     \
        if (setupAt) {                                                       \
            uint64_t now_ = ClockNow();                                      \
            NitroPort_Render2DSetupPart[k] += now_ - setupAt;                \
            setupAt = now_;                                                  \
        }                                                                    \
    } while (0)
    if (eva > 16) {
        eva = 16;
    }
    if (evb > 16) {
        evb = 16;
    }
    if (evy > 16) {
        evy = 16;
    }
    FindExtPalettes(e);
    MakePalettes(e);
    SETUP_PART(0);
    for (bg = 0; bg < 4; bg++) {
        bgcnt[bg] = Rd16(io, 8 + bg * 2);
        kind[bg] = (dispcnt & (0x100u << bg)) ? BgKind(e, bg, dispcnt) : BG_NONE;
        if (kind[bg] == BG_LARGE) {
            kind[bg] = BG_NONE;   /* large-bitmap mode still unsupported */
        }
    }
    if (sDebugBgOff >= 0 && sDebugBgOff < 4) {
        /* (debug) one BG left out, the rest as they are */
        kind[sDebugBgOff] = BG_NONE;
    }
    if (sDebugBgOnly == -2) {
        /* (debug) the sprites alone, over white */
        for (bg = 0; bg < 4; bg++) {
            kind[bg] = BG_NONE;
        }
        backdrop = 0x7FFF;
    } else if (sDebugBgOnly >= 0) {
        /* (debug) one BG alone, without the sprites */
        for (bg = 0; bg < 4; bg++) {
            if (bg != sDebugBgOnly) {
                kind[bg] = BG_NONE;
            }
        }
        dispcnt &= ~0x1000u;
    }
    if (e->isA && kind[0] == BG_3D && split == NULL) {
        e->height = H;   /* (a tall picture with the 3D: only in two layers, the 3D on the DS's lines) */
    }
    if (fixedWidth == 0) {
        if (e->top == 0) {
            /* (a tall field: no pictures split, no hand-drawn ones: those
             * are the DS's lines' at the wider screen's 320) */
            DecideSplits(e, kind, bgcnt, dispcnt);
            SETUP_PART(5);
            LookUpArt(e, kind, bgcnt, dispcnt);
            SETUP_PART(6);
        }
        DecideBandFills(e, kind, bgcnt, dispcnt);
        SETUP_PART(7);
        DecideTallEdges(e, kind, bgcnt, dispcnt);
        SETUP_PART(8);
        DecideTallWindows(e, kind);
        SETUP_PART(9);
    }
    SETUP_PART(1);
    if (split != NULL) {
        split->has3d = e->isA && kind[0] == BG_3D;
        split->prio3d = bgcnt[0] & 3;
        split->scroll3d = split->has3d ? (Rd16(io, 0x10) - e->shift3d) & 0x1FF : 0;
        /* (a brightness effect at strength 0 changes nothing: the game
         * leaves BLDCNT 0081 with BLDY 0 in the field, which sent every
         * frame to the CPU's compose) */
        split->tint3d = (split->has3d && effect >= 1 && (bldcnt & 1) && !(effect >= 2 && evy == 0)) ? effect : 0;
        split->evy = evy;
        split->eva = eva;
        split->evb = evb;
        split->blend3d = (bldcnt >> 8) & 0x3F;
        split->backdrop = backdrop;
        if (split->has3d) {
            /* Drawn without BG0: the layers in front of it are noted as
             * the line reaches it. */
            kind[0] = BG_NONE;
        }
        /* A BG the compositor draws itself (NitroRender2DSplit.gpuBgs):
         * left out, with what it needs to draw it. */
        if (split->has3d && split->gpuBgs && (split->gpuCircleOn != 3 || e->bandBg >= 0)) {
            int gb = split->gpuCircleOn == 3 ? e->bandBg : GpuBgOf(io, e->oam, e->lines != NULL, split->gpuBgs);

            if (gb < 0 && split->gpuCircleOn != 3) {
                gb = GpuBgEmptyWindowOf(io, e->oam, e->lines != NULL, split->gpuBgs);
            }

            if (gb >= 0 && kind[gb] == BG_TEXT) {
                u64 key = BgKeyCached(e, gb, BG_TEXT, bgcnt[gb], dispcnt);
                u32 i;

                for (i = 0; i < 0x200; i += 4) {
                    key = (key ^ Rd32(e->bgPltt, i)) * 0x100000001B3ull;
                }
                split->gpuBgLeftOut = 1 << gb;
                split->gpuBgEva = eva;
                split->gpuBgEvb = evb;
                split->gpuBgHofs = Rd16(io, 0x10 + gb * 4) & 0x1FF;
                split->gpuBgVofs = Rd16(io, 0x12 + gb * 4) & 0x1FF;
                split->gpuBgKey = key;
                kind[gb] = BG_NONE;
            }
        }
        /* A band of a BG the compositor draws itself, as it scrolls
         * (NitroRender2DSplit.gpuSigns: the place name sign): left out, with
         * where it is and its picture's key. (Not with a hand-drawn picture
         * of it: that's looked up by its scroll.) */
        if (e->isA) {
            int sb = -1, sy = 0, srows = 0, srow0 = 0;

            if (split->gpuSigns) {
                /* (the canvas, for the frames' notes: NitroPort_Render2DSignNow) */
                while (__atomic_test_and_set(&sSignCanvas.lock, __ATOMIC_ACQUIRE)) {
                }
                memset(&sSignCanvas.layout, 0, sizeof(sSignCanvas.layout));
                sSignCanvas.layout.gpuSigns = split->gpuSigns;
                sSignCanvas.layout.width = split->width;
                sSignCanvas.layout.origin = split->origin;
                sSignCanvas.layout.anchorWindows = split->anchorWindows;
                sSignCanvas.layout.top = split->top;
                sSignCanvas.layout.height = split->height;
                sSignCanvas.layout.stretch = split->stretch;
                sSignCanvas.layout.gpuObjs = split->gpuObjs;   /* (a weather's sprites under it) */
                sSignCanvas.valid = 1;
                __atomic_clear(&sSignCanvas.lock, __ATOMIC_RELEASE);
            }
            /* (with a band of columns too, the gate's wipe; not a band of
             * lines, a building's door: as before 2026-11-04 there) */
            if (split->has3d && split->gpuSigns &&
                (split->gpuCircleOn == 0 || (split->gpuCircleOn == 2 && split->gpuCircleX != 0))) {
                sb = GpuSignOf(split, e->taken ? e->taken->io : NitroPort_IoReg, e->oam, e->lines != NULL, e->bgVram,
                               split->gpuCircleOn == 2 ? e->insideWindow : -1, &sy, &srows, &srow0);
            }
            if (sb >= 0 && (kind[sb] != BG_TEXT || e->art[sb] != NULL)) {
                sb = -1;
            }
            if (sb >= 0) {
                u64 key = BgKeyCached(e, sb, BG_TEXT, bgcnt[sb], dispcnt);
                u32 i;

                for (i = 0; i < 0x200; i += 4) {
                    key = (key ^ Rd32(e->bgPltt, i)) * 0x100000001B3ull;
                }
                /* (and what decides its band's look but its vertical scroll:
                 * its horizontal one, the canvas, the windows moved) */
                key = (key ^ (u64)(Rd16(io, 0x10 + sb * 4) & 0x1FF)) * 0x100000001B3ull;
                key = (key ^ (u64)(u32)(sy * 65536 + srows)) * 0x100000001B3ull;
                key = (key ^ ((u64)(u32)e->width << 32 | (u32)e->origin << 16 | (u32)e->top)) * 0x100000001B3ull;
                key = (key ^ ((u64)e->clip[sb] << 8 | e->anchorWindows)) * 0x100000001B3ull;
                key = (key ^ (u64)(e->taken ? e->taken->winSerial : NitroPort_WideWindowsSerial())) * 0x100000001B3ull;
                split->gpuSignLeftOut = 1 << sb;
                split->gpuSignY = sy;
                split->gpuSignRows = srows;
                split->gpuSignVofs = Rd16(e->taken ? e->taken->io : NitroPort_IoReg, 0x12 + sb * 4) & 0x1FF;
                split->gpuSignKey = key;
                split->gpuSignContent =
                    SignContentOf(e->taken ? e->taken->io : NitroPort_IoReg, e->bgVram, sb, srow0, srows);
                kind[sb] = BG_NONE;
            }
            __atomic_store_n(&sSignDrawn, sb, __ATOMIC_RELEASE);
        }
    } else if (e->isA && kind[0] == BG_3D) {
        gx3dPixels = NitroPort_Gx3dAcquireImage();
        gx3dAlpha = gx3dPixels != NULL ? NitroPort_Gx3dImageAlpha(gx3dPixels) : NULL;
        gx3dTranslucent = gx3dAlpha != NULL && NitroPort_Gx3dImageTranslucent(gx3dPixels);
    }
    SETUP_PART(2);
    objFrame->blends = 0;
    objFrame->artCount = 0;
    if (dispcnt & 0x1000) {
        SortObjs(e, objFrame);
        if (fixedWidth == 0) {
            LookUpObjArt(e, objFrame, dispcnt, -1);
        }
    } else {
        objFrame->count = 0;
    }
    SETUP_PART(3);
    /* The sprites the compositor draws itself (NitroRender2DSplit.gpuObjs):
     * left out, when they can be. */
    if (split != NULL && GpuObjsLeaveOut(e, objFrame, dispcnt, split)) {
        objFrame->count = 0;
        memset(objFrame->lineCount, 0, sizeof(objFrame->lineCount));
        /* (the sprites only, DrawChanged: the layers as they are) */
        if (sObjsOnly[e->isA ? 0 : 1]) {
            sObjsOnlyDone[e->isA ? 0 : 1] = 1;
            return;
        }
    }
    if (!anyWindow) {
        memset(enableLine, 0x3F, (size_t)width);
    }
    /* Blending two layers needs second targets, and alpha blending of some
     * first target that's on screen, or OBJs or 3D pixels that blend by
     * themselves; otherwise each pixel shows its front-most layer, perhaps
     * brightened or darkened. (Battles set alpha blending with no first
     * target on the upper screen, and with BG1 on the touch screen while
     * BG1 is off: no pixel blends.) */
    {
        u32 shown = 0x20;   /* the backdrop */

        for (bg = 0; bg < 4; bg++) {
            if (kind[bg] != BG_NONE) {
                shown |= 1u << bg;
            }
        }
        if (dispcnt & 0x1000) {
            shown |= 0x10;
        }
        blend2 = (bldcnt & 0x3F00) &&
                 ((effect == 1 && (bldcnt & shown)) || objFrame->blends || gx3dTranslucent);
    }
    special = (effect != 0 ? (bldcnt & 0x1Fu) : 0) | (gx3dTranslucent ? 0x01u : 0) |
              (objFrame->blends ? 0x10u : 0);
    flags = (anyWindow ? T_WINDOW : 0) | (effect >= 2 ? T_LAYER : 0);
    if (split != NULL && split->has3d) {
        flags |= T_LAYER;   /* (the layers in front of the 3D: which is which) */
    }
    blendState.alphaOut = NULL;
    blendState.width = width;   /* (split: each line's, in SnapshotOver) */
    blendState.e = e;
    blendState.work = work;
    blendState.kind = kind;
    blendState.bgcnt = bgcnt;
    blendState.dispcnt = dispcnt;
    blendState.gx3dPixels = gx3dPixels;
    blendState.gx3dAlpha = gx3dAlpha;
    blendState.alpha3d = &alpha3d;
    blendState.list = list;
    blendState.entryOf = entryOf;
    blendState.objLine = objLine;
    blendState.special = special;
    blendState.bldcnt = bldcnt;
    blendState.backdrop = backdrop;
    blendState.effect = effect;
    blendState.eva = eva;
    blendState.evb = evb;
    blendState.evy = evy;

    /* (an H-blank effect) Each line's registers: the BGs' scroll, the
     * windows (where they are, which ones show, what's in and out of them)
     * and the 3D's scroll, as the game set them for it. The colour effects
     * and the rest are the frame's. */
    if (e->lines != NULL) {
        u8 *lineIo = work->lineIo;
        int off = e->isA ? 0 : 0x1000;

        memcpy(lineIo, e->ioAll, sizeof(work->lineIo));
        e->ioAll = lineIo;
        e->io = lineIo + off;
    }
    if (split != NULL) {
        split->scroll3dLines = 0;
        /* The windows the compositor draws itself (NitroRender2DSplit.
         * gpuSpans): each line's part they show, when they can be left out
         * (a battle's start stretched: the DS's canvas, its lines). */
        split->gpuSpansOn = 0;
        if (split->gpuSpans && split->stretch && split->has3d && e->isA && e->lines != NULL && e->top == 0 &&
            e->height == H && e->h3d == H && width == W && e->origin == 0 && e->shift3d == 0 && !e->noWindows &&
            !e->circles[0].on && !e->circles[1].on) {
            int slices;

            split->gpuSpansOn =
                LinesSpans(e->lines, split->windowsToEdge != 0, split->spanLo, split->spanHi, NULL, &slices) && slices;
        }
    }

    SETUP_PART(4);
    STAGE_ADD(0, stSetup);
    if (stSetup) {
        NitroPort_Render2DStage[5]++;
    }
    STAGE_T0(stLines);
    for (y = e->lineLo; y < (e->lineHi < 0 ? e->height : e->lineHi); y++) {
        u16 *row = out + y * width;
        BOOL objs;
        Target t = { 0 };

        if (e->lineMask != NULL && !e->lineMask[y]) {
            continue;   /* (as the picture had it) */
        }
        STAGE_T0(stLineStart);
        if (e->isA) {
            /* (the line's marks made again as it's drawn: sEvaMark) */
            sEvaCpuLine[y] = 0;
            sEvaMarkLine[y] = 0;
            sEvyLine[y] = e->lines != NULL ? 4 : 0;   /* (an H-blank effect: BLDY may be the line's) */
            if (split != NULL) {
                memset(sEvaMark + y * width, 0, (size_t)width);
            }
        }

        if (e->lines != NULL) {
            u8 *lineRegs = (u8 *)e->io;
            u32 lineDispcnt;

            /* (a tall picture's lines past the DS's: its last line's; a
             * tall field's above them: its first's) */
            {
                int ds = y - e->top;

                memcpy(lineRegs, e->lines[ds < 0 ? 0 : ds < H ? ds : H - 1], NITRO_LINE_REGS);
                if (e->top) {
                    ShiftDown(e, lineRegs);
                }
            }
            lineDispcnt = Rd32(lineRegs, 0);
            dispcnt = (dispcnt & ~0xE000u) | (lineDispcnt & 0xE000u);
            win0h = Rd16(lineRegs, 0x40);
            win1h = Rd16(lineRegs, 0x42);
            win0v = Rd16(lineRegs, 0x44);
            win1v = Rd16(lineRegs, 0x46);
            winin = Rd16(lineRegs, 0x48);
            winout = Rd16(lineRegs, 0x4A);
            anyWindow = (dispcnt & 0xE000) != 0;
            flags = (flags & ~T_WINDOW) | (anyWindow ? T_WINDOW : 0);
            if (!anyWindow) {
                memset(enableLine, 0x3F, (size_t)width);
            }
            if (split != NULL && split->has3d && y - e->top >= 0 && y - e->top < H) {
                int scroll = (Rd16(lineRegs, 0x10) - e->shift3d) & 0x1FF;

                split->scroll3dLine[y - e->top] = (short)scroll;
                split->scroll3dLines |= scroll != split->scroll3d;
            }
        }
        STAGE_ADD(6, stLineStart);
        {
            STAGE_T0(stObj);
            objs = DrawObjs(e, objFrame, dispcnt, y, objLine);
            STAGE_ADD(1, stObj);
        }

        /* Which layers and effects each pixel shows (the windows): window
         * 0 over window 1 over the OBJ window over the outside. */
        if (anyWindow && e->noWindows) {
            memset(enableLine, e->insideWindow, (size_t)width);   /* (a circle the compositor draws: all inside it) */
        } else if (anyWindow) {
            memset(enableLine, winout & 0x3F, (size_t)width);
            if ((dispcnt & 0x8000) && objs) {
                for (x = objLine->x0; x < objLine->x1; x++) {
                    if (objLine->window[x]) {
                        enableLine[x] = (winout >> 8) & 0x3F;
                    }
                }
            }
            if ((dispcnt & 0x4000) && e->circles[1].on) {
                CircleRange(enableLine, &e->circles[1], y - e->top, (winin >> 8) & 0x3F, e->origin, width);
            } else if ((dispcnt & 0x4000) && InRange(y, win1v >> 8, win1v & 0xFF)) {
                FillRange(enableLine, win1h >> 8, win1h & 0xFF, (winin >> 8) & 0x3F, e->origin, width, split != NULL && split->windowsToEdge);
            }
            if ((dispcnt & 0x2000) && e->circles[0].on) {
                CircleRange(enableLine, &e->circles[0], y - e->top, winin & 0x3F, e->origin, width);
            } else if ((dispcnt & 0x2000) && InRange(y, win0v >> 8, win0v & 0xFF)) {
                FillRange(enableLine, win0h >> 8, win0h & 0xFF, winin & 0x3F, e->origin, width, split != NULL && split->windowsToEdge);
            }
        }

        t.row = row;
        t.layerOf = layer1;
        t.enable = enableLine;
        t.filled = 0;
        memset(row, 0, (size_t)width * sizeof(u16));
        nlist = 0;
        snapped = FALSE;
        /* (alpha blending, no 3D on the line: each pixel's layer behind
         * noted as the layers are drawn, every layer drawn until each pixel
         * has it; the blend searched the layers behind each pixel, and drew
         * a text BG's line again for it: the menus' BG2 over BG3, 14 of a
         * full picture's 22 ms, 2026-12-03) */
        recordSecond = blend2 && !(split != NULL && split->has3d && y < e->h3d) && SecondOn();
        t.second = work->second;
        t.secondLayer = work->secondLayer;
        t.secondFilled = 0;
        if (recordSecond) {
            memset(work->second, 0, (size_t)width * sizeof(u16));
        }
        blendState.second = NULL;
        blendState.secondLayer = NULL;

        /* The layers front to back (the OBJs of priority 0, the BGs of
         * priority 0 by number, the OBJs of priority 1, ...), until every
         * pixel has its front layer: the layers behind aren't even drawn
         * (when two layers blend, only if a pixel needs the one behind). */
        for (p = 0; p < 4; p++) {
            int slot;

            for (slot = -1; slot < 4; slot++) {
                const u16 *px = NULL;
                const u8 *prioOf = NULL;
                int layer, x0 = 0, x1 = width;

                if (slot == 0 && split != NULL && split->has3d && p == split->prio3d && y < e->h3d) {
                    /* The 3D's place among the layers: what's drawn so far
                     * is in front of it. */
                    {
                        STAGE_T0(stSnap);
                        SnapshotOver(split, &blendState, row, y, nlist, blend2, flags, effect,
                                     evy, bldcnt, enableLine, layer1);
                        STAGE_ADD(2, stSnap);
                    }
                    snapped = TRUE;
                    /* What's behind the 3D is drawn without them. */
                    memset(row, 0, (size_t)width * sizeof(u16));
                    t.filled = 0;
                    nlist = 0;
                }
                if (slot < 0) {
                    if (!objs || !(objLine->prios & (1 << p))) {
                        continue;
                    }
                    layer = SLOT_OBJ;
                    prioOf = objLine->prio;
                    x0 = objLine->x0;
                    x1 = objLine->x1;
                } else {
                    bg = slot;
                    if (kind[bg] == BG_NONE || (bgcnt[bg] & 3) != p) {
                        continue;
                    }
                    layer = bg;
                }
                if (blend2) {
                    /* Noted, for the pixels that need the layer behind
                     * their front one: its own line (px) is drawn then. */
                    entryOf[layer == SLOT_OBJ ? 4 + p : layer] = (s8)nlist;
                    list[nlist].layer = (u8)layer;
                    list[nlist].p = (u8)p;
                    list[nlist].px = layer == SLOT_OBJ ? objLine->color : NULL;
                    list[nlist].prioOf = prioOf;
                    list[nlist].x0 = (short)x0;
                    list[nlist].x1 = (short)x1;
                    nlist++;
                }
                if (t.filled >= width) {
                    if (!blend2) {
                        break;
                    }
                    if (!recordSecond || t.secondFilled >= width) {
                        continue;
                    }
                }
                t.layer = (u8)layer;
                t.bit = (u8)(1 << layer);
                if (layer == SLOT_OBJ) {
                    px = objLine->color;
                } else if (kind[bg] == BG_TEXT) {
                    /* straight into the line (the pictures drawn with it
                     * first: in front of it) */
                    int px0, px1;

                    if (((e->picBgs >> bg) & 1) &&
                        PicturesOnLine(e, bg, y, work->picLine, TRUE, &px0, &px1)) {
                        Merge(&t, work->picLine, NULL, p, px0, px1, blend2 ? flags | T_LAYER | (recordSecond ? T_SECOND : 0) : flags);
                    }
                    DrawTextBg(e, bg, bgcnt[bg], dispcnt, y, &t, blend2 ? flags | T_LAYER | (recordSecond ? T_SECOND : 0) : flags);
                    continue;
                } else {
                    px = LayerLine(e, work, bg, kind[bg], bgcnt[bg], dispcnt, y,
                                   gx3dPixels, gx3dAlpha, &alpha3d);
                    if (blend2) {
                        list[nlist - 1].px = px;
                    }
                }
                Merge(&t, px, prioOf, p, x0, x1, blend2 ? flags | T_LAYER | (recordSecond ? T_SECOND : 0) : flags);
            }
        }

        if (split != NULL && split->has3d && !snapped && y < e->h3d) {
            /* (the line was full before the 3D's place: everything drawn
             * is in front of it, and nothing behind it was drawn; a tall
             * picture's lines past the DS's have no 3D: all of it behind) */
            STAGE_T0(stSnap2);
            SnapshotOver(split, &blendState, row, y, nlist, blend2, flags, effect, evy, bldcnt,
                         enableLine, layer1);
            STAGE_ADD(2, stSnap2);
            memset(row, 0, (size_t)width * sizeof(u16));
            nlist = 0;
        }
        STAGE_T0(stLineEnd);
        if (!blend2) {
            if (!(flags & T_LAYER)) {
                if (NitroPort_Render2DFast && t.filled == 0) {
                    Fill(row, backdrop, width);   /* (nothing drawn on it) */
                } else if (((uintptr_t)row & 3) == 0) {
                    /* Two pixels at a time: a pixel keeps its colour if
                     * drawn, else takes the backdrop. */
                    u32a *pair = (u32a *)row;
                    u32 back2 = (u32)backdrop * 0x10001u;

                    for (x = 0; x < width / 2; x++) {
                        u32 c = pair[x];
                        u32 drawn = (c >> 15) & 0x10001u;

                        pair[x] = (c & (drawn * 0x7FFFu)) | (back2 & ((drawn ^ 0x10001u) * 0xFFFFu));
                    }
                } else {
                    for (x = 0; x < width; x++) {
                        u16 c = row[x];

                        row[x] = (c & OPAQUE) ? (u16)(c & 0x7FFF) : backdrop;
                    }
                }
            } else if (NitroPort_Render2DFast && !(bldcnt & 0x3F) && t.filled == 0) {
                /* (nothing drawn on it: the backdrop, all of it) */
                Fill(row, backdrop, width);
            } else if (NitroPort_Render2DFast && !(bldcnt & 0x3F) && ((uintptr_t)row & 3) == 0) {
                /* (no layer a first target: none brightened or darkened,
                 * none noted; as the pairs above. The field's lines behind
                 * the 3D, every line drawn: 2026-12-14) */
                u32a *pair = (u32a *)row;
                u32 back2 = (u32)backdrop * 0x10001u;

                for (x = 0; x < width / 2; x++) {
                    u32 c = pair[x];
                    u32 drawn = (c >> 15) & 0x10001u;

                    pair[x] = (c & (drawn * 0x7FFFu)) | (back2 & ((drawn ^ 0x10001u) * 0xFFFFu));
                }
                if (width & 1) {
                    u16 c = row[width - 1];

                    row[width - 1] = (c & OPAQUE) ? (u16)(c & 0x7FFF) : backdrop;
                }
            } else {
                /* brighten or darken the layers chosen (engine A's
                 * colours before it noted: sEvyUnder) */
                u16 *before = e->isA && split != NULL ? sEvyUnder + y * width : NULL;
                int noted = 0;

                for (x = 0; x < width; x++) {
                    u16 c = row[x];
                    int top = (c & OPAQUE) ? layer1[x] : 5;

                    c = (c & OPAQUE) ? (u16)(c & 0x7FFF) : backdrop;
                    if ((enableLine[x] & 0x20) && (bldcnt & (1 << top))) {
                        if (before != NULL) {
                            before[x] = (u16)(c | OPAQUE);
                            noted = 1;
                        }
                        c = effect == 2 ? Brighten(c, evy) : Darken(c, evy);
                    } else if (before != NULL) {
                        before[x] = 0;
                    }
                    row[x] = c;
                }
                if (noted) {
                    sEvyLine[y] |= 1;
                }
            }
        } else {
            /* Each pixel has its front layer; some blend with the one behind. */
            STAGE_T0(stBlend);
            blendState.y = y;
            blendState.nlist = nlist;
            if (recordSecond) {
                blendState.second = work->second;
                blendState.secondLayer = work->secondLayer;
            }
            BlendLine(&blendState, row, enableLine, layer1, anyWindow);
            STAGE_ADD(3, stBlend);
            if (e->isA && effect >= 2) {
                sEvyLine[y] |= 4;
            }
        }
        if (split != NULL && split->has3d && anyWindow && y < e->h3d && !split->gpuSpansOn) {
            /* Where a window hides the 3D, what's behind it shows. (Not
             * with the windows left out: the compositor draws the backdrop
             * there, with the 3D's lines as they move.) */
            u16 *over = split->over + y * width;
            u8 *alpha = split->overAlpha + y * width;

            if (e->isA && effect >= 2) {
                sEvyLine[y] |= 4;   /* (the row's colours copied into over) */
            }
            for (x = 0; x < width; x++) {
                if (enableLine[x] & 1) {
                    continue;
                }
                if (!(over[x] & OPAQUE)) {
                    over[x] = (u16)(row[x] | OPAQUE);
                } else if (alpha[x] < 16) {
                    /* (a pixel that would blend with the 3D blends with
                     * what's behind it instead) */
                    over[x] = (u16)(BlendIn16(over[x] & 0x7FFF, row[x], alpha[x], 16 - alpha[x]) | OPAQUE);
                    if (e->isA && sEvaMark[y * width + x]) {
                        sEvaCpuLine[y] = 1;   /* (a colour by EVA) */
                    }
                }
                if (e->isA) {
                    sEvaMark[y * width + x] = 0;
                }
                alpha[x] = 16;
            }
        }
        STAGE_ADD(7, stLineEnd);
        if (e->isA && y == sDebugLine) {
            int x0 = sDebugLineX < 0 ? 0 : sDebugLineX;

            /* (the line as drawn: each pixel's colour and front layer, the
             * windows' mask, and the sprites' own line there; a BG drawn
             * straight into the row leaves its own line stale) */
            for (x = x0; x < x0 + 16 && x < width; x++) {
                NitroPort_Log("[line] x %d row %04x en %02x lay %d obj %04x b0 %04x b1 %04x b2 %04x b3 %04x",
                              x, row[x], enableLine[x], layer1[x], objLine->color[x], work->lineOf[0][x],
                              work->lineOf[1][x], work->lineOf[2][x], work->lineOf[3][x]);
            }
            sDebugLine = -1;
        }
    }
    STAGE_ADD(4, stLines);
    /* (the windows left out) Only with nothing in front of the 3D, so all
     * that moves at 60 frames a second is the compositor's: else (a
     * trainer's battle start, its Poké Ball's halves sprites going with the
     * screen's) the windows go back in, as above (where they hide the 3D,
     * over shows nothing yet: what's behind it). */
    if (split != NULL && split->gpuSpansOn) {
        int k, front = 0;

        for (k = 0; k < width * H && !front; k++) {
            front = (split->over[k] & OPAQUE) != 0;
        }
        if (front) {
            if (e->isA && effect >= 2) {
                memset(sEvyLine, 4, sizeof(sEvyLine));
            }
            for (y = 0; y < H; y++) {
                for (x = 0; x < width; x++) {
                    if (x < split->spanLo[y] || x >= split->spanHi[y]) {
                        split->over[y * width + x] = (u16)(out[y * width + x] | OPAQUE);
                        split->overAlpha[y * width + x] = 16;
                        if (e->isA) {
                            sEvaMark[y * width + x] = 0;
                        }
                    }
                }
            }
            split->gpuSpansOn = 0;
        }
    }
    if (e->isA && split != NULL) {
        sEvaOver = split->overAlpha;
        sEvaW = width;
        sEvaH = e->lineHi < 0 ? e->height : e->lineHi;
        sEvaMarked = 1;
        sEvyOut = out;
        sEvyOverOut = split->over;
    }
    /* Release only after every scanline has been composited. */
    if(gx3dPixels)NitroPort_Gx3dReleaseImage(gx3dPixels);
}

static void DrawEngine(Engine *e, u16 *out, NitroRender2DSplit *split)
{
    if (e->width == W) {
        DrawEngineT(e, out, split, W);
    } else {
        DrawEngineT(e, out, split, 0);
    }
}

static void MasterBrightness(u16 *out, u16 reg, int n)
{
    int mode = reg >> 14;
    int factor = reg & 31;
    int i;

    if (factor > 16) {
        factor = 16;
    }
    if (factor == 0 || (mode != 1 && mode != 2)) {
        return;
    }
    if (factor == 16) {
        /* all the way: white or black */
        for (i = 0; i < n; i++) {
            out[i] = mode == 1 ? 0x7FFF : 0;
        }
        return;
    }
    for (i = 0; i < n; i++) {
        out[i] = mode == 1 ? Brighten(out[i], factor) : Darken(out[i], factor);
    }
}

static void Fill(u16 *out, u16 color, int n)
{
    int i = 0;

    if (((uintptr_t)out & 2) && n > 0) {
        out[i++] = color;
    }
    {
        /* (two pixels a word, four words a turn) */
        u32a *w = (u32a *)(out + i);
        u32 c2 = (u32)color * 0x10001u;
        int words = (n - i) / 2, k = 0;

        for (; k + 4 <= words; k += 4) {
            w[k] = c2;
            w[k + 1] = c2;
            w[k + 2] = c2;
            w[k + 3] = c2;
        }
        for (; k < words; k++) {
            w[k] = c2;
        }
        i += words * 2;
    }
    if (i < n) {
        out[i] = color;
    }
}

/* (wider canvas) The screen's parts (port_wide.c): the splits made into
 * parts (the part left of the split, the part right of it, the column
 * drawn on between), then the game's parts; its sprite moves first in
 * line, and the 3D's. */
static void SetUpParts(Engine *e)
{
    NitroWideSplit splits[NITRO_WIDE_MAX_SPLITS];
    NitroWidePart game[NITRO_WIDE_MAX_PARTS];
    int eng = e->isA ? 0 : 1, ns, ng, i;

    if (e->taken != NULL) {
        /* (as they were when the display state was taken) */
        ns = e->taken->nsplits;
        ng = e->taken->nparts;
        memcpy(splits, e->taken->splits, (size_t)ns * sizeof(*splits));
        memcpy(game, e->taken->parts, (size_t)ng * sizeof(*game));
    } else {
        ns = NitroPort_WideSplits(eng, splits);
        ng = NitroPort_WideParts(eng, game);
    }

    for (i = 0; i < ns; i++) {
        const NitroWideSplit *sp = &splits[i];
        NitroWidePart *p = &e->parts[e->nParts];

        /* (the gap's column first: the parts drawn over it, as before
         * when they overlap) */
        memset(p, 0, 3 * sizeof(*p));
        p[0].kind = p[1].kind = NITRO_WIDE_MOVE;
        p[0].bgs = p[1].bgs = p[2].bgs = sp->bgs;
        p[0].top = p[1].top = p[2].top = (s16)sp->top;
        p[0].bottom = p[1].bottom = p[2].bottom = (s16)sp->bottom;
        p[0].x0 = -0x7FFF;   /* (from the DS's first column, and to its last: PartRuns) */
        p[0].x1 = p[1].x0 = sp->x;
        p[1].x1 = 0x7FFF;
        p[0].dx = sp->left;
        p[1].dx = sp->right;
        e->nParts += 2;
        if (sp->fill && sp->left < sp->right) {
            /* the gap's column under the two parts */
            p[2] = p[1];
            p[1] = p[0];
            p[0].kind = NITRO_WIDE_FILL;
            p[0].x0 = (s16)(sp->x + sp->left);
            p[0].x1 = (s16)(sp->x + sp->right);
            p[0].dx = 0;
            p[0].col = sp->x;
            e->nParts++;
        }
        e->partBgs |= sp->bgs;
    }
    for (i = 0; i < ng; i++) {
        const NitroWidePart *p = &game[i];

        switch (p->kind) {
        case NITRO_WIDE_MOVE:
        case NITRO_WIDE_FILL:
        case NITRO_WIDE_SHOW:
            e->parts[e->nParts++] = *p;
            e->partBgs |= p->bgs & 0x0F;
            if (p->kind == NITRO_WIDE_MOVE) {
                e->movedBgs |= p->bgs & 0x0F;
            }
            break;
        case NITRO_WIDE_OBJS:
            if (e->nObjMove < OBJ_MOVES_MAX) {
                e->objMove[e->nObjMove].x0 = p->x0;
                e->objMove[e->nObjMove].x1 = p->x1;
                e->objMove[e->nObjMove].y0 = p->top;
                e->objMove[e->nObjMove].y1 = p->bottom;
                e->objMove[e->nObjMove].shift = p->dx;
                e->objMove[e->nObjMove].stretch = (short)(p->col != 0);
                e->nObjMove++;
                e->objsMoved = 1;
            }
            break;
        case NITRO_WIDE_SHIFT3D:
            e->shift3d = (short)(e->shift3d + p->dx);
            break;
        case NITRO_WIDE_PICTURE:
            SetUpPicture(e, p);
            break;
        case NITRO_WIDE_CLEAR:
            e->clearBgs |= (u8)(p->bgs & 0x0F);
            e->clearMask[p->dx & 15] |= (u16)p->col;
            break;
        case NITRO_WIDE_NO_ART:
            e->noArtBgs |= (u8)(p->bgs & 0x0F);
            break;
        }
    }
}

/* (a tall field: NitroRender2DSplit.top) An engine's registers as the
 * picture's lines see them, the DS's line 0 at line top: the BGs' maps
 * moved down (VOFS less top) and the windows (WIN0V, WIN1V; one from the
 * DS's top or to its bottom from the picture's). The OBJs: ReadObj; an
 * affine BG: DrawAffineBg. */
static void ShiftDown(const struct Engine *e, u8 *regs)
{
    int bg, k;

    for (bg = 0; bg < 4; bg++) {
        u16 v = Rd16(regs, 0x12 + bg * 4);

        Wr16(regs, 0x12 + bg * 4, (u16)((v & ~0x1FFu) | ((v - e->top) & 0x1FFu)));
    }
    for (k = 0; k < 2; k++) {
        u16 v = Rd16(regs, 0x44 + k * 2);
        int v0 = v >> 8, v1 = v & 0xFF;

        /* (an empty one, top = bottom, stays empty: the HM cut-in starts
         * its window at 192-192, a black block below the DS's lines when it
         * went on to the picture's bottom, 2026-10-30) */
        if (v0 == v1) {
            Wr16(regs, 0x44 + k * 2, 0);
            continue;
        }
        v0 = v0 == 0 ? 0 : v0 + e->top;
        v1 = v1 >= H || v1 == 0 ? e->height : v1 + e->top;
        Wr16(regs, 0x44 + k * 2, (u16)(((v0 > 255 ? 255 : v0) << 8) | (v1 > 255 ? 255 : v1)));
    }
}

/* Whether a line's registers (an H-blank effect's) are the frame's below
 * the windows' (0x40) and from DISP3DCNT (0x60, but its acknowledge bits),
 * DISPSTAT and VCOUNT aside (0x04-0x07: a line's copy has them 0, the
 * frame's the V-blank's; counted, no H-blank circle or band was ever left
 * to the compositor, 2026-10-31). From 0x40 to 0x60 is the caller's. */
static BOOL LineLikeFrame(const u8 *line, const u8 *io)
{
    return memcmp(line, io, 0x04) == 0 && memcmp(line + 0x08, io + 0x08, 0x40 - 0x08) == 0 &&
           ((Rd32(line, 0x60) ^ Rd32(io, 0x60)) & ~0x3000u) == 0 &&
           memcmp(line + 0x64, io + 0x64, NITRO_LINE_REGS - 0x64) == 0;
}

/* (NitroRender2DSplit.gpuCircle) The window of engine A's circle fade
 * the compositor can draw itself, from its registers (not a tall field's
 * shifted copy), lines and circles: the only window on, its circle on, no
 * layer outside it (and no colour effect on the backdrop there), all that's
 * shown shown inside it; with an H-blank effect, the lines differing only in
 * the windows' registers (and DISP3DCNT's acknowledge bits). Else -1. */
static int GpuCircleOf(const u8 *io, const u8 (*lines)[NITRO_LINE_REGS], const WindowCircle *circles)
{
    u32 dispcnt = Rd32(io, 0);
    u16 winin = Rd16(io, 0x48), winout = Rd16(io, 0x4A);
    int w, inside, y;

    if ((dispcnt & 0xE000) == 0x2000) {
        w = 0;
    } else if ((dispcnt & 0xE000) == 0x4000) {
        w = 1;
    } else {
        return -1;
    }
    if (!circles[w].on || ((dispcnt >> 16) & 3) != 1 || (winout & 0x1F) != 0) {
        return -1;
    }
    if ((winout & 0x20) && ((Rd16(io, 0x50) >> 6) & 3) != 0 && (Rd16(io, 0x50) & 0x20)) {
        return -1;   /* (the backdrop outside it brightened, darkened or blended) */
    }
    inside = (winin >> (w * 8)) & 0x3F;
    if ((((dispcnt >> 8) & 0x1F) & ~(u32)inside) != 0) {
        return -1;
    }
    for (y = 0; lines != NULL && y < H; y++) {
        if (!LineLikeFrame(lines[y], io) || memcmp(lines[y] + 0x48, io + 0x48, 0x60 - 0x48) != 0) {
            return -1;
        }
    }
    return w;
}

/* (GpuRowsOf) What a window's region of a line shows, its layers (in or
 * out, WININ's or WINOUT's): all that's shown (1), no layer (0: and no
 * colour effect on the backdrop there, black or the backdrop's colour), or
 * some (-1). */
static int GpuRowsRegion(const u8 *r, u32 layers, u8 mask)
{
    if ((mask & 0x1F) == 0) {
        return (mask & 0x20) && ((Rd16(r, 0x50) >> 6) & 3) != 0 && (Rd16(r, 0x50) & 0x20) ? -1 : 0;
    }
    return (layers & ~(u32)mask) == 0 ? 1 : -1;
}

/* (NitroRender2DSplit.gpuCircle, gpuCircleOn 2) Engine A's screen opening
 * or closing as a band of whole lines (walking out of a building: the
 * band in the middle 32 lines taller each step, every other frame), or of
 * columns from one side (leaving the gate between Route 208 and Hearthome
 * City: the screen shown from the right, or the left, 42 columns more each
 * step, every other frame), which the compositor can draw itself: the
 * only window on, the lines differing only in the windows' registers and
 * WININ/WINOUT (and DISP3DCNT's acknowledge bits); each line's part inside
 * it and outside it showing all that's shown or no layer (and no colour
 * effect on the backdrop: black, or the backdrop's colour), the same
 * columns of every line that shows something (all of them, or from the
 * left edge or to the right edge, every line, the 3D on), those lines
 * together. Its
 * window, its lines top to bottom - 1 (the DS's; top = bottom = 96 with
 * none), its columns left to right - 1 (0 to 256 all) and what its lines
 * show (*shown); else -1. With the window empty on every line (a band of
 * lines), as before 2026-11-04. Not with the window's circle on (circles:
 * NitroPort_SetWindowCircle's, the window a circle, not WIN0H/V's). */
static int GpuRowsOf(const u8 *io, const u8 (*lines)[NITRO_LINE_REGS], const WindowCircle *circles, int *top,
                     int *bottom, int *left, int *right, u8 *shown)
{
    u32 dispcnt = Rd32(io, 0), layers = (dispcnt >> 8) & 0x1F;
    int w, y, first = -1, last = -1, lo = 0, hi = W;
    int shownMask = -1;

    if ((dispcnt & 0xE000) == 0x2000) {
        w = 0;
    } else if ((dispcnt & 0xE000) == 0x4000) {
        w = 1;
    } else {
        return -1;
    }
    if (((dispcnt >> 16) & 3) != 1) {
        return -1;
    }
    for (y = 0; y < H; y++) {
        const u8 *r = lines != NULL ? lines[y] : io;
        u16 winh = Rd16(r, 0x40 + w * 2), winv = Rd16(r, 0x44 + w * 2);
        u8 winin = (u8)((Rd16(r, 0x48) >> (w * 8)) & 0x3F), winout = (u8)(Rd16(r, 0x4A) & 0x3F), mask;
        int x1 = winh >> 8, x2 = winh & 0xFF, v1 = winv >> 8, v2 = winv & 0xFF, a, b, out, in, l, h;

        if (lines != NULL && (!LineLikeFrame(r, io) || memcmp(r + 0x4C, io + 0x4C, 0x60 - 0x4C) != 0)) {
            return -1;
        }
        out = GpuRowsRegion(r, layers, winout);
        if (out < 0) {
            return -1;   /* (some shown, not all; or the backdrop brightened, darkened or blended) */
        }
        if (x1 == x2 || !(v1 <= v2 ? y >= v1 && y < v2 : y >= v1 || y < v2)) {
            /* (the window not on this line, or empty: the line is outside it) */
            l = 0, h = out ? W : 0, mask = winout;
        } else {
            if (x1 > x2 || circles[w].on) {
                return -1;   /* (going round; or a circle) */
            }
            in = GpuRowsRegion(r, layers, winin);
            a = x1 <= 1 ? 0 : x1;           /* (as FillRange: a column short of an edge, the edge) */
            b = x2 >= 255 ? W : x2;
            if (in < 0 || (in && out && winin != winout)) {
                return -1;
            }
            mask = in ? winin : winout;
            if (in && out) {
                l = 0, h = W;
            } else if (in) {
                l = a, h = b;
            } else if (!out || (a == 0 && b == W)) {
                l = h = 0;
            } else if (a == 0) {
                l = b, h = W;
            } else if (b == W) {
                l = 0, h = a;
            } else {
                return -1;   /* (shown either side of it) */
            }
        }
        if (h <= l) {
            continue;   /* (a line showing nothing) */
        }
        if ((shownMask >= 0 && mask != shownMask) || (last >= 0 && (last != y - 1 || l != lo || h != hi))) {
            return -1;   /* (not one band) */
        }
        shownMask = mask;
        lo = l, hi = h;
        if (first < 0) {
            first = y;
        }
        last = y;
    }
    if ((lo != 0 || hi != W) && (first != 0 || last != H - 1 || (lo != 0 && hi != W) || (dispcnt & 0x108) != 0x108)) {
        return -1;   /* (columns: on every line, from an edge; the field's: the 3D on) */
    }
    *top = first < 0 ? H / 2 : first;
    *bottom = first < 0 ? H / 2 : last + 1;
    *left = first < 0 ? 0 : lo;
    *right = first < 0 ? W : hi;
    *shown = (u8)(shownMask < 0 ? 0x3F : shownMask);
    return w;
}

/* (a band of GpuRowsOf's) Its columns on the canvas, left | right << 16; 0
 * all of them. One from an edge goes across the canvas as across the DS's
 * 256 columns: the gate's wipe as even all the way (on the DS's columns
 * moved to the canvas, its last step showed 114 columns at once, the place
 * name sign there with them, 2026-11-04). */
static int GpuRowsColumns(int left, int right, int width)
{
    if (left <= 0 && right >= W) {
        return 0;
    }
    return (left * width / W) | ((right * width / W) << 16);
}

/* (GpuBgRowsOf) Whether a text BG of engine A shows nothing at all: its
 * whole map the same tile, all of that tile's pixels 0. The field's
 * message box's BG once the box has closed, in front of the 3D in Eterna
 * Forest (the 3D behind the forest's fog there), kept the HM cut-in's band
 * from the compositor (2026-11-03). vram: its maps and tiles. */
static int BgTextBlank(const u8 *io, const u8 *vram, int bg)
{
    u32 dispcnt = Rd32(io, 0);
    u16 bgcnt = Rd16(io, 8 + bg * 2);
    u32 map = ((bgcnt >> 8) & 0x1F) * 0x800 + ((dispcnt >> 27) & 7) * 0x10000;
    u32 chr = ((bgcnt >> 2) & 0xF) * 0x4000 + ((dispcnt >> 24) & 7) * 0x10000;
    int entries = 1024 * ((bgcnt >> 14) == 0 ? 1 : (bgcnt >> 14) == 3 ? 4 : 2);
    int bytes = (bgcnt & 0x80) ? 64 : 32, i;
    u16 first;

    if (vram == NULL || ((dispcnt & 7) != 0 && bg != 1)) {
        return 0;   /* (only a text BG for sure: mode 0, or BG1) */
    }
    first = Rd16(vram, map & 0x7FFFF) & 0x3FF;
    for (i = 1; i < entries; i++) {
        if ((Rd16(vram, (map + (u32)i * 2) & 0x7FFFF) & 0x3FF) != first) {
            return 0;
        }
    }
    for (i = 0; i < bytes; i++) {
        if (vram[(chr + (u32)first * (u32)bytes + (u32)i) & 0x7FFFF] != 0) {
            return 0;
        }
    }
    return 1;
}

/* (NitroRender2DSplit.gpuCircle & 2, gpuCircleOn 3) One BG shown in a band
 * of lines, the rest outside it (the HM cut-in: its band, BG3, opening and
 * closing round the screen's middle, 5 to 13 lines each side a step, every
 * other frame), which the compositor can draw itself at 60 frames a second:
 * window 0 alone, across the whole DS screen (WIN0H 0 to 255), its lines
 * top to bottom - 1 (WIN0V, not wrapping round); no H-blank effect (or
 * lines as the frame's); the 3D on; inside it that BG alone of the BGs (and
 * any of the sprites, no colour effect), outside it everything else shown
 * but that BG; the BG in front of the 3D and alone there (the other BGs
 * behind it; no sprite in front of it, unless the compositor draws the
 * sprites: objsOut). The picture can then have the BG all over, alone in
 * front of the 3D, for the compositor to show in the band's lines only.
 * The BG (4: none, the band the backdrop alone), its lines (*top, *bottom:
 * the DS's); else -1. */
static int GpuBgRowsOf(const u8 *io, const u8 (*lines)[NITRO_LINE_REGS], const u8 *oam, const u8 *vram, int objsOut,
                       int skipBg, int *top, int *bottom, int *lo, int *hi)
{
    u32 dispcnt = Rd32(io, 0), layers = (dispcnt >> 8) & 0x1F;
    u16 winh = Rd16(io, 0x40), winv = Rd16(io, 0x44);
    u8 in = Rd16(io, 0x48) & 0x3F, out = Rd16(io, 0x4A) & 0x3F;
    int bg, k, y, key, key3d = (Rd16(io, 8) & 3) * 4;

    /* (its columns WIN0H's, not wrapping round: the cut-in's stripe slides
     * on from the right first, 64 of the DS's columns a step, 2026-11-03) */
    if ((dispcnt & 0xE000) != 0x2000 || ((dispcnt >> 16) & 3) != 1 || (dispcnt & 0x108) != 0x108 ||
        (winh >> 8) > (winh & 0xFF) || (winv >> 8) > (winv & 0xFF)) {
        return -1;
    }
    for (y = 0; lines != NULL && y < H; y++) {
        if (!LineLikeFrame(lines[y], io) || memcmp(lines[y] + 0x40, io + 0x40, 0x60 - 0x40) != 0) {
            return -1;
        }
    }
    if ((in & 0x20) || (in & 0x0F & out & layers) != 0) {
        return -1;   /* (inside it a colour effect, or a BG of outside's) */
    }
    /* (the BG shown inside it; or none (0): the band the backdrop alone, as
     * the cut-in's band is as it ends, its BG off for a few frames) */
    for (bg = 1; bg < 4 && !((in & layers) >> bg & 1); bg++) {
    }
    if (bg > 3) {
        bg = 0;
    }
    if ((in & layers & 0x0F) != (bg ? 1u << bg : 0u) || ((layers & 0x0F) & ~(u32)out & ~(bg ? 1u << bg : 0u)) != 0) {
        return -1;   /* (more than one BG inside; something shown neither inside nor out) */
    }
    key = bg ? (Rd16(io, 8 + bg * 2) & 3) * 4 + bg : -1;
    if (key >= key3d) {
        return -1;   /* (behind the 3D) */
    }
    for (k = 1; k < 4; k++) {
        if (k != bg && k != skipBg && (layers & (1u << k)) && (Rd16(io, 8 + k * 2) & 3) * 4 + k < key3d &&
            !BgTextBlank(io, vram, k)) {
            return -1;   /* (another BG in front of the 3D; not one the compositor draws, skipBg, nor one showing nothing) */
        }
    }
    if (bg == 0) {
        bg = 4;   /* (none: told apart from -1) */
    }
    if (bg < 4 && ((Rd16(io, 0x50) >> 6) & 3) != 0 && (Rd16(io, 0x50) & ((1u << bg) | (1u << (bg + 8))))) {
        return -1;   /* (a colour effect on that BG outside the band: the picture has it all over) */
    }
    if ((dispcnt & 0x1000) && !objsOut) {
        for (k = 0; k < 128; k++) {
            u16 a0 = Rd16(oam, (u32)k * 8), a2 = Rd16(oam, (u32)k * 8 + 4);

            if ((!(a0 & 0x100) && (a0 & 0x200)) || ((a0 >> 10) & 3) == 2) {
                continue;   /* (hidden, or a window OBJ) */
            }
            if ((int)((a2 >> 10) & 3) <= key3d / 4 || (in & 0x10)) {
                return -1;   /* (a sprite in front of the 3D; or one behind that shows in the band) */
            }
        }
    }
    *top = winv >> 8;
    *bottom = (winv & 0xFF) > H ? H : winv & 0xFF;
    if (*bottom < *top) {
        *bottom = *top;
    }
    *lo = winh >> 8;
    *hi = winh & 0xFF;
    return bg;
}

/* (gpuCircleOn 3) A BG's band the compositor can draw, as GpuBgRowsOf, the
 * sprites the compositor's (objsMode: NitroRender2DSplit.gpuObjs, 0 not)
 * only when they can be left out with it (GpuObjsOf, the band's BG the
 * compositor's); else as the picture would have them. In the rain the HM
 * cut-in's band was the compositor's with the drops in the picture, in
 * front of the 3D, so shown in the band's lines only (2026-11-05). */
static int GpuBandRowsOf(const u8 *io, const u8 (*lines)[NITRO_LINE_REGS], const u8 *oam, const u8 *vram, int objsMode,
                         int skipBg, int *top, int *bottom, int *lo, int *hi)
{
    int bg = GpuBgRowsOf(io, lines, oam, vram, objsMode != 0, skipBg, top, bottom, lo, hi);

    if (bg >= 0 && objsMode != 0 && !GpuObjsOf(io, oam, lines != NULL, vram, objsMode, -1, bg < 4 ? bg : -1, NULL)) {
        bg = GpuBgRowsOf(io, lines, oam, vram, 0, skipBg, top, bottom, lo, hi);
    }
    return bg;
}

/* (a BG's band) Its columns lo to hi - 1 (the DS's: WIN0H) on the canvas, as
 * FillRange has a window's: one a column short of an edge, or at it, goes
 * on to the canvas's edge (the stripe's right end, 255, the screen's). */
static void GpuBandColumns(int lo, int hi, int origin, int width, int *left, int *right)
{
    if (lo >= hi) {
        *left = *right = origin + lo;   /* (none) */
        return;
    }
    *left = lo <= 1 ? 0 : origin + lo;
    *right = hi >= 255 ? width : origin + hi;
}

/* (the canvas and the window of the last picture that left the circle
 * out: for NitroPort_Render2DCircleNow, on the game's thread) */
static struct {
    volatile int valid;
    int window, origin, top, height;
} sGpuCircleCanvas;
/* (engine A's canvas as last drawn for the compositor's circles and bands,
 * whatever the picture had: a band's lines are noted from the frame it
 * starts in, not from the frame the drawer first drew it in. Walking out of
 * a building, with the drawer behind, the band's first frames were noted
 * as none; its picture, when it came, showed whole at full brightness for
 * five frames, then the band from two thirds open: a video of 2026-10-31.) */
static struct {
    volatile int valid;
    int top, height;
    int bgRows;   /* (a BG's band asked for too: NitroRender2DSplit.gpuCircle & 2) */
    int objsOut;  /* (and the sprites drawn by the compositor, if they can be: NitroRender2DSplit.gpuObjs; 0 not) */
    int gpuBgs;   /* (and the BGs it may draw itself: GpuBgOutsideBandOf) */
    int origin, width;   /* (and across: a BG's band's columns) */
} sGpuBandCanvas;

/* A band's line (the DS's, 0-192) on the canvas: its first and last lines
 * go on to the canvas's edges (a tall field's lines above and below the
 * DS's), as the DS's own lines show nothing beyond them. */
static int GpuRowsLine(int line, int top, int height)
{
    return line <= 0 ? 0 : line >= H ? height : line + top;
}

int NitroPort_Render2DCircleNow(int engine, int *x, int *y, int *r)
{
    const WindowCircle *c;
    int top, bottom, lo, hi;
    u8 shown;

    int circles;

    if (engine != 0) {
        return -1;
    }
    circles = __atomic_load_n(&sGpuCircleCanvas.valid, __ATOMIC_ACQUIRE);
    if (circles) {
        c = &sCircles[0][sGpuCircleCanvas.window];
        if (c->on) {
            *x = sGpuCircleCanvas.origin + c->cx;
            *y = sGpuCircleCanvas.top + c->cy;
            *r = c->r;
            return 1;
        }
    }
    /* (a band of lines, as the game has it now: NitroPort_LineRegs is the
     * frame being handed over; on the canvas engine A was last drawn on for
     * the compositor, its picture with a band or not: sGpuBandCanvas) */
    if (__atomic_load_n(&sGpuBandCanvas.valid, __ATOMIC_ACQUIRE) &&
        GpuRowsOf(NitroPort_IoReg,
                  NitroPort_LineRegs.active ? (const u8(*)[NITRO_LINE_REGS])NitroPort_LineRegs.regs[0] : NULL,
                  sCircles[0], &top, &bottom, &lo, &hi, &shown) >= 0) {
        *x = GpuRowsColumns(lo, hi, sGpuBandCanvas.width);   /* (its columns: 0 all) */
        *y = GpuRowsLine(top, sGpuBandCanvas.top, sGpuBandCanvas.height);
        *r = GpuRowsLine(bottom, sGpuBandCanvas.top, sGpuBandCanvas.height);
        return 2;
    }
    /* (one BG's band: the HM cut-in's) */
    if (__atomic_load_n(&sGpuBandCanvas.valid, __ATOMIC_ACQUIRE) && sGpuBandCanvas.bgRows &&
        GpuBandRowsOf(NitroPort_IoReg,
                      NitroPort_LineRegs.active ? (const u8(*)[NITRO_LINE_REGS])NitroPort_LineRegs.regs[0] : NULL,
                      NitroPort_Oam, NitroPort_BgVram, sGpuBandCanvas.objsOut,
                      GpuBgOutsideBandOf(NitroPort_IoReg, NitroPort_Oam, NitroPort_LineRegs.active, sGpuBandCanvas.gpuBgs),
                      &top, &bottom, &lo, &hi) >= 0) {
        int left, right;

        GpuBandColumns(lo, hi, sGpuBandCanvas.origin, sGpuBandCanvas.width, &left, &right);
        *x = left | (right << 16);   /* (its columns) */
        *y = GpuRowsLine(top, sGpuBandCanvas.top, sGpuBandCanvas.height);
        *r = GpuRowsLine(bottom, sGpuBandCanvas.top, sGpuBandCanvas.height);
        return 3;
    }
    return circles ? 0 : -1;
}

/* An engine's registers and memory, and the canvas (split's: width,
 * origin, clip; NULL: the DS's). */
static void SetUpEngine(Engine *e, int engine, const NitroRender2DSplit *split)
{
    BOOL taken = split != NULL && split->snapshot;
    const State2D *st = &sState[engine ? 1 : 0];

    memset(e, 0, sizeof(*e));
    e->bandBg = -1;
    e->rowsBg = -1;
    e->lineHi = -1;   /* (all the lines) */
    e->isA = engine == 0;
    e->objsStay = e->isA && split != NULL && split->gpuObjs == 2;
    e->taken = taken ? st : NULL;
    e->ioAll = taken ? st->io : NitroPort_IoReg;
    e->io = e->ioAll + (e->isA ? 0 : 0x1000);
    e->lines = taken ? (st->lines ? (const u8(*)[NITRO_LINE_REGS])st->lineRegs : NULL)
                     : (NitroPort_LineRegs.active ? (const u8(*)[NITRO_LINE_REGS])NitroPort_LineRegs.regs[e->isA ? 0 : 1]
                                                  : NULL);
    e->circles = taken ? st->circles : sCircles[e->isA ? 0 : 1];
    e->bgPltt = (taken ? st->pltt : NitroPort_Pltt) + (e->isA ? 0 : 0x400);
    e->objPltt = e->bgPltt + 0x200;
    e->oam = (taken ? st->oam : NitroPort_Oam) + (e->isA ? 0 : 0x400);
    e->bgVram = taken ? (e->isA ? sMapShadowA : sMapShadowB) : e->isA ? NitroPort_BgVram : NitroPort_DbBgVram;
    e->mapVram = e->bgVram;
    e->bgMask = e->isA ? 0x7FFFF : 0x1FFFF;
    e->objVram = e->isA ? NitroPort_ObjVram : NitroPort_DbObjVram;
    e->objMask = e->isA ? 0x3FFFF : 0x1FFFF;
    e->width = W;
    e->height = H;
    e->h3d = H;
    e->squeeze = (u8)(split != NULL && e->isA && split->stretch);
    if (split != NULL && split->height > H && split->height <= HMAX && split->width <= W) {
        e->height = split->height;   /* (a tall picture: the DS's width only) */
    }
    sEngineTall[e->isA ? 0 : 1] = e->height > H || (split != NULL && split->top > 0);
    if (split != NULL && e->isA && split->top > 0 && split->height > H && split->height <= HMAX &&
        split->top + H <= split->height) {
        /* (the field at the DS's pixel size on the 3DS's whole screen: lines
         * above and below the DS's, the 3D on all of them; the registers
         * as those lines see them, in a copy) */
        static u8 shiftedOf[2][0x2000];   /* (each engine's drawer its own) */
        u8 *shifted = shiftedOf[engine ? 1 : 0];

        e->height = split->height;
        e->h3d = split->height;
        e->top = split->top;
        memcpy(shifted, e->ioAll, sizeof(shiftedOf[0]));
        e->ioAll = shifted;
        e->io = shifted;
        ShiftDown(e, shifted);
    }
    if (split != NULL && split->width > W && split->width <= WMAX) {
        int bg;

        e->width = split->width;
        e->origin = split->origin;
        for (bg = 0; bg < 4; bg++) {
            e->clip[bg] = split->clip[bg];
            if (split->clip[bg] == 2) {
                /* (2: only a BG in front of the 3D, the UI's text boxes and
                 * menus; one behind it, the field's mountains, goes on
                 * past the DS's edges as its map does) */
                u32 dc = Rd32(e->io, 0);

                e->clip[bg] = !((dc & 8u) && bg > 0 && (Rd16(e->io, 8 + bg * 2) & 3) >= (Rd16(e->io, 8) & 3));
            }
        }
        e->anchorWindows = (u8)split->anchorWindows;
        e->pictures = (u8)(NitroPort_WidePictures() != 0);
        SetUpParts(e);
        if (e->anchorWindows) {
            /* The windows moved to an edge, on the DS's screen: the
             * sprites over them go with them. */
            for (bg = 0; bg < 4 && e->nObjMove < OBJ_MOVES_MAX; bg++) {
                NitroWideWindow wins[NITRO_WIDE_MAX_WINDOWS];
                int n = EngineWindows(e, bg, wins), i;
                int hofs = Rd16(e->io, 0x10 + bg * 4) & 0x1FF, vofs = Rd16(e->io, 0x12 + bg * 4) & 0x1FF;

                for (i = 0; i < n && e->nObjMove < OBJ_MOVES_MAX; i++) {
                    /* (where the map's window is on the canvas: its scroll
                     * taken round the map's 512, as the drawing has it; a
                     * tall field's BGs are scrolled up by its top, so the
                     * window came out 488 lines above the sprites over it,
                     * and they stayed where the DS has them, 2026-11-01) */
                    int x0 = ((wins[i].left * 8 - hofs) & 0x1FF) - (((wins[i].left * 8 - hofs) & 0x100) ? 512 : 0);
                    int y0 = ((wins[i].top * 8 - vofs) & 0x1FF) - (((wins[i].top * 8 - vofs) & 0x100) ? 512 : 0);

                    if (wins[i].anchor == 0) {
                        continue;
                    }
                    e->objMove[e->nObjMove].x0 = (short)x0;
                    e->objMove[e->nObjMove].x1 = (short)(x0 + wins[i].width * 8);
                    e->objMove[e->nObjMove].y0 = (short)y0;
                    e->objMove[e->nObjMove].y1 = (short)(y0 + wins[i].height * 8);
                    e->objMove[e->nObjMove].shift =
                        (short)(wins[i].anchor < 0 ? -e->origin : e->width - W - e->origin);
                    e->objMove[e->nObjMove].stretch = 0;
                    e->nObjMove++;
                }
            }
        }

    }
}

/* (NitroPort_Render2DSplitIfChanged) The next draw's lines for each engine,
 * or all of them (sLineHi < 0). */
static int sLineLo[2], sLineHi[2] = {-1, -1};
static u8 sLineMask[2][H];   /* (with them: the lines among them drawn) */
static int sLineMaskOn[2];

/* (NitroPort_Render2DLastLines) The lines the last draw of each engine
 * changed: lo to hi - 1, those of them marked (mask: NULL all). */
static int sDrewLo[2], sDrewHi[2] = { -1, -1 };
static const u8 *sDrewMask[2];

static void Render(int engine, u16 *out, NitroRender2DSplit *split)
{
    Engine e;
    u32 dispcnt;
    u16 powcnt;

    SetUpEngine(&e, engine, split);
    e.lineLo = 0;
    e.lineHi = -1;
    sDrewHi[engine ? 1 : 0] = -1;   /* (drawn whole, unless:) */
    if (sLineHi[engine ? 1 : 0] >= 0) {
        e.lineLo = sLineLo[engine ? 1 : 0];
        e.lineHi = sLineHi[engine ? 1 : 0];
        sLineHi[engine ? 1 : 0] = -1;
        if (sLineMaskOn[engine ? 1 : 0]) {
            e.lineMask = sLineMask[engine ? 1 : 0];
            sLineMaskOn[engine ? 1 : 0] = 0;
        }
        sDrewLo[engine ? 1 : 0] = e.lineLo;
        sDrewHi[engine ? 1 : 0] = e.lineHi;
        sDrewMask[engine ? 1 : 0] = e.lineMask;
    }
    if (split != NULL) {
        memset(split, 0, offsetof(NitroRender2DSplit, over));
        split->masterBright = Rd16(e.io, 0x6C);
    }
    /* A circle fade the compositor draws itself (NitroRender2DSplit.
     * gpuCircle): the picture as inside it everywhere. */
    if (split != NULL && e.isA && !split->gpuCircle) {
        __atomic_store_n(&sGpuCircleCanvas.valid, 0, __ATOMIC_RELEASE);
    }
    if (split != NULL && e.isA && (!split->gpuCircle || split->stretch)) {
        __atomic_store_n(&sGpuBandCanvas.valid, 0, __ATOMIC_RELEASE);
    }
    if (split != NULL && e.isA && split->gpuCircle && !split->stretch) {
        const State2D *st = &sState[0];

        sGpuBandCanvas.top = e.top;
        sGpuBandCanvas.height = e.height;
        sGpuBandCanvas.origin = e.origin;
        sGpuBandCanvas.width = e.width;
        sGpuBandCanvas.bgRows = (split->gpuCircle & 2) != 0;
        sGpuBandCanvas.objsOut = GpuBandObjsOut(split) ? split->gpuObjs : 0;
        sGpuBandCanvas.gpuBgs = split->gpuBgs;
        __atomic_store_n(&sGpuBandCanvas.valid, 1, __ATOMIC_RELEASE);
        int w = split->snapshot
                    ? GpuCircleOf(st->io, st->lines ? (const u8(*)[NITRO_LINE_REGS])st->lineRegs : NULL, st->circles)
                    : GpuCircleOf(NitroPort_IoReg,
                                  NitroPort_LineRegs.active ? (const u8(*)[NITRO_LINE_REGS])NitroPort_LineRegs.regs[0] : NULL,
                                  sCircles[0]);

        int top = 0, bottom = 0, bandBg = -1, lo = 0, hi = 0;
        u8 shown = 0;

        if (w >= 0) {
            e.noWindows = 1;
            e.insideWindow = (u8)((Rd16(e.io, 0x48) >> (w * 8)) & 0x3F);
            split->gpuCircleOn = 1;
            split->gpuCircleX = e.origin + e.circles[w].cx;
            split->gpuCircleY = e.top + e.circles[w].cy;
            split->gpuCircleR = e.circles[w].r;
            split->gpuCircleColor = PlttColor(e.bgPltt, 0);
            sGpuCircleCanvas.window = w;
            sGpuCircleCanvas.origin = e.origin;
            sGpuCircleCanvas.top = e.top;
            sGpuCircleCanvas.height = e.height;
            __atomic_store_n(&sGpuCircleCanvas.valid, 1, __ATOMIC_RELEASE);
        } else if ((split->snapshot ? GpuRowsOf(st->io, st->lines ? (const u8(*)[NITRO_LINE_REGS])st->lineRegs : NULL,
                                                st->circles, &top, &bottom, &lo, &hi, &shown)
                                    : GpuRowsOf(NitroPort_IoReg,
                                                NitroPort_LineRegs.active
                                                    ? (const u8(*)[NITRO_LINE_REGS])NitroPort_LineRegs.regs[0]
                                                    : NULL,
                                                sCircles[0], &top, &bottom, &lo, &hi, &shown)) >= 0) {
            /* (a band of lines: the picture as the band shows it, all of
             * it; gpuCircleY to gpuCircleR - 1 its lines on the canvas,
             * gpuCircleX its columns: GpuRowsColumns) */
            e.noWindows = 1;
            e.insideWindow = shown;
            split->gpuCircleOn = 2;
            split->gpuCircleX = GpuRowsColumns(lo, hi, e.width);
            split->gpuCircleY = GpuRowsLine(top, e.top, e.height);
            split->gpuCircleR = GpuRowsLine(bottom, e.top, e.height);
            split->gpuCircleColor = PlttColor(e.bgPltt, 0);
            sGpuCircleCanvas.origin = e.origin;
            sGpuCircleCanvas.top = e.top;
            sGpuCircleCanvas.height = e.height;
            __atomic_store_n(&sGpuCircleCanvas.valid, 1, __ATOMIC_RELEASE);
        } else if ((split->gpuCircle & 2) &&
                   (w = GpuBandRowsOf(split->snapshot ? st->io : NitroPort_IoReg,
                                      split->snapshot ? (st->lines ? (const u8(*)[NITRO_LINE_REGS])st->lineRegs : NULL)
                                                      : (NitroPort_LineRegs.active
                                                             ? (const u8(*)[NITRO_LINE_REGS])NitroPort_LineRegs.regs[0]
                                                             : NULL),
                                      split->snapshot ? st->oam : NitroPort_Oam, e.bgVram,
                                      GpuBandObjsOut(split) ? split->gpuObjs : 0,
                                      (bandBg = GpuBgOutsideBandOf(e.io, e.oam, e.lines != NULL, split->gpuBgs)),
                                      &top, &bottom, &lo, &hi)) >= 0) {
            /* (one BG in a band of lines: the picture as outside it
             * everywhere, with that BG too, alone in front of the 3D, for
             * the compositor to show in the band's lines, gpuCircleY to
             * gpuCircleR - 1 on the canvas, the backdrop behind it there) */
            e.noWindows = 1;
            e.insideWindow = (u8)((Rd16(e.io, 0x4A) | (w < 4 ? 1u << w : 0u)) & 0x3F);
            e.bandBg = (signed char)bandBg;   /* (the BG the compositor draws under it: left out below) */
            e.rowsBg = (signed char)(w < 4 ? w : -1);   /* (the sprites behind the band's BG left out too) */
            split->gpuCircleOn = 3;
            split->gpuCircleY = GpuRowsLine(top, e.top, e.height);
            split->gpuCircleR = GpuRowsLine(bottom, e.top, e.height);
            split->gpuCircleColor = PlttColor(e.bgPltt, 0);
            GpuBandColumns(lo, hi, e.origin, e.width, &split->gpuCircleX, &split->gpuCircleRight);
        }
    }
    powcnt = Rd16(e.ioAll, 0x304);
    dispcnt = Rd32(e.io, 0);

    /* The engine powered off: nothing on that screen. */
    if (!(powcnt & (e.isA ? 0x0002 : 0x0200))) {
        Fill(out, 0, e.width * e.height);
        return;
    }
    if (dispcnt & 0x80) {                  /* forced blank: white */
        Fill(out, 0x7FFF, e.width * e.height);
        return;
    }
    switch ((dispcnt >> 16) & (e.isA ? 3 : 1)) {
    case 0:                                /* display off: white */
        Fill(out, 0x7FFF, e.width * e.height);
        return;
    case 1: {
        int lines = e.height;

        DrawEngine(&e, out, split);
        if (e.height < lines) {
            /* (a tall picture asked for with the 3D on: the DS's lines
             * drawn, the rest black) */
            Fill(out + e.width * e.height, 0, e.width * (lines - e.height));
        }
        break;
    }
    case 2: {                              /* VRAM display: a bank in LCDC */
        const u8 *bank = NitroPort_LcdcVram + ((dispcnt >> 18) & 3) * 0x20000;
        int i;

        if (e.width == W && e.origin == 0 && e.height >= H && ((uintptr_t)out & 3) == 0) {
            /* (the DS's canvas: the bank's words two pixels at a time, the
             * top bits cleared) */
            const u32a *in = (const u32a *)bank;
            u32a *to = (u32a *)out;

            for (i = 0; i < W * H / 2; i++) {
                to[i] = in[i] & 0x7FFF7FFFu;
            }
            if (e.height > H) {
                Fill(out + W * H, 0, W * (e.height - H));
            }
            break;
        }
        Fill(out, 0, e.width * e.height);
        for (i = 0; i < W * H; i++) {
            out[(i / W) * e.width + e.origin + i % W] = Rd16(bank, (u32)i * 2) & 0x7FFF;
        }
        break;
    }
    default:
        NitroPort_Unimplemented("display mode: main memory display");
        Fill(out, 0, e.width * e.height);
        return;
    }
    if (split == NULL) {
        MasterBrightness(out, Rd16(e.io, 0x6C), e.width * e.height);
    }
}

/* (NitroPort_SetBgFineScroll) Engine A's BGs' scrolls as the game has
 * them, finer than a pixel (fx32: 12 bits under the pixel), and how many
 * NitroPort_Render2DBgOffsets calls ago they were set. */
static struct {
    int32_t ofs[2];
    int age, valid;
} sBgFine[4];

void NitroPort_SetBgFineScroll(int bg, int32_t hofs, int32_t vofs)
{
    if (bg < 0 || bg > 3) {
        return;
    }
    sBgFine[bg].ofs[0] = hofs;
    sBgFine[bg].ofs[1] = vofs;
    sBgFine[bg].age = 0;
    sBgFine[bg].valid = 1;
}

void NitroPort_Render2DBgOffsets(uint16_t out[8])
{
    NitroPort_Render2DBgOffsetsFine(out, NULL);
}

void NitroPort_Render2DBgOffsetsFine(uint16_t out[8], int32_t fine[8])
{
    int i;

    for (i = 0; i < 8; i++) {
        out[i] = (uint16_t)(Rd16(NitroPort_IoReg, 0x10 + 2 * i) & 0x1FF);
        if (fine != NULL) {
            fine[i] = (int32_t)out[i] << 12;
        }
    }
    for (i = 0; i < 4; i++) {
        int k;

        if (!sBgFine[i].valid) {
            continue;
        }
        /* (only while the game sets it, each frame, and near what the
         * register has: the scroll shown is the one set in the frame before;
         * the game's place may be smoothed a pixel or two from its own whole
         * pixels, the BG's picture repeating every 256) */
        for (k = 0; k < 2 && fine != NULL && sBgFine[i].age <= 2; k++) {
            int32_t v = sBgFine[i].ofs[k] & ((512 << 12) - 1);
            int32_t d = (v - ((int32_t)out[i * 2 + k] << 12)) & ((256 << 12) - 1);

            if (d >= (128 << 12)) {
                d -= 256 << 12;
            }
            if (d > -(3 << 12) && d < (3 << 12)) {
                fine[i * 2 + k] = v;
            }
        }
        if (sBgFine[i].age < 1000) {
            sBgFine[i].age++;
        }
    }
}

int NitroPort_Render2DBgPicture(int bg, int snapshot, uint16_t *out)
{
    NitroRender2DSplit layout;
    Engine e;
    u32 dispcnt, charBase, screenBase;
    u16 bgcnt;
    int bpp8, tx, ty, x, y;

    if (bg < 0 || bg > 3) {
        return 0;
    }
    memset(&layout, 0, sizeof(layout));
    layout.snapshot = snapshot;
    SetUpEngine(&e, 0, &layout);
    dispcnt = Rd32(e.io, 0);
    bgcnt = Rd16(e.io, 8 + bg * 2);
    if ((bgcnt >> 14) != 0 || BgKind(&e, bg, dispcnt) != BG_TEXT) {
        return 0;
    }
    bpp8 = (bgcnt & 0x80) != 0;
    charBase = CharBase(&e, bgcnt, dispcnt);
    screenBase = ScreenBase(&e, bgcnt, dispcnt);
    for (ty = 0; ty < 32; ty++) {
        for (tx = 0; tx < 32; tx++) {
            u16 entry = Rd16(e.mapVram, (screenBase + (u32)(ty * 32 + tx) * 2) & e.bgMask);
            u32 tile = entry & 0x3FF, pal = (u32)(entry >> 12) * 16;
            int hflip = (entry >> 10) & 1, vflip = (entry >> 11) & 1;

            for (y = 0; y < 8; y++) {
                int sy = vflip ? 7 - y : y;
                uint16_t *row = out + (size_t)(ty * 8 + y) * 256 + tx * 8;

                for (x = 0; x < 8; x++) {
                    int sx = hflip ? 7 - x : x;
                    u32 index;
                    u16 c;

                    if (bpp8) {
                        index = e.bgVram[(charBase + tile * 64 + (u32)(sy * 8 + sx)) & e.bgMask];
                    } else {
                        u8 b = e.bgVram[(charBase + tile * 32 + (u32)(sy * 4 + sx / 2)) & e.bgMask];

                        index = sx & 1 ? b >> 4 : b & 15;
                        if (index != 0) {
                            index += pal;
                        }
                    }
                    if (index == 0) {
                        row[x] = 0;
                        continue;
                    }
                    c = Rd16(e.bgPltt, index * 2);
                    row[x] = (uint16_t)(((c & 31) << 11) | (((c >> 5) & 31) << 6) | (((c >> 10) & 31) << 1) | 1);
                }
            }
        }
    }
    return 1;
}

int NitroPort_Render2DSignPicture(const NitroRender2DSplit *layout, int bg, uint16_t *out)
{
    /* (the registers the picture was drawn from, the BG's vertical scroll
     * 0: a copy, each caller's in turn, the drawers' and the PC's) */
    static u8 io[0x2000];
    static volatile int lock;
    Engine e;
    u32 dispcnt;
    u16 bgcnt[4], line[WMAX];
    int kind[4], b, y, y0, rows, ok = 0;

    if (layout == NULL || bg < 1 || bg > 3 || !(layout->gpuSignLeftOut & (1 << bg)) || layout->gpuSignRows <= 0 ||
        layout->gpuSignRows > NITRO_SIGN_MAX_ROWS) {
        return 0;
    }
    while (__atomic_test_and_set(&lock, __ATOMIC_ACQUIRE)) {
    }
    SetUpEngine(&e, 0, layout);
    memcpy(io, e.ioAll, sizeof(io));
    {
        u16 v = Rd16(io, 0x12 + bg * 4);

        /* (scrolled 0 on the DS's lines: on a tall field's, its top less) */
        Wr16(io, 0x12 + bg * 4, (u16)((v & ~0x1FFu) | ((0u - (u32)e.top) & 0x1FFu)));
    }
    e.ioAll = io;
    e.io = io;
    dispcnt = Rd32(e.io, 0);
    y0 = layout->gpuSignY;
    rows = layout->gpuSignRows;
    if (((dispcnt >> 16) & 3) == 1 && !(dispcnt & 0x80) && y0 >= 0 && y0 + rows <= e.height) {
        FindExtPalettes(&e);
        MakePalettes(&e);
        for (b = 0; b < 4; b++) {
            bgcnt[b] = Rd16(e.io, 8 + b * 2);
            kind[b] = (dispcnt & (0x100u << b)) ? BgKind(&e, b, dispcnt) : BG_NONE;
            if (kind[b] == BG_LARGE) {
                kind[b] = BG_NONE;
            }
        }
        if (kind[bg] == BG_TEXT) {
            /* (the layout's decisions, as drawing makes them: DrawEngineT) */
            if (e.width != W) {
                if (e.top == 0) {
                    DecideSplits(&e, kind, bgcnt, dispcnt);
                    LookUpArt(&e, kind, bgcnt, dispcnt);
                }
                DecideBandFills(&e, kind, bgcnt, dispcnt);
                DecideTallEdges(&e, kind, bgcnt, dispcnt);
                DecideTallWindows(&e, kind);
            }
            for (y = 0; y < rows; y++) {
                Target t = { 0 };
                int x;

                t.row = line;
                t.layerOf = NULL;
                t.enable = NULL;
                t.layer = (u8)bg;
                t.bit = (u8)(1 << bg);
                t.filled = 0;
                DrawTextBg(&e, bg, bgcnt[bg], dispcnt, y0 + y, &t, T_PLAIN);
                for (x = 0; x < e.width; x++) {
                    u16 c = line[x];

                    out[(size_t)y * e.width + x] =
                        (c & OPAQUE) ? (uint16_t)(((c & 31) << 11) | (((c >> 5) & 31) << 6) | (((c >> 10) & 31) << 1) | 1)
                                     : 0;
                }
            }
            ok = 1;
        }
    }
    __atomic_clear(&lock, __ATOMIC_RELEASE);
    return ok;
}

int NitroPort_Render2DLayer(int engine, int bg, const NitroRender2DSplit *layout, u16 *out, uint64_t *key, int *hofs,
                            int *vofs, int *prio)
{
    Engine e;
    u32 dispcnt;
    u16 bgcnt[4], line[WMAX];
    int kind[4], b, y;

    SetUpEngine(&e, engine, layout);
    dispcnt = Rd32(e.io, 0);
    if (((dispcnt >> 16) & 3) != 1 || (dispcnt & 0x80) || bg < 0 || bg > 3) {
        return 0;
    }
    FindExtPalettes(&e);
    MakePalettes(&e);
    for (b = 0; b < 4; b++) {
        bgcnt[b] = Rd16(e.io, 8 + b * 2);
        kind[b] = (dispcnt & (0x100u << b)) ? BgKind(&e, b, dispcnt) : BG_NONE;
        if (kind[b] == BG_LARGE) {
            kind[b] = BG_NONE;
        }
    }
    if (kind[bg] == BG_NONE || kind[bg] == BG_3D) {
        return 0;
    }
    if (e.width > W) {
        DecideSplits(&e, kind, bgcnt, dispcnt);
        LookUpArt(&e, kind, bgcnt, dispcnt);
        DecideBandFills(&e, kind, bgcnt, dispcnt);
    }
    *key = BgKey(&e, bg, kind[bg], bgcnt[bg], dispcnt);
    *hofs = kind[bg] == BG_TEXT ? Rd16(e.io, 0x10 + bg * 4) & 0x1FF : 0;
    *vofs = kind[bg] == BG_TEXT ? Rd16(e.io, 0x12 + bg * 4) & 0x1FF : 0;
    *prio = bgcnt[bg] & 3;
    for (y = 0; y < H; y++) {
        if (kind[bg] == BG_TEXT) {
            Target t = { 0 };

            t.row = line;
            t.layerOf = NULL;
            t.enable = NULL;
            t.layer = (u8)bg;
            t.bit = (u8)(1 << bg);
            t.filled = 0;
            DrawTextBg(&e, bg, bgcnt[bg], dispcnt, y, &t, T_PLAIN);
        } else {
            DrawAffineBg(&e, bg, kind[bg], bgcnt[bg], dispcnt, y, line);
        }
        memcpy(out + y * e.width, line, (size_t)e.width * sizeof(u16));
    }
    return 1;
}

/* (capturing: the game's thread, between frames) the OBJ frame and line
 * of one group alone; the drawing threads have their own. */
static ObjFrame sCaptureObjFrame;
static ObjLine sCaptureObjLine;

/* SetUpEngine for one of the capture's single layers: 0 if the engine
 * shows no normal picture. */
static BOOL SetUpLayer(Engine *e, int engine, const NitroRender2DSplit *layout, u32 *dispcnt)
{
    SetUpEngine(e, engine, layout);
    *dispcnt = Rd32(e->io, 0);
    if (((*dispcnt >> 16) & 3) != 1 || (*dispcnt & 0x80)) {
        return FALSE;
    }
    FindExtPalettes(e);
    MakePalettes(e);
    return TRUE;
}

int NitroPort_Render2DObjGroups(int engine, const NitroRender2DSplit *layout, NitroObjGroup *groups, int max)
{
    Engine e;
    u32 dispcnt;

    if (!SetUpLayer(&e, engine, layout, &dispcnt) || !(dispcnt & 0x1000)) {
        return 0;
    }
    return ObjGroups(&e, dispcnt, groups, max);
}

int NitroPort_Render2DPictures(int engine, const NitroRender2DSplit *layout, NitroWidePictureShown *out, int max)
{
    Engine e;
    u32 dispcnt;
    int i, n = 0;

    if (!SetUpLayer(&e, engine, layout, &dispcnt)) {
        return 0;
    }
    for (i = 0; i < e.nPics && n < max; i++) {
        out[n].picture = e.pics[i].id;
        out[n].bg = e.pics[i].bg;
        out[n].prio = Rd16(e.io, 8 + e.pics[i].bg * 2) & 3;
        out[n].x = e.pics[i].x;
        out[n].y = e.pics[i].y;
        out[n].w = e.pics[i].w;
        out[n].h = e.pics[i].h;
        out[n].angle = e.pics[i].angle;
        n++;
    }
    return n;
}

int NitroPort_Render2DObjLayer(int engine, int group, const NitroRender2DSplit *layout, u16 *out)
{
    Engine e;
    u32 dispcnt;
    ObjFrame *f = &sCaptureObjFrame;
    ObjLine *line = &sCaptureObjLine;
    int y, x, k, any = 0;

    if (!SetUpLayer(&e, engine, layout, &dispcnt) || !(dispcnt & 0x1000)) {
        return 0;
    }
    SortObjs(&e, f);
    /* only the group's OBJs on each line */
    for (y = 0; y < H; y++) {
        int n = 0;

        for (k = 0; k < f->lineCount[y]; k++) {
            const Obj *obj = &f->obj[f->onLine[y][k]];

            if (obj->mode < 2 && ObjGroupOf(obj) == group) {
                f->onLine[y][n++] = f->onLine[y][k];
            }
        }
        f->lineCount[y] = (u8)n;
    }
    LookUpObjArt(&e, f, dispcnt, group);
    for (y = 0; y < H; y++) {
        u16 *row = out + y * e.width;

        if (!DrawObjs(&e, f, dispcnt, y, line)) {
            memset(row, 0, (size_t)e.width * sizeof(u16));
            continue;
        }
        for (x = 0; x < e.width; x++) {
            row[x] = (line->color[x] & OPAQUE) ? line->color[x] : 0;
            any |= row[x] != 0;
        }
    }
    return any;   /* (a group all off the screen: nothing to draw) */
}

/* ------------------------------------------------- sharing wide art */

/* The BG's own pixels over the canvas and a margin past its edges
 * (SHARE_MX, SHARE_MY), at the scroll a picture was made at (OwnTextPixel;
 * an affine BG's where its matrix takes it now): what the picture's
 * pixels are compared with, where they are and where they were moved
 * from (NITRO_WIDE_ART_MOVE_MAX either way, and a little up or down;
 * 832 x 224 pixels, 364 KB). */
#define SHARE_MX (NITRO_WIDE_ART_MOVE_MAX + 1)
#define SHARE_MY NITRO_WIDE_ART_MOVE_UP_MAX
#define SHARE_RW (NITRO_WIDE_ART_W + 2 * SHARE_MX)
#define SHARE_RH (H + 2 * SHARE_MY)
#define SHARE_SAMPLES 512
#define SHARE_VOTES_LEAST 16
static u16 *sShareRef;   /* (got the first time something is shared: the 3DS program never does) */
static u16 (*sShareVotes)[2 * SHARE_MX];
#define SHARE_REF(x, y) sShareRef[((y) + SHARE_MY) * SHARE_RW + (x) + SHARE_MX]

/* A picture's pixels that are the BG's own dx right and dy down of where
 * the BG has them: made NITRO_WIDE_ART_GAME, moved that far. How many. */
static int ShareMark(u16 *px, int dx, int dy)
{
    int x, y, n = 0;

    for (y = 0; y < H; y++) {
        int ry = y - dy;

        if (ry < -SHARE_MY || ry >= H + SHARE_MY) {
            continue;
        }
        for (x = 0; x < NITRO_WIDE_ART_W; x++) {
            u16 *c = &px[y * NITRO_WIDE_ART_W + x], g;
            int rx = x - dx;

            if (!(*c & OPAQUE) || rx < -SHARE_MX || rx >= NITRO_WIDE_ART_W + SHARE_MX) {
                continue;
            }
            g = SHARE_REF(rx, ry);
            if ((g & OPAQUE) && (g & 0x7FFF) == (*c & 0x7FFF)) {
                *c = NitroPort_WideArtGameAt(dx, dy);
                n++;
            }
        }
    }
    return n;
}

/* Whether a picture's pixel is at an edge (in the picture as made, orig:
 * not as its pixels are left out): opaque, and not the same as the one
 * left of it or the one above (the pixels a move can be told from: in a
 * plain stretch every pixel is the same as the BG's over a whole plain
 * stretch of it, wherever that is). */
static BOOL ShareEdgePixel(const u16 *px, int x, int y)
{
    u16 c = px[y * NITRO_WIDE_ART_W + x];

    return (c & OPAQUE) && ((x > 0 && px[y * NITRO_WIDE_ART_W + x - 1] != c) ||
                            (y > 0 && px[(y - 1) * NITRO_WIDE_ART_W + x] != c));
}

/* The move most of a picture's pixels (those left: not yet the game's
 * own) match the BG's own at, from a sample of those at edges (sideways
 * only, for a group of sprites: its picture's row is drawn from the
 * sprites on that row): how many votes it got, 0 when fewer than a
 * quarter of the sample agree (the sample's own art, matching the BG's
 * here and there by chance). */
static int ShareBestMove(const u16 *px, const u16 *orig, int sideways, int *dx, int *dy)
{
    u16 (*votes)[2 * SHARE_MX] = sShareVotes;
    int x, y, edges = 0, samples = 0, step, i = 0, best = 0, ox, oy;
    int oy0 = sideways ? 0 : -SHARE_MY, oy1 = sideways ? 1 : SHARE_MY;

    for (y = 0; y < H; y++) {
        for (x = 0; x < NITRO_WIDE_ART_W; x++) {
            edges += (px[y * NITRO_WIDE_ART_W + x] & OPAQUE) && ShareEdgePixel(orig, x, y);
        }
    }
    step = edges / SHARE_SAMPLES + 1;
    memset(votes, 0, sizeof(u16) * 2 * SHARE_MY * 2 * SHARE_MX);
    for (y = 0; y < H; y++) {
        for (x = 0; x < NITRO_WIDE_ART_W; x++) {
            u16 c = px[y * NITRO_WIDE_ART_W + x];

            if (!(c & OPAQUE) || !ShareEdgePixel(orig, x, y) || i++ % step != 0) {
                continue;
            }
            samples++;
            for (oy = oy0; oy < oy1; oy++) {
                int ry = y - oy;

                if (ry < -SHARE_MY || ry >= H + SHARE_MY) {
                    continue;
                }
                for (ox = -NITRO_WIDE_ART_MOVE_MAX; ox <= NITRO_WIDE_ART_MOVE_MAX; ox++) {
                    int rx = x - ox;

                    if (rx >= -SHARE_MX && rx < NITRO_WIDE_ART_W + SHARE_MX && SHARE_REF(rx, ry) == c) {
                        votes[oy + SHARE_MY][ox + SHARE_MX]++;
                    }
                }
            }
        }
    }
    /* (the shortest of the moves most agree on: a tile pattern that
     * repeats agrees on every move by the pattern's size) */
    *dx = *dy = 0;
    for (oy = oy0; oy < oy1; oy++) {
        for (ox = -NITRO_WIDE_ART_MOVE_MAX; ox <= NITRO_WIDE_ART_MOVE_MAX; ox++) {
            int v = votes[oy + SHARE_MY][ox + SHARE_MX];

            if ((ox != 0 || oy != 0) && (v > best || (v == best && (ox < 0 ? -ox : ox) + (oy < 0 ? -oy : oy) < (*dx < 0 ? -*dx : *dx) + (*dy < 0 ? -*dy : *dy)))) {
                best = v;
                *dx = ox;
                *dy = oy;
            }
        }
    }
    return best >= SHARE_VOTES_LEAST && best * 4 >= samples ? best : 0;
}

/* A picture of a BG with the BG's own pixels left out: those the same as
 * the BG's, where the picture was made, made NITRO_WIDE_ART_GAME (the
 * renderer puts the BG's own back there: ArtTextPixel, AffineSample),
 * where they are or moved from where the BG has them (the move most of
 * them match at, up to three times over: a Pokemon of the opening's moved
 * along, the map's beyond the DS's edge copied into a band); a picture of
 * the bands only has nothing in the DS's part (it isn't shown there). 0 if
 * the BG isn't where the picture can be told from (a BG laid out in parts,
 * or split, away from where its picture was made). */
static BOOL StripBgArt(const Engine *e, int bg, int kind, u16 bgcnt, u32 dispcnt, int hofs, int vofs, int full,
                       const u16 *orig, u16 *px)
{
    int x, y, curH = Rd16(e->io, 0x10 + bg * 4) & 0x1FF, curV = Rd16(e->io, 0x12 + bg * 4) & 0x1FF, round;
    BOOL parts = (e->partBgs >> bg) & 1;

    if (kind == BG_TEXT) {
        int mapW = sTextSizes[bgcnt >> 14][0], mapH = sTextSizes[bgcnt >> 14][1];
        OwnRow own;

        OwnRowStart(&own);
        /* (the BG as it's drawn where the picture was made: a BG laid out
         * in parts only when that's where it is) */
        if (parts && (curH != hofs || curV != vofs)) {
            return FALSE;
        }
        for (y = -SHARE_MY; y < H + SHARE_MY; y++) {
            for (x = -SHARE_MX; x < NITRO_WIDE_ART_W + SHARE_MX; x++) {
                SHARE_REF(x, y) = OwnTextPixel(e, bg, bgcnt, dispcnt, hofs, vofs, mapW, mapH, x, y, &own);
            }
        }
    } else {
        const u8 *io = e->io;
        u32 base = bg == 2 ? 0x20 : 0x30;
        s32 pa = (s16)Rd16(io, base + 0), pb = (s16)Rd16(io, base + 2);
        s32 pc = (s16)Rd16(io, base + 4), pd = (s16)Rd16(io, base + 6);
        s32 refX = (s32)(Rd32(io, base + 8) << 4) >> 4, refY = (s32)(Rd32(io, base + 12) << 4) >> 4;
        BOOL wrap = (bgcnt & 0x2000) != 0;
        int size = bgcnt >> 14, mode, mapW, mapH;
        u32 charBase = CharBase(e, bgcnt, dispcnt), screenBase = ScreenBase(e, bgcnt, dispcnt);
        const u8 *ext = NULL;

        if (parts) {
            return FALSE;   /* (split: where its matrix takes it, its parts) */
        }
        if (kind == BG_AFFINE) {
            mode = 0;
            mapW = mapH = 128 << size;
        } else if (!(bgcnt & 0x80)) {
            mode = 1;
            mapW = mapH = 128 << size;
            if (dispcnt & 0x40000000) {
                ext = BgExtSlot(e, bg, bgcnt);
            }
        } else {
            static const int bmp[4][2] = { { 128, 128 }, { 256, 256 }, { 512, 256 }, { 512, 512 } };

            mode = (bgcnt & 0x4) ? 3 : 2;
            mapW = bmp[size][0];
            mapH = bmp[size][1];
            screenBase = ((bgcnt >> 8) & 0x1F) * 0x4000;
        }
        /* (the matrix as it is now: an affine BG's picture is used
         * wherever it's scrolled) */
        for (y = -SHARE_MY; y < H + SHARE_MY; y++) {
            for (x = -SHARE_MX; x < NITRO_WIDE_ART_W + SHARE_MX; x++) {
                SHARE_REF(x, y) =
                    AffineSample(e, mode, ext, charBase, screenBase, mapW, mapH, wrap,
                                 (refX + pb * y + pa * (x - e->origin)) >> 8,
                                 (refY + pd * y + pc * (x - e->origin)) >> 8,
                                 e->isA ? NitroPort_BgVram + ((dispcnt >> 18) & 3u) * 0x20000u
                                        : NitroPort_LcdcVram + ((dispcnt >> 18) & 3u) * 0x20000u,
                                 0x1FFFFu);
            }
        }
    }
    ShareMark(px, 0, 0);
    for (round = 0; round < 3; round++) {
        int dx, dy;

        if (ShareBestMove(px, orig, 0, &dx, &dy) == 0 || ShareMark(px, dx, dy) == 0) {
            break;
        }
    }
    if (!(full & NITRO_WIDE_ART_FULL)) {
        for (y = 0; y < H; y++) {
            memset(px + y * NITRO_WIDE_ART_W + e->origin, 0, W * sizeof(u16));
        }
    }
    return TRUE;
}

int NitroPort_Render2DShareArt(int engine)
{
    static u16 px[NITRO_WIDE_ART_W * H], layer[NITRO_WIDE_ART_W * H];
    static u8 oam[0x400];
    NitroRender2DSplit split;
    Engine e;
    u32 dispcnt;
    u16 bgcnt[4];
    int kind[4], b, shared = 0;
    char name[64];

    if (NitroPort_WideArtUnshared() == 0) {
        return 0;
    }
    if (sShareRef == NULL) {
        sShareRef = malloc(sizeof(u16) * SHARE_RW * SHARE_RH);
        sShareVotes = malloc(sizeof(u16) * 2 * SHARE_MY * 2 * SHARE_MX);
        if (sShareRef == NULL || sShareVotes == NULL) {
            NitroPort_Log("[wide art] no memory to share the pictures with");
            free(sShareRef);
            free(sShareVotes);
            sShareRef = NULL;
            sShareVotes = NULL;
            return 0;
        }
    }
    memset(&split, 0, sizeof(split));
    NitroPort_WideLayout(engine, &split);
    if (split.width != NITRO_WIDE_ART_W || !SetUpLayer(&e, engine, &split, &dispcnt)) {
        return 0;
    }
    for (b = 0; b < 4; b++) {
        bgcnt[b] = Rd16(e.io, 8 + b * 2);
        kind[b] = (dispcnt & (0x100u << b)) ? BgKind(&e, b, dispcnt) : BG_NONE;
    }
    for (b = 0; b < 4; b++) {
        const u16 *pixels;
        uint64_t key;
        int hofs, vofs, full, i = 0;

        if (kind[b] == BG_NONE || kind[b] == BG_3D || kind[b] == BG_LARGE) {
            continue;
        }
        key = BgKey(&e, b, kind[b], bgcnt[b], dispcnt);
        while (NitroPort_WideArtToShare(key, i, &pixels, &hofs, &vofs, &full, name, sizeof(name))) {
            memcpy(px, pixels, sizeof(px));
            if (StripBgArt(&e, b, kind[b], bgcnt[b], dispcnt, hofs, vofs, full, pixels, px) &&
                NitroPort_WideArtShareWrite(name, px) == 0) {
                shared++;
            } else {
                i++;   /* (not now: another time, where the BG can be told from) */
            }
        }
    }
    if (dispcnt & 0x1000) {
        /* The OBJ groups': their sprites' own pixels left out (a group's
         * picture only goes where none of its OBJs is anyway), and those
         * moved along made NITRO_WIDE_ART_GAME (drawn from the sprites on
         * the row: DrawObjs). */
        NitroObjGroup groups[32];
        int count = ObjGroups(&e, dispcnt, groups, 32), g;

        for (g = 0; g < count; g++) {
            const u16 *pixels;
            int hofs, vofs, full, i = 0, x, y, drawn = -1, drawnDx = 0, drawnDy = 0;

            while (NitroPort_WideArtToShare(groups[g].key, i, &pixels, &hofs, &vofs, &full, name, sizeof(name))) {
                /* (how far the group has moved since the picture was
                 * made, the shorter way round OAM's 512 x 256: as
                 * LookUpObjArt has it) */
                int dx = (groups[g].x - hofs + 512) & 511, dy = (groups[g].y - vofs + 256) & 255;

                dx = dx >= 256 ? dx - 512 : dx;
                dy = dy >= 128 ? dy - 256 : dy;

                memcpy(px, pixels, sizeof(px));
                if (drawn < 0 || dx != drawnDx || dy != drawnDy) {
                    /* the group alone, without its picture, back where
                     * the picture was made (its OBJs moved back by as far
                     * as the group has moved since: a group that slides
                     * is mostly off the canvas where it is now) */
                    ObjFrame *f = &sCaptureObjFrame;
                    ObjLine *line = &sCaptureObjLine;
                    Engine there = e;
                    int k;

                    memcpy(oam, e.oam, sizeof(oam));
                    for (k = 0; k < 128; k++) {
                        u8 *o = oam + k * 8;
                        u16 a0 = Rd16(o, 0), a1 = Rd16(o, 2), a2 = Rd16(o, 4);
                        int mode = (a0 >> 10) & 3, prio = (a2 >> 10) & 3, pal = (a2 >> 12) & 15;
                        int group = (prio << 5) | ((a0 & 0x2000) ? 16 : pal);

                        if (mode >= 2 || group != groups[g].group) {
                            continue;
                        }
                        a0 = (u16)((a0 & ~0xFFu) | ((a0 - dy) & 0xFF));
                        a1 = (u16)((a1 & ~0x1FFu) | ((a1 - dx) & 0x1FF));
                        o[0] = (u8)a0;
                        o[1] = (u8)(a0 >> 8);
                        o[2] = (u8)a1;
                        o[3] = (u8)(a1 >> 8);
                    }
                    there.oam = oam;
                    SortObjs(&there, f);
                    for (y = 0; y < H; y++) {
                        int n = 0;

                        for (k = 0; k < f->lineCount[y]; k++) {
                            const Obj *obj = &f->obj[f->onLine[y][k]];

                            if (obj->mode < 2 && ObjGroupOf(obj) == groups[g].group) {
                                f->onLine[y][n++] = f->onLine[y][k];
                            }
                        }
                        f->lineCount[y] = (u8)n;
                    }
                    f->artCount = 0;
                    drawn = 0;
                    drawnDx = dx;
                    drawnDy = dy;
                    for (y = 0; y < H; y++) {
                        u16 *row = layer + y * NITRO_WIDE_ART_W;

                        if (!DrawObjs(&there, f, dispcnt, y, line)) {
                            memset(row, 0, NITRO_WIDE_ART_W * sizeof(u16));
                            continue;
                        }
                        for (x = 0; x < NITRO_WIDE_ART_W; x++) {
                            row[x] = (line->color[x] & OPAQUE) ? line->color[x] : 0;
                            drawn |= row[x] != 0;
                        }
                    }
                }
                if (drawn > 0) {
                    /* The sprites' own pixels moved along (a strip of
                     * sprites that goes round, copied on into a band):
                     * the game's own, drawn from the sprites that far
                     * back on the row, wherever the strip is (first: a
                     * pixel the sprites cover now they may not cover
                     * elsewhere). */
                    int round, dx2, dy2;

                    memset(sShareRef, 0, sizeof(u16) * SHARE_RW * SHARE_RH);
                    for (y = 0; y < H; y++) {
                        for (x = 0; x < NITRO_WIDE_ART_W; x++) {
                            SHARE_REF(x, y) = layer[y * NITRO_WIDE_ART_W + x];
                        }
                    }
                    for (round = 0; round < 3; round++) {
                        if (ShareBestMove(px, pixels, 1, &dx2, &dy2) == 0 || ShareMark(px, dx2, dy2) == 0) {
                            break;
                        }
                    }
                }
                for (y = 0; y < H; y++) {
                    for (x = 0; x < NITRO_WIDE_ART_W; x++) {
                        u16 *c = &px[y * NITRO_WIDE_ART_W + x], g2 = layer[y * NITRO_WIDE_ART_W + x];

                        if (!(full & NITRO_WIDE_ART_FULL) && x >= e.origin && x < e.origin + W) {
                            *c = 0;
                        } else if (drawn > 0 && (*c & OPAQUE) && (g2 & OPAQUE) && (g2 & 0x7FFF) == (*c & 0x7FFF)) {
                            *c = 0;   /* (the sprites' own, where they are: nothing to add) */
                        }
                    }
                }
                if (NitroPort_WideArtShareWrite(name, px) == 0) {
                    shared++;
                } else {
                    i++;
                }
            }
        }
    }
    return shared;
}

/* (DrawChanged) Layers drawn into otherwise: their picture whole again the
 * next time, whichever engine's they were. */
static void LayersDrawnInto(const u16 *a, const u16 *b)
{
    int i;

    for (i = 0; i < 2; i++) {
        if (sPicture[i].under == a || sPicture[i].over == a || (b != NULL && (sPicture[i].under == b || sPicture[i].over == b))) {
            sPicture[i].valid = 0;
        }
    }
}

void NitroPort_Render2D(int engine, u16 *out)
{
    LayersDrawnInto(out, NULL);
    Render(engine, out, NULL);
}

void NitroPort_Render2DSplit(int engine, u16 *under, NitroRender2DSplit *split)
{
    LayersDrawnInto(under, split != NULL ? split->over : NULL);
    Render(engine, under, split);
}

void NitroPort_CaptureEngineA(const u16 *picture)
{
    const u16 *img3d = NitroPort_Gx3dAcquireImage();
    const u8 *alpha3d = img3d != NULL ? NitroPort_Gx3dImageAlpha(img3d) : NULL;

    NitroPort_CaptureEngineAImage(picture, img3d, alpha3d);
    if (img3d != NULL) {
        NitroPort_Gx3dReleaseImage(img3d);
    }
}

BOOL NitroPort_EngineAOnTop(void)
{
    /* POWCNT1 bit 15: engine A's picture goes to the upper screen. */
    return (IO16(0x304) & 0x8000) != 0;
}

/* The display capture, one frame long: the DS clears DISPCAPCNT.E at the
 * end of the frame. The game (its dual-3D display) captures the main
 * engine's 2D+3D composite as a 16-bit image into an LCDC-mapped VRAM
 * bank, where the sub engine's BG2 direct-colour bitmap shows it, or
 * blended with a VRAM image (the title screen's shimmer). */
/* The capture with the 3D image it takes, when the caller has it (the
 * frame hook's: the in-between frame's image on the V-blank between game
 * frames, else the scene's); img3d NULL: the capture without the 3D. */
/* The capture's A pixel: the picture's, with the 3D image folded in where
 * its alpha says so (the DS's display capture takes the 3D over the 2D). */
static inline u16 CapSelect(u16 pic, u16 im3, u32 a3)
{
    if (a3 == 31) {
        return (u16)(im3 | 0x8000u);
    }
    if (a3 != 0) {
        return (u16)(BlendIn16(im3 & 0x7FFFu, pic & 0x7FFFu, a3 >> 1, 16 - (a3 >> 1)) | 0x8000u);
    }
    return pic;
}

/* The capture's blend of two channels, a from source A and b from B (each
 * 0-31), by eva and evb: min(31, (a eva + b evb + 8) >> 4), as a table
 * indexed (a << 5) | b, made again only when the weights change. */
static const u8 *CapBlendTable(u32 eva, u32 evb)
{
    static u8 table[32 * 32];
    static u32 madeFor = 0xFFFFFFFFu;
    u32 a, b;

    if (madeFor != ((eva << 8) | evb)) {
        madeFor = (eva << 8) | evb;
        for (a = 0; a < 32; a++) {
            for (b = 0; b < 32; b++) {
                u32 c = (a * eva + b * evb + 8u) >> 4;

                table[(a << 5) | b] = (u8)(c > 0x1Fu ? 0x1Fu : c);
            }
        }
    }
    return table;
}

/* (a drawing thread: NitroPort_CaptureTake) DISPCAPCNT as the frame left it,
 * and whether the capture reads the registers taken (sState[0]'s) rather
 * than the live ones */
static u32 sCapTaken;
static int sCapFromTaken;

int NitroPort_CaptureArmed(void)
{
    u32 cap = sCapFromTaken ? sCapTaken : Rd32(NitroPort_IoReg, 0x64);

    return (cap & 0x80000000u) != 0;
}

void NitroPort_CaptureTake(void)
{
    u32a *p = (u32a *)(NitroPort_IoReg + 0x64);

    sCapTaken = *p;
    sCapFromTaken = 1;
    /* The capture is the frame's: done as far as the game can tell. */
    if (sCapTaken & 0x80000000u) {
        *p = sCapTaken & ~0x80000000u;
    }
}

/* One row of the capture's blend of A (the picture, with the 3D image im
 * over it where its alpha al says; im NULL: the picture alone) and B, by
 * the table t (CapBlendTable). A pixel without its top bit takes no part;
 * the result has it where a part with a weight did (flagA, flagB: 0x8000
 * when eva, evb aren't 0). On its own, so the loop's values stay in
 * registers. */
static void CapBlendRow(u16 *d, const u16 *a2, const u16 *im, const u8 *al, const u16 *b, int width, const u8 *t,
                        u32 flagA, u32 flagB)
{
    int x;

    for (x = 0; x < width; x++) {
        u32 aPix = a2[x], v = b[x], flag;

        if (im != NULL) {
            u32 a3 = al[x];

            if (a3 == 31) {
                aPix = (u32)im[x] | 0x8000u;
            } else if (a3 != 0) {
                aPix = (u32)BlendIn16(im[x] & 0x7FFFu, aPix & 0x7FFFu, a3 >> 1, 16 - (a3 >> 1)) | 0x8000u;
            }
        }
        flag = ((aPix & flagA) | (v & flagB)) & 0x8000u;
        aPix &= 0u - (aPix >> 15);   /* (no part: its channels 0, its weight drops out) */
        v &= 0u - (v >> 15);
        d[x] = (u16)(t[((aPix & 0x1Fu) << 5) | (v & 0x1Fu)] | (t[(aPix & 0x3E0u) | ((v >> 5) & 0x1Fu)] << 5) |
                     (t[((aPix >> 5) & 0x3E0u) | ((v >> 10) & 0x1Fu)] << 10) | flag);
    }
}

/* CapBlendRow when eva + evb <= 16 (the title's 12 and 4): no channel can
 * pass 31, so all three are blended at once in one word, red in bits 0-9,
 * blue in 10-20 and green in 21-31 (BlendIn16's spacing): with weights in
 * sixteenths none reaches the next, and two multiplies make the pixel. The
 * same results as the table's. */
static void CapBlendRowPacked(u16 *d, const u16 *a2, const u16 *im, const u8 *al, const u16 *b, int width, u32 eva,
                              u32 evb)
{
    const u32 round = 8u | (8u << 10) | (8u << 21);
    const u32 flagA = eva != 0 ? 0x8000u : 0u, flagB = evb != 0 ? 0x8000u : 0u;
    int x;

    for (x = 0; x < width; x++) {
        u32 aPix = a2[x], v = b[x], flag, pa, pb, sum;

        if (im != NULL) {
            u32 a3 = al[x];

            if (a3 == 31) {
                aPix = (u32)im[x] | 0x8000u;
            } else if (a3 != 0) {
                aPix = (u32)BlendIn16(im[x] & 0x7FFFu, aPix & 0x7FFFu, a3 >> 1, 16 - (a3 >> 1)) | 0x8000u;
            }
        }
        flag = ((aPix & flagA) | (v & flagB)) & 0x8000u;
        aPix &= 0u - (aPix >> 15);
        v &= 0u - (v >> 15);
        pa = (aPix & 0x7C1Fu) | ((aPix & 0x3E0u) << 16);
        pb = (v & 0x7C1Fu) | ((v & 0x3E0u) << 16);
        sum = pa * eva + pb * evb + round;
        d[x] = (u16)(((sum >> 4) & 0x7C1Fu) | ((sum >> 20) & 0x3E0u) | flag);
    }
}

/* (the GPU's renderer has its own: port_gx3d_pica.c) */
__attribute__((weak)) void NitroPort_Gx3dNoteCapture(const void *dest)
{
    (void)dest;
}

void NitroPort_CaptureEngineAImage(const u16 *picture, const u16 *img3d, const u8 *alpha3d)
{
    NitroPort_CaptureEngineAImageRows(picture, img3d, alpha3d, 0, NITRO_RENDER2D_MAX_H, 1);
}

int NitroPort_CaptureBlendPlan(uint16_t **dest, const uint16_t **srcB, uint32_t *eva, uint32_t *evb)
{
    const u8 *io = sCapFromTaken ? sState[0].io : NitroPort_IoReg;
    u32 cap = sCapFromTaken ? sCapTaken : Rd32(NitroPort_IoReg, 0x64);
    u32 dispcnt = Rd32(io, 0);
    u32 a = cap & 0x1Fu, b = (cap >> 8) & 0x1Fu, offset = ((cap >> 26) & 3u) * 0x4000u;

    /* (the cases CaptureEngineAImageRows blends A and B in: here only the
     * DS's whole screen, both weights in sixteenths, B a VRAM image) */
    if (!(cap & 0x80000000u) || ((cap >> 24) & 1u) || ((cap >> 25) & 1u) || ((cap >> 29) & 3u) != 2u ||
        ((cap >> 20) & 3u) != 3u) {
        return 0;
    }
    if (a > 16) {
        a = 16;
    }
    if (b > 16) {
        b = 16;
    }
    if (a + b > 16u || a == 0 || b == 0) {
        return 0;   /* (with a weight 0, CaptureEngineAImageRows copies a source instead) */
    }
    if (((dispcnt >> 16) & 3u) == 2) {
        offset = 0;
    }
    *dest = (u16 *)(NitroPort_VramBankHome((int)((cap >> 16) & 3u)) + (((cap >> 18) & 3u) * 0x4000u));
    *srcB = (const u16 *)(NitroPort_VramBankHome((int)((dispcnt >> 18) & 3u)) + offset);
    *eva = a;
    *evb = b;
    return 1;
}

void NitroPort_CaptureEngineAImageRows(const u16 *picture, const u16 *img3d, const u8 *alpha3d, int y0, int y1,
                                       int finish)
{
    const u8 *io = sCapFromTaken ? sState[0].io : NitroPort_IoReg;
    u32 cap = sCapFromTaken ? sCapTaken : Rd32(NitroPort_IoReg, 0x64);
    u32 size = (cap >> 20) & 3u;
    int width = size == 0 ? 128 : 256;
    int height = size == 0 ? 128 : (int)(64u * size);
    u32 mode = (cap >> 29) & 3u;
    u32 eva = cap & 0x1Fu, evb = (cap >> 8) & 0x1Fu;
    const u16 *srcB = NULL;
    u16 *dest;
    int y, x;

    if (!(cap & 0x80000000u)) {
        return;
    }
    if (((cap >> 24) & 1u) != 0) {
        /* Source A the 3D alone (the Pokedex's scene captures its 3D into
         * the bank BG2 shows): each pixel the 3D image's colour, with the
         * top bit where it drew something (alpha above 0), else 0. That
         * row then stands for the picture, with no 3D folded over it. */
        static u16 sCap3d[256 * 192];
        int yy, xx;

        for (yy = y0 < 0 ? 0 : y0; yy < (y1 < 192 ? y1 : 192); yy++) {
            for (xx = 0; xx < 256; xx++) {
                int i = yy * 256 + xx;

                sCap3d[i] = (img3d != NULL && alpha3d != NULL && alpha3d[i] != 0)
                                ? (u16)((img3d[i] & 0x7FFFu) | 0x8000u) : 0;
            }
        }
        picture = sCap3d;
        img3d = NULL;
        alpha3d = NULL;
    }
    if (eva > 16) {
        eva = 16;
    }
    if (evb > 16) {
        evb = 16;
    }
    dest = (u16 *)(NitroPort_VramBankHome((int)((cap >> 16) & 3u)) + (((cap >> 18) & 3u) * 0x4000u));
    if (mode == 1 || mode == 2 || mode == 3) {
        /* Source B: the VRAM image the main engine's bitmap base names
         * (the title's background image), read at the capture's offset. */
        u32 dispcnt = Rd32(io, 0);
        u32 srcvram = (dispcnt >> 18) & 3u;
        u32 offset = (((cap >> 26) & 3u) * 0x4000u);

        if (((dispcnt >> 16) & 3u) == 2) {
            offset = 0;
        }
        srcB = (const u16 *)(NitroPort_VramBankHome((int)srcvram) + offset);
    }
    {
        /* The 2D+3D source: the engine A picture over which the 3D image
         * sits (the capture takes the 3D even where BG0-3D is off: the
         * game renders its dual-3D scenes that way). */
        static int sDumped;

        if (sDumped < 1 && y0 == 0 && y1 > 0 && img3d != NULL && alpha3d != NULL && srcB != NULL) {
            int i;

            sDumped++;
            for (i = 0; i < 4; i++) {
                NitroPort_Log("[swcap] row%u pic %04x %04x %04x %04x 3d %04x %04x %04x %04x a3 %02x %02x %02x %02x "
                              "B %04x %04x %04x %04x",
                              i * 48u, picture[i * 48u * 256], picture[i * 48u * 256 + 1],
                              picture[i * 48u * 256 + 2], picture[i * 48u * 256 + 3],
                              img3d[i * 48u * 256], img3d[i * 48u * 256 + 1],
                              img3d[i * 48u * 256 + 2], img3d[i * 48u * 256 + 3],
                              alpha3d[i * 48u * 256], alpha3d[i * 48u * 256 + 1],
                              alpha3d[i * 48u * 256 + 2], alpha3d[i * 48u * 256 + 3],
                              srcB[i * 48u * 256], srcB[i * 48u * 256 + 1],
                              srcB[i * 48u * 256 + 2], srcB[i * 48u * 256 + 3]);
            }
        }
        for (y = y0 < 0 ? 0 : y0; y < (y1 < height ? y1 : height); y++) {
            const u16 *a2 = picture + y * 256;
            u16 *d = dest + y * width;

            if (mode == 0 || (eva == 16 && evb == 0)) {
                /* The capture is just source A as it stands: the picture
                 * with the 3D folded in (mode 0, or the blend with all of
                 * A's weight and none of B's — the title's capture). */
                if (img3d != NULL && alpha3d != NULL) {
                    const u16 *im = img3d + y * 256;
                    const u8 *al = alpha3d + y * 256;

                    for (x = 0; x < width; x++) {
                        d[x] = CapSelect(a2[x], im[x], al[x]);
                    }
                } else if (width == 256) {
                    memcpy(d, a2, 512u);
                } else {
                    for (x = 0; x < width; x++) {
                        d[x] = a2[x];
                    }
                }
            } else if (mode == 1 || (eva == 0 && evb == 16)) {
                /* Source B whole (mode 1, or the blend with all of B's
                 * weight and none of A's). */
                const u16 *b = srcB != NULL ? srcB + y * 256 : NULL;

                if (b == NULL) {
                    memset(d, 0, (size_t)width * 2u);
                } else if (width == 256) {
                    memcpy(d, b, 512u);
                } else {
                    for (x = 0; x < width; x++) {
                        d[x] = b[x];
                    }
                }
            } else if (eva == 0 && evb == 0) {
                /* Both weights 0: nothing shows. */
                memset(d, 0, (size_t)width * 2u);
            } else {
                /* The real blend (mode 2 or 3): each pixel of A (the
                 * picture with the 3D folded in) and B by eva and evb. */
                const u16 *im = img3d != NULL && alpha3d != NULL ? img3d + y * 256 : NULL;
                const u8 *al = img3d != NULL && alpha3d != NULL ? alpha3d + y * 256 : NULL;
                const u16 *b = srcB != NULL ? srcB + y * 256 : NULL;

                if (b != NULL) {
                    /* (both sources: each channel from the frame's table
                     * rather than two multiplies and a clamp; the title's
                     * afterimage, every frame) */
                    if (eva + evb <= 16u) {
                        CapBlendRowPacked(d, a2, im, al, b, width, eva, evb);
                    } else {
                        CapBlendRow(d, a2, im, al, b, width, CapBlendTable(eva, evb), eva != 0 ? 0x8000u : 0u,
                                    evb != 0 ? 0x8000u : 0u);
                    }
                    continue;
                }
                for (x = 0; x < width; x++) {
                    u16 aPix = im != NULL ? CapSelect(a2[x], im[x], al[x]) : a2[x];
                    u32 rD, gD, bD, aD;
                    u32 aA = (aPix >> 15) & 1u;

                    if (b != NULL) {
                        u32 v = b[x];
                        u32 aB = (v >> 15) & 1u;

                        rD = ((aPix & 0x1Fu) * aA * eva + (v & 0x1Fu) * aB * evb + 8u) >> 4;
                        gD = (((aPix >> 5) & 0x1Fu) * aA * eva + ((v >> 5) & 0x1Fu) * aB * evb + 8u) >> 4;
                        bD = (((aPix >> 10) & 0x1Fu) * aA * eva + ((v >> 10) & 0x1Fu) * aB * evb + 8u) >> 4;
                        aD = ((eva != 0 && aA) || (evb != 0 && aB)) ? 1u : 0u;
                    } else if (eva != 0 && aA) {
                        rD = (((aPix & 0x1Fu) * eva) + 8u) >> 4;
                        gD = ((((aPix >> 5) & 0x1Fu) * eva) + 8u) >> 4;
                        bD = ((((aPix >> 10) & 0x1Fu) * eva) + 8u) >> 4;
                        aD = 1u;
                    } else {
                        rD = gD = bD = aD = 0;
                    }
                    if (rD > 0x1Fu) {
                        rD = 0x1Fu;
                    }
                    if (gD > 0x1Fu) {
                        gD = 0x1Fu;
                    }
                    if (bD > 0x1Fu) {
                        bD = 0x1Fu;
                    }
                    d[x] = (u16)(rD | (gD << 5) | (bD << 10) | (aD << 15));
                }
            }
        }
    }
    if (!finish) {
        return;   /* (the rows alone: another call finishes the capture) */
    }
    {
        /* The title's display capture: whether the 3D image reaches it (the
         * title's Kyurem is the 3D over the pre-rendered background). Off
         * unless PORT_CAPLOG is set. */
        static unsigned sTitleLogs;
        static int sTitleLogOn = -1;

        if (sTitleLogOn < 0) {
            sTitleLogOn = getenv("PORT_CAPLOG") != NULL;
        }
        if (sTitleLogOn && (sTitleLogs++ % 60u) == 0) {
            unsigned nz = 0, full = 0, i;

            if (img3d != NULL && alpha3d != NULL) {
                for (i = 0; i < 256u * 192u; i += 8u) {
                    if ((img3d[i] & 0x7fffu) != 0) {
                        nz++;
                    }
                    if (alpha3d[i] >= 31) {
                        full++;
                    }
                }
            }
            NitroPort_Log("[swcap] title cap %08lx img %p a %p nz %u full %u pic %04x 3d %04x a3 %02x dest %04x",
                          (unsigned long)cap, (const void *)img3d, (const void *)alpha3d, nz, full,
                          img3d != NULL ? picture[(96 * 256) + 128] : 0,
                          img3d != NULL ? img3d[(96 * 256) + 128] : 0,
                          alpha3d != NULL ? alpha3d[(96 * 256) + 128] : 0,
                          dest[(96 * 256) + 128]);
        }
    }
    {
        u32 *p = (u32a *)(NitroPort_IoReg + 0x64);
        static int told;

        if (!sCapFromTaken) {
            *p = cap & ~0x80000000u;   /* (taken: cleared then, NitroPort_CaptureTake) */
        }
        /* The capture is also the bank's contents wherever else the DS
         * maps it: the game double-buffers its dual-3D screen between
         * VRAM C and D, and the sub engine's BG2 bitmap reads the sub-BG
         * view of the bank it shows. */
        {
            u32 bank = (cap >> 16) & 3u;
            u32 vramcntC = io[0x242];
            u32 vramcntD = io[0x243];

            if ((bank == 2 && vramcntC == 0x84) || (bank == 3 && vramcntD == 0x84)) {
                memcpy(NitroPort_DbBgVram, dest, (size_t)width * (size_t)height * 2u);
            }
        }
        /* (a whole screen's capture: the GPU's renderer may draw it from its
         * own picture of the screen, NitroPort_Gx3dNoteCapture) */
        if (mode == 0 && width == 256 && height == 192) {
            NitroPort_Gx3dNoteCapture(dest);
        }
        if (told < 12) {
            u32 lit = 0, aApx = 0, aBpx = 0, lite = 0;
            u16 aMin = 0xFFFF, aMax = 0, bMin = 0xFFFF, bMax = 0;

            for (y = 0; y < height; y++) {
                for (x = 0; x < width; x++) {
                    u16 v = dest[y * width + x];

                    lit += v != 0;
                    if (v > 0x3FFF) {
                        lite++;
                    }
                }
            }
            for (y = 0; y < height; y++) {
                for (x = 0; x < width; x++) {
                    u16 a = picture[y * 256 + x] & 0x7FFFu;
                    u16 b = srcB != NULL ? srcB[y * 256 + x] : 0;

                    aApx += (picture[y * 256 + x] & 0x8000u) != 0;
                    aBpx += srcB != NULL && (b & 0x8000u) != 0;
                    if (a < aMin) {
                        aMin = a;
                    }
                    if (a > aMax) {
                        aMax = a;
                    }
                    if (b < bMin) {
                        bMin = b;
                    }
                    if (b > bMax) {
                        bMax = b;
                    }
                }
            }
            told++;
            NitroPort_Log("[swcap] %08lx lit %lu light %lu aA %lu aB %lu A %04x..%04x B %04x..%04x vramcnt C=%02x D=%02x",
                          (unsigned long)cap, (unsigned long)lit, (unsigned long)lite, (unsigned long)aApx,
                          (unsigned long)aBpx, aMin, aMax, bMin, bMax, NitroPort_IoReg[0x242],
                          NitroPort_IoReg[0x243]);
        }
    }
}

void NitroPort_RenderScreens(u16 *top, u16 *bottom)
{
    BOOL aOnTop = NitroPort_EngineAOnTop();

    NitroPort_Render2D(0, aOnTop ? top : bottom);
    NitroPort_Render2D(1, aOnTop ? bottom : top);
}

/* ------------------------------------------------- unchanged screens */

/* A 32-bit FNV-1a hash of words, two lanes at a time. */
static u32 HashWords(const u8 *p, u32 bytes, u32 h)
{
    const u32a *w = (const u32a *)p;
    u32 n = bytes / 8, h2 = h ^ 0x9E3779B9u, i;

    for (i = 0; i < n; i++) {
        h = (h ^ w[2 * i]) * 16777619u;
        h2 = (h2 ^ w[2 * i + 1]) * 16777619u;
    }
    return (h ^ (h2 * 31u)) * 16777619u;
}

/* The bytes of a BG's map: a text BG's 2 KB blocks, an affine one's byte
 * a tile, an extended one's 2 bytes a tile; 0 for none (a bitmap, the 3D). */
static u32 MapBytes(int kind, u16 bgcnt)
{
    u32 tiles = (u32)(128 << (bgcnt >> 14)) / 8;

    switch (kind) {
    case BG_TEXT:
        return (u32)(sTextSizes[bgcnt >> 14][0] / 8) * (u32)(sTextSizes[bgcnt >> 14][1] / 8) * 2;
    case BG_AFFINE:
        return tiles * tiles;
    case BG_EXTENDED:
        return (bgcnt & 0x80) ? 0 : tiles * tiles * 2;
    default:
        return 0;
    }
}

/* (TakeMaps) VRAM bytes copied to the shadow, round the VRAM's end, and
 * hashed into h. */
/* (the 32-byte blocks of each engine's sMapShadow that a take changed,
 * since its last check: SplitIfChanged's lines of changed maps and tiles,
 * BgDirtyLines) */
static u32 sMapDirtyA[0x80000 / 32 / 32], sMapDirtyB[0x20000 / 32 / 32];

/* (NitroPort_Render2DFast) Each engine's takes that changed its shadow:
 * the maps' signature from it, not the bytes hashed again (TakeBytes) */
static u32 sTakeGen[2];
/* (engine A's take by part: NitroPort_Render2DTakeState's note) */
uint64_t NitroPort_Render2DTakePart[4];
unsigned NitroPort_Render2DTakeCount[3];

/* (a block of the take the same in the shadow: whole aligned blocks word by
 * word, inline; a memcmp call for each 32-byte block, a tile or a map's
 * part, was most of the take's compares, 2026-12-29) */
static inline int TakeSame(const u8 *a, const u8 *b, u32 n)
{
    if (n == 32u && !(((uintptr_t)a | (uintptr_t)b) & 3u)) {
        const u32 *x = (const u32 *)(const void *)a, *y = (const u32 *)(const void *)b;

        return ((x[0] ^ y[0]) | (x[1] ^ y[1]) | (x[2] ^ y[2]) | (x[3] ^ y[3]) | (x[4] ^ y[4]) | (x[5] ^ y[5]) |
                (x[6] ^ y[6]) | (x[7] ^ y[7])) == 0;
    }
    return memcmp(a, b, n) == 0;
}

static int TakeRun(u8 *shadow, const u8 *vram, u32 at, u32 run)
{
    u32 *dirty = shadow == sMapShadowA ? sMapDirtyA : sMapDirtyB;
    u32 end = at + run, blk;
    int changed = 0;

    for (blk = at & ~31u; blk < end; blk += 32u) {
        u32 lo = blk < at ? at : blk, hi = blk + 32u > end ? end : blk + 32u;

        if (!TakeSame(shadow + lo, vram + lo, hi - lo)) {
            u32 b = blk >> 5;

            memcpy(shadow + lo, vram + lo, hi - lo);
            __atomic_fetch_or(&dirty[b >> 5], 1u << (b & 31u), __ATOMIC_RELAXED);
            changed = 1;
        }
    }
    return changed;
}

static u32 TakeBytes(u8 *shadow, const u8 *vram, u32 mask, u32 base, u32 size, u32 h)
{
    u32 off;

    for (off = 0; off < size;) {
        u32 at = (base + off) & mask, run = mask + 1 - at;

        if (run > size - off) {
            run = size - off;
        }
        if (NitroPort_Render2DFast) {
            /* (where and how much, and whether it changed: a count of the
             * takes that changed the shadow, in TakeMaps. Each taken byte
             * hashed again after the compare that found it the same was
             * half of a battle's take, ~1.9 ms on an Old 3DS, 2026-12-14) */
            if (TakeRun(shadow, vram, at, run)) {
                sTakeGen[shadow == sMapShadowA ? 0 : 1]++;
            }
            h = (h ^ at) * 16777619u;
            h = (h ^ run) * 16777619u;
        } else {
            TakeRun(shadow, vram, at, run);
            h = HashWords(shadow + at, run & ~7u, h);
        }
        off += run;
    }
    return h;
}

/* The BGs a taken state shows (on any of its lines, with an H-blank
 * effect) copied to the engine's sMapShadow, and their hash: their maps,
 * the tiles on them (each once), a bitmap BG's picture. */
static u32 TakeMaps(int engine, const State2D *st)
{
    u8 *shadow = engine ? sMapShadowB : sMapShadowA;
    const u8 *vram = engine ? NitroPort_DbBgVram : NitroPort_BgVram;
    u32 mask = engine ? 0x1FFFFu : 0x7FFFFu;
    u32 bases[16], sizes[16], chars[16];
    static u32 tileTaken[0x80000 / 32 / 32];   /* (32 bytes a bit) */
    int n = 0, line, bg, i;
    u32 h = 2166136261u;
    Engine e;
    /* (each BG's tiles as its last walk of its map found them, the take's
     * order: taken again from the list while its map is the same, the same
     * runs as the walk would take. A map's 1024-4096 entries walked each take
     * for the same ~100 tiles were ~0.6 ms of engine A's ~1 ms take,
     * 2026-12-29. chain: the BGs before all from their lists, so the tiles
     * they took, which the walk leaves out, are the same) */
    static struct {
        int valid;
        u32 base, size, chars, tileBytes, n;
        u16 blk[1024];
    } lists[2][16];
    int ei = engine ? 1 : 0, chain = NitroPort_Render2DFast && !st->lines;

    memset(&e, 0, sizeof(e));
    memset(tileTaken, 0, sizeof(tileTaken));
    e.isA = engine == 0;
    for (line = 0; line < (st->lines ? H : 1); line++) {
        const u8 *io = st->lines ? st->lineRegs[line] : st->io + (engine ? 0x1000 : 0);
        u32 dispcnt = Rd32(io, 0);

        for (bg = 0; bg < 4; bg++) {
            u16 bgcnt = Rd16(io, 8 + (u32)bg * 2);
            int kind;
            u32 base, size, charBase, tileBytes, entries, k;
            int wide16;

            if (!(dispcnt & (0x100u << bg))) {
                continue;
            }
            kind = BgKind(&e, bg, dispcnt);
            if (kind == BG_EXTENDED && (bgcnt & 0x80)) {
                /* a bitmap: its picture (8 or 16 bits a pixel) */
                static const u32 bmp[4] = { 128 * 128, 256 * 256, 512 * 256, 512 * 512 };

                h = TakeBytes(shadow, vram, mask, ((bgcnt >> 8) & 0x1F) * 0x4000u,
                              bmp[bgcnt >> 14] * ((bgcnt & 0x4) ? 2u : 1u), h);
                continue;
            }
            if ((size = MapBytes(kind, bgcnt)) == 0) {
                continue;
            }
            base = ScreenBase(&e, bgcnt, dispcnt);
            charBase = CharBase(&e, bgcnt, dispcnt);
            for (i = 0; i < n && !(bases[i] == base && sizes[i] >= size && chars[i] == (charBase | (bgcnt & 0x80u) | (u32)kind)); i++) {
            }
            if (i < n) {
                continue;   /* (taken already) */
            }
            int slot = -1;
            u32 gen0 = sTakeGen[ei];

            if (n < 16) {
                bases[n] = base;
                sizes[n] = size;
                chars[n] = charBase | (bgcnt & 0x80u) | (u32)kind;
                slot = n;
                n++;
            }
            {
                uint64_t m0 = engine == 0 ? ClockNow() : 0;

                h = TakeBytes(shadow, vram, mask, base, size, h);
                if (engine == 0) {
                    NitroPort_Render2DTakePart[2] += ClockNow() - m0;
                    NitroPort_Render2DTakeCount[1] += size / 2;
                }
            }
            /* the tiles it shows (a text BG's 16 or 256 colours; an affine
             * one's byte a tile, an extended one's 2 bytes: 256 colours) */
            wide16 = kind != BG_AFFINE;
            tileBytes = (kind == BG_TEXT && !(bgcnt & 0x80)) ? 32u : 64u;
            entries = wide16 ? size / 2 : size;
            {
                uint64_t t0 = engine == 0 ? ClockNow() : 0;
                __typeof__(&lists[0][0]) list = slot >= 0 ? &lists[ei][slot] : NULL;

                if (list != NULL && chain && sTakeGen[ei] == gen0 && list->valid && list->base == base &&
                    list->size == size && list->chars == chars[slot] && list->tileBytes == tileBytes) {
                    /* (its map the same: its tiles from the list) */
                    for (k = 0; k < list->n; k++) {
                        u32 blk = list->blk[k], at = blk << 5;

                        tileTaken[blk >> 5] |= 1u << (blk & 31);
                        if (tileBytes == 64) {
                            u32 b2 = ((at + 32) & mask) >> 5;

                            tileTaken[b2 >> 5] |= 1u << (b2 & 31);
                        }
                        h = TakeBytes(shadow, vram, mask, at, tileBytes, h);
                    }
                    if (engine == 0) {
                        NitroPort_Render2DTakeCount[2] += list->n;
                        NitroPort_Render2DTakePart[3] += ClockNow() - t0;
                    }
                    continue;
                }
                chain = 0;
                if (list != NULL) {
                    list->valid = NitroPort_Render2DFast && !st->lines;
                    list->base = base;
                    list->size = size;
                    list->chars = chars[slot];
                    list->tileBytes = tileBytes;
                    list->n = 0;
                }
                for (k = 0; k < entries; k++) {
                    u32 tile = wide16 ? (Rd16(shadow, (base + k * 2) & mask) & 0x3FFu) : shadow[(base + k) & mask];
                    u32 at = (charBase + tile * tileBytes) & mask, blk = at >> 5;

                    if (tileTaken[blk >> 5] & (1u << (blk & 31))) {
                        continue;
                    }
                    tileTaken[blk >> 5] |= 1u << (blk & 31);
                    if (list != NULL) {
                        if (list->n < 1024) {
                            list->blk[list->n++] = (u16)blk;
                        } else {
                            list->valid = 0;
                        }
                    }
                    if (tileBytes == 64) {
                        blk = ((at + 32) & mask) >> 5;
                        tileTaken[blk >> 5] |= 1u << (blk & 31);
                    }
                    h = TakeBytes(shadow, vram, mask, at, tileBytes, h);
                    if (engine == 0) {
                        NitroPort_Render2DTakeCount[2]++;
                    }
                }
                if (engine == 0) {
                    NitroPort_Render2DTakePart[3] += ClockNow() - t0;
                }
            }
        }
    }
    if (NitroPort_Render2DFast) {
        h = (h ^ sTakeGen[engine ? 1 : 0]) * 16777619u;   /* (the takes that changed something: TakeBytes) */
    }
    return h;
}

/* ------------------------------------------------- the 2D's recorder */
/* (NitroPort_Render2DRecStart, debug builds' PORT_2D_RECORD) Engine A's
 * inputs, each time its state is taken and drawn, for the PC's replay
 * (port/tools/render2d_replay --rec): the VRAM's changed 256-byte blocks
 * since the last take, the state taken, the split asked for and what the
 * renderer keeps from the game (sprites' moves, fine scrolls), and what came
 * out (drawn or not, the picture's hash, the times). Records: u32 type,
 * u32 bytes, the bytes (padded to 4). */
enum { REC_VRAM = 1, REC_TAKE = 2, REC_SPLIT = 3, REC_RESULT = 4 };
typedef struct RecSplitExtra {
    int smoothObjs, widePictures;
    uint8_t oamMoveTold[128];
    int16_t oamMoveX[128], oamMoveY[128];
    struct {
        int32_t ofs[2];
        int age, valid;
    } bgFine[4];
    int wideArtCount;   /* (newer recordings) */
} RecSplitExtra;
typedef struct RecResult {
    int32_t drawn, width, height, lineLo, lineHi;
    uint32_t underHash, overHash, alphaHash;
    uint64_t takeTicks, checkTicks, drawTicks, objTicks, wallTicks;
    uint32_t alphaShown;   /* (1: alphaHash of the shown pixels' alone; older recordings hadn't this) */
    uint32_t spare;
} RecResult;

static const State2D *sRecPlaySt;   /* (NitroPort_Render2DRecPlay: the take's) */
static u8 *sRec, *sRecRef[3];
static size_t sRecUsed, sRecCap;
static volatile int sRecOn;
static uint64_t sRecTakeTicks;

static void RecPut(u32 type, const void *a, u32 n)
{
    u32 pad = (n + 3u) & ~3u;

    if (sRec == NULL || sRecUsed + 8u + pad > sRecCap) {
        __atomic_store_n(&sRecOn, 0, __ATOMIC_RELEASE);   /* (full: stopped) */
        return;
    }
    memcpy(sRec + sRecUsed, &type, 4);
    memcpy(sRec + sRecUsed + 4, &n, 4);
    memcpy(sRec + sRecUsed + 8, a, n);
    memset(sRec + sRecUsed + 8 + n, 0, pad - n);
    sRecUsed += 8u + pad;
}

static void RecTake(const State2D *st, uint64_t ticks)
{
    unsigned char *const live[3] = { NitroPort_BgVram, NitroPort_ObjVram, NitroPort_LcdcVram };
    static const u32 size[3] = { 0x80000, 0x40000, 0xA4000 };
    int k;

    for (k = 0; k < 3; k++) {
        u32 off;

        for (off = 0; off < size[k]; off += 256u) {
            if (memcmp(sRecRef[k] + off, live[k] + off, 256) != 0) {
                u32 blk[2 + 64];

                memcpy(sRecRef[k] + off, live[k] + off, 256);
                blk[0] = (u32)k;
                blk[1] = off;
                memcpy(&blk[2], live[k] + off, 256);
                RecPut(REC_VRAM, blk, sizeof(blk));
            }
        }
    }
    RecPut(REC_TAKE, st, sizeof(*st));
    sRecTakeTicks = ticks;
}

int NitroPort_Render2DRecStart(size_t bytes)
{
    static const u32 size[3] = { 0x80000, 0x40000, 0xA4000 };
    int k;

    if (sRec != NULL) {
        return 0;
    }
    for (k = 0; k < 3; k++) {
        sRecRef[k] = calloc(1, size[k]);
    }
    sRec = malloc(bytes);
    if (sRec == NULL || sRecRef[0] == NULL || sRecRef[1] == NULL || sRecRef[2] == NULL) {
        free(sRec);
        sRec = NULL;
        for (k = 0; k < 3; k++) {
            free(sRecRef[k]);
            sRecRef[k] = NULL;
        }
        return 0;
    }
    sRecCap = bytes;
    memcpy(sRec, "P2D2REC1", 8);
    sRecUsed = 8;
    __atomic_store_n(&sRecOn, 1, __ATOMIC_RELEASE);
    return 1;
}

/* Stopped and written to path (NULL: dropped); the bytes written. */
long NitroPort_Render2DRecStop(const char *path)
{
    long n = -1;
    int k;

    __atomic_store_n(&sRecOn, 0, __ATOMIC_RELEASE);
    if (sRec == NULL) {
        return -1;
    }
    if (path != NULL) {
        FILE *f = fopen(path, "wb");

        if (f != NULL) {
            n = (long)fwrite(sRec, 1, sRecUsed, f);
            fclose(f);
        }
    }
    free(sRec);
    sRec = NULL;
    for (k = 0; k < 3; k++) {
        free(sRecRef[k]);
        sRecRef[k] = NULL;
    }
    return n;
}

int NitroPort_Render2DRecording(void)
{
    return __atomic_load_n(&sRecOn, __ATOMIC_ACQUIRE);
}

static u32 RecHash(const void *p, size_t bytes)
{
    return HashWords((const u8 *)p, (u32)(bytes & ~7u), 2166136261u);
}

/* (the alphas of the pixels shown alone: a clear pixel's is whatever was
 * there before) */
static u32 RecAlphaHash(const u16 *over, const u8 *alpha, size_t n)
{
    u32 h = 2166136261u;
    size_t i;

    for (i = 0; i < n; i++) {
        if (over[i] & 0x8000u) {
            h = (h ^ alpha[i]) * 16777619u;
        }
    }
    return h;
}

/* Everything an engine's picture comes from: its registers, palettes, OAM,
 * VRAM (as the CPU sees it, and the LCDC banks it may use as extended
 * palettes or for VRAM display), the VRAM bank settings and POWCNT1. */
static void RecTake(const State2D *st, uint64_t ticks);

/* (engine A's take by part, clock ticks, for the [2dsplit] line: the
 * registers', palettes' and OAM's copies; the wider screen's lists; the
 * maps (TakeMaps' map runs); their tiles (its entries' walk and the tiles'
 * runs). And the takes, map entries walked and tile runs taken) */
/* ------------------------------------------------- the place name sign, BW2's
 * Black 2's place name sign (walking from a route into a town and back) is
 * BG3 shown only inside the OBJ window, the window's sprites sliding with the
 * name's own sprites over it. Each of its frames had engine A drawn again on
 * ~70 lines, 12-17 ms on an Old 3DS, and the 3D lost a third of its pictures
 * as it slid (2026-12-30: with it not drawn again, the crossings' stutters
 * halved, the scenes left out 140 to 10). With NitroPort_Render2DObjSigns
 * on, a state taken with it (ObjSignOf) is drawn without it: BG3, the
 * sprites and the OBJ window off, all sprites hidden, so the picture stays
 * the same as it slides; the sign is pasted over the picture's layers in
 * front of the 3D afterwards (NitroPort_Render2DObjSignPaste), and taken off
 * before the next draw (NitroPort_Render2DObjSignRestore). It's in front of
 * everything else shown, opaque: what the DS shows there. */
static volatile int sObjSignsOn;
static struct {
    int on;          /* (the last take's was one: the state below) */
    u8 io[0x60];
    u8 oam[0x400];
    u8 pltt[0x400];
} sObjSign;
static uint32_t sObjSignTakes;

void NitroPort_Render2DObjSigns(int on)
{
    __atomic_store_n(&sObjSignsOn, on != 0, __ATOMIC_RELEASE);
}

/* (a sprite's DS place, as OAM has it: x -256 to 255, y -128 to 191 where
 * it goes round; its size) */
static void ObjSignBox(u16 a0, u16 a1, int *x, int *y, int *w, int *h)
{
    int shape = (a0 >> 14) & 3, size = (a1 >> 14) & 3;

    *w = sObjSize[shape][size][0];
    *h = sObjSize[shape][size][1];
    *x = a1 & 0x1FF;
    if (*x >= 256) {
        *x -= 512;
    }
    *y = a0 & 0xFF;
    if (*y + *h > 256) {
        *y -= 256;
    }
}

/* Whether a taken state (its registers and OAM) shows the sign so: the OBJ
 * window the only window, outside it everything shown but BG3, inside it
 * BG3 too; no colour effect, no mosaic, no H-blank effect (the caller's);
 * BG3 a text BG of 256 x 256 (no extended palettes), every layer shown in
 * front of it empty (the 3D not), and every sprite on the DS's screen a
 * window's or a normal one (not affine, no mosaic, no extended palettes)
 * whole on it, the normal ones in front of BG3. */
static int ObjSignOf(const u8 *io, const u8 *oam)
{
    u32 dispcnt = Rd32(io, 0);
    u16 winout = Rd16(io, 0x4A), bldcnt = Rd16(io, 0x50), bg3 = Rd16(io, 0x0E);
    int out = winout & 0x3F, objw = (winout >> 8) & 0x3F, p3 = bg3 & 3, bg, k;

    if ((dispcnt & 0xE000) != 0x8000 || (dispcnt & 0x1808) != 0x1808 || (dispcnt & 7) != 0 ||
        ((dispcnt >> 16) & 3) != 1 || (out & 0x08) || !(out & 0x10) || objw != (out | 0x08) || (bldcnt & 0xC0) != 0 ||
        (bg3 & 0xC040) != 0 || ((bg3 & 0x80) && (dispcnt & 0x40000000u))) {
        return 0;
    }
    for (bg = 0; bg < 3; bg++) {
        u16 cnt = Rd16(io, 8 + bg * 2);

        if (!(dispcnt & (0x100u << bg)) || !(out & (1 << bg)) || (int)(cnt & 3) > p3) {
            continue;   /* (not shown, or behind it) */
        }
        if (bg == 0 || BgTextRowsShown(io, NitroPort_BgVram, bg) != 0) {
            return 0;   /* (the 3D, or something, in front of it) */
        }
    }
    for (k = 0; k < 128; k++) {
        u16 a0 = Rd16(oam, (u32)k * 8), a1 = Rd16(oam, (u32)k * 8 + 2), a2 = Rd16(oam, (u32)k * 8 + 4);
        int mode = (a0 >> 10) & 3, x, y, w, h;

        if (!(a0 & 0x100) && (a0 & 0x200)) {
            continue;   /* (hidden) */
        }
        if (mode != 2 && (int)((a2 >> 10) & 3) > p3) {
            continue;   /* (behind BG3: not the sign's, left in the picture: a weather's snow) */
        }
        if ((a0 & 0x100) || ((a0 >> 14) & 3) == 3) {
            return 0;
        }
        ObjSignBox(a0, a1, &x, &y, &w, &h);
        if (x >= W || x + w <= 0 || y >= H || y + h <= 0) {
            continue;   /* (off the screen) */
        }
        if (mode == 1 || mode == 3 || (a0 & 0x1000) || ((a0 & 0x2000) && (dispcnt & 0x80000000u)) || x < 0 ||
            x + w > W) {
            return 0;
        }
    }
    return 1;
}

/* (NitroPort_Render2DTakeState, engine A) The state taken: when it's the
 * sign, kept, and the copy the picture is drawn from left without it. */
static void ObjSignTake(State2D *st)
{
    int k;

    sObjSign.on = __atomic_load_n(&sObjSignsOn, __ATOMIC_ACQUIRE) && !st->lines && ObjSignOf(st->io, st->oam);
    if (!sObjSign.on) {
        return;
    }
    memcpy(sObjSign.io, st->io, sizeof(sObjSign.io));
    memcpy(sObjSign.oam, st->oam, sizeof(sObjSign.oam));
    memcpy(sObjSign.pltt, st->pltt, sizeof(sObjSign.pltt));
    sObjSignTakes++;
    st->io[1] &= (u8)~0x88;   /* (DISPCNT: BG3 and the OBJ window off) */
    {
        int p3 = Rd16(st->io, 0x0E) & 3;

        for (k = 0; k < 128; k++) {
            u16 a0 = Rd16(st->oam, (u32)k * 8), a2 = Rd16(st->oam, (u32)k * 8 + 4);

            if (((a0 >> 10) & 3) != 2 && (int)((a2 >> 10) & 3) > p3) {
                continue;   /* (behind the sign: a weather's, kept) */
            }
            st->oam[k * 8] = 0;
            st->oam[k * 8 + 1] = 0x02;   /* (hidden) */
            st->oam[k * 8 + 2] = 0;
            st->oam[k * 8 + 3] = 0;
            st->oam[k * 8 + 4] = 0;
            st->oam[k * 8 + 5] = 0;
        }
    }
}

/* (RecTake: a recording has the state as the game set it) */
static void ObjSignUnpatch(State2D *st, int back)
{
    static u8 io[0x60], oam[0x400];

    if (!sObjSign.on) {
        return;
    }
    if (!back) {
        memcpy(io, st->io, sizeof(io));
        memcpy(oam, st->oam, sizeof(oam));
        memcpy(st->io, sObjSign.io, sizeof(io));
        memcpy(st->oam, sObjSign.oam, sizeof(oam));
    } else {
        memcpy(st->io, io, sizeof(io));
        memcpy(st->oam, oam, sizeof(oam));
    }
}

/* (NitroPort_Render2DObjSignPaste) A sprite of the sign: its place and
 * size, flips, 8 bits a pixel, its tiles' address and palette. */
typedef struct {
    short x, y, w, h;
    u8 hflip, vflip, bpp8;
    u16 pal;     /* (its first colour's index: 16 a palette, 4 bits a pixel) */
    u32 tile;    /* (its first tile's address) */
    u32 rowStep; /* (from a row of its tiles to the next) */
} SignObj;

static void ObjSignObjOf(u32 dispcnt, u16 a0, u16 a1, u16 a2, SignObj *o)
{
    int x, y, w, h;

    ObjSignBox(a0, a1, &x, &y, &w, &h);
    o->x = (short)x;
    o->y = (short)y;
    o->w = (short)w;
    o->h = (short)h;
    o->hflip = (a1 & 0x1000) != 0;
    o->vflip = (a1 & 0x2000) != 0;
    o->bpp8 = (a0 & 0x2000) != 0;
    o->pal = o->bpp8 ? 0 : (u16)((a2 >> 12) << 4);
    if (dispcnt & 0x10) {   /* (1D) */
        o->tile = (u32)(a2 & 0x3FF) * (32u << ((dispcnt >> 20) & 3));
        o->rowStep = (u32)(w >> 3) * (o->bpp8 ? 64u : 32u);
    } else {
        o->tile = (u32)(a2 & 0x3FF) * 32u;
        o->rowStep = 1024u;
    }
}

/* A sprite's pixels on line y (on it): each one's palette index into
 * out[x] (0 clear), from where it starts on the screen; the DS's columns
 * only. Returns the first column, *end the last + 1. */
static int ObjSignRow(const SignObj *o, int y, u8 *out, int *end)
{
    int ty = o->vflip ? o->h - 1 - (y - o->y) : y - o->y;
    int x0 = o->x < 0 ? 0 : o->x, x1 = o->x + o->w > W ? W : o->x + o->w, x;
    u32 row = o->tile + (u32)(ty >> 3) * o->rowStep + (u32)(ty & 7) * (o->bpp8 ? 8u : 4u);

    for (x = x0; x < x1;) {
        int tx = o->hflip ? o->w - 1 - (x - o->x) : x - o->x;
        u32 addr = row + (u32)(tx >> 3) * (o->bpp8 ? 64u : 32u);
        int n = o->hflip ? (tx & 7) + 1 : 8 - (tx & 7), i;

        if (n > x1 - x) {
            n = x1 - x;
        }
        if (o->bpp8) {
            for (i = 0; i < n; i++, tx += o->hflip ? -1 : 1) {
                out[x + i] = NitroPort_ObjVram[(addr + (u32)(tx & 7)) & 0x3FFFFu];
            }
        } else {
            u32 bits = (u32)NitroPort_ObjVram[addr & 0x3FFFFu] | (u32)NitroPort_ObjVram[(addr + 1u) & 0x3FFFFu] << 8 |
                       (u32)NitroPort_ObjVram[(addr + 2u) & 0x3FFFFu] << 16 |
                       (u32)NitroPort_ObjVram[(addr + 3u) & 0x3FFFFu] << 24;

            for (i = 0; i < n; i++, tx += o->hflip ? -1 : 1) {
                out[x + i] = (u8)((bits >> ((tx & 7) * 4)) & 15u);
            }
        }
        x += n;
    }
    *end = x1;
    return x0;
}

/* The rows the sign was pasted on and what they had: the layers in front
 * of the 3D (and, the replay's check, behind it) of the DS's 256 columns at
 * origin in a canvas width wide. */
static struct {
    u16 *over, *under;
    u8 *alpha;
    int width, origin;
    u8 row[H];
    u16 overWas[H][W], underWas[H][W];
    u8 alphaWas[H][W];
} sObjSignPasted;
uint32_t NitroPort_Render2DObjSignPastes;

void NitroPort_Render2DObjSignRestore(void)
{
    int y;

    if (sObjSignPasted.over == NULL) {
        return;
    }
    for (y = 0; y < H; y++) {
        size_t at = (size_t)y * sObjSignPasted.width + sObjSignPasted.origin;

        if (!sObjSignPasted.row[y]) {
            continue;
        }
        memcpy(sObjSignPasted.over + at, sObjSignPasted.overWas[y], W * 2);
        memcpy(sObjSignPasted.alpha + at, sObjSignPasted.alphaWas[y], W);
        if (sObjSignPasted.under != NULL) {
            memcpy(sObjSignPasted.under + at, sObjSignPasted.underWas[y], W * 2);
        }
        sObjSignPasted.row[y] = 0;
    }
    sObjSignPasted.over = NULL;
}

/* (NitroPort_Render2DObjSignPaste) The sign as last worked out, each row's
 * pixels (have: shown; col their colours), and what it was worked out
 * from, hashed (ObjSignKey): pasted again as it is while that's the same,
 * the sign at rest most of the time it's up. */
static struct {
    int valid;
    u32 key;
    u8 row[H];
    u8 have[H][W];
    u16 col[H][W];
} sObjSignLast;
uint32_t NitroPort_Render2DObjSignReused;

static u32 ObjSignHash(u32 h, const u8 *p, u32 n)
{
    u32 i;

    for (i = 0; i + 4 <= n; i += 4) {
        h = (h ^ Rd32(p, i)) * 16777619u;
    }
    return h;
}

/* What the sign shows is worked out from: its registers, OAM, palettes,
 * BG3's map and the tiles on it, the sprites' tiles. */
static u32 ObjSignKey(void)
{
    const u8 *io = sObjSign.io;
    u32 dispcnt = Rd32(io, 0);
    u16 bg3 = Rd16(io, 0x0E);
    u32 map = ((bg3 >> 8) & 0x1F) * 0x800u + ((dispcnt >> 27) & 7) * 0x10000u;
    u32 chr = ((bg3 >> 2) & 0xF) * 0x4000u + ((dispcnt >> 24) & 7) * 0x10000u;
    u32 bytes = (bg3 & 0x80) ? 64u : 32u, h = 2166136261u, last = 0x400, i;

    h = ObjSignHash(h, io, sizeof(sObjSign.io));
    for (i = 0; i < 128; i++) {
        u16 a0 = Rd16(sObjSign.oam, i * 8), a2 = Rd16(sObjSign.oam, i * 8 + 4);

        if (((a0 >> 10) & 3) != 2 && (int)((a2 >> 10) & 3) > (int)(bg3 & 3)) {
            continue;   /* (behind BG3: not the sign's) */
        }
        h = ObjSignHash(h, sObjSign.oam + i * 8, 8);
    }
    h = ObjSignHash(h, sObjSign.pltt, sizeof(sObjSign.pltt));
    for (i = 0; i < 1024; i++) {
        u32 entry = Rd16(NitroPort_BgVram, (map + i * 2u) & 0x7FFFFu), tile = entry & 0x3FF;

        h = (h ^ entry) * 16777619u;
        if (tile != last) {
            u32 at = (chr + tile * bytes) & 0x7FFFFu;

            last = tile;
            h = ObjSignHash(h, NitroPort_BgVram + at, at + bytes <= 0x80000u ? bytes : 0x80000u - at);
        }
    }
    for (i = 0; i < 128; i++) {
        u16 a0 = Rd16(sObjSign.oam, i * 8), a1 = Rd16(sObjSign.oam, i * 8 + 2), a2 = Rd16(sObjSign.oam, i * 8 + 4);
        int mode = (a0 >> 10) & 3;
        SignObj o;
        int ty;

        if (((a0 & 0x200) && !(a0 & 0x100)) || (mode != 0 && mode != 2) ||
            (mode == 0 && (int)((a2 >> 10) & 3) > (int)(bg3 & 3))) {
            continue;
        }
        ObjSignObjOf(dispcnt, a0, a1, a2, &o);
        if (o.x >= W || o.x + o.w <= 0 || o.y >= H || o.y + o.h <= 0) {
            continue;
        }
        /* (each row of its tiles: as wide as it, 8 lines) */
        for (ty = 0; ty < o.h; ty += 8) {
            u32 at = (o.tile + (u32)(ty >> 3) * o.rowStep) & 0x3FFFFu, n = (u32)(o.w >> 3) * (o.bpp8 ? 64u : 32u);

            h = ObjSignHash(h, NitroPort_ObjVram + at, at + n <= 0x40000u ? n : 0x40000u - at);
        }
    }
    return h;
}

/* (the sign as last worked out, pasted again) */
static void ObjSignPasteLast(uint16_t *over, uint8_t *alpha, uint16_t *under, int width, int origin)
{
    int y, x;

    for (y = 0; y < H; y++) {
        size_t at = (size_t)y * width + origin;
        const u8 *have = sObjSignLast.have[y];
        const u16 *col = sObjSignLast.col[y];

        if (!sObjSignLast.row[y]) {
            continue;
        }
        memcpy(sObjSignPasted.overWas[y], over + at, W * 2);
        memcpy(sObjSignPasted.alphaWas[y], alpha + at, W);
        if (under != NULL) {
            memcpy(sObjSignPasted.underWas[y], under + at, W * 2);
        }
        sObjSignPasted.row[y] = 1;
        for (x = 0; x < W; x++) {
            if (have[x]) {
                over[at + x] = (u16)(col[x] | OPAQUE);
                alpha[at + x] = 16;
                if (under != NULL) {
                    under[at + x] = col[x];
                }
            }
        }
    }
}

void NitroPort_Render2DObjSignLinesDrawn(const uint8_t *mask, int lo, int hi)
{
    int y;

    if (sObjSignPasted.over == NULL) {
        return;
    }
    for (y = lo < 0 ? 0 : lo; y < hi && y < H; y++) {
        if (mask == NULL || mask[y]) {
            sObjSignPasted.row[y] = 0;   /* (drawn over: the picture's own again, nothing to take off) */
        }
    }
}

int NitroPort_Render2DObjSignPaste(uint16_t *over, uint8_t *alpha, uint16_t *under, int width, int origin, int kept)
{
    const u8 *io = sObjSign.io;
    u32 dispcnt = Rd32(io, 0);
    u16 bg3 = Rd16(io, 0x0E);
    u32 map = ((bg3 >> 8) & 0x1F) * 0x800u + ((dispcnt >> 27) & 7) * 0x10000u;
    u32 chr = ((bg3 >> 2) & 0xF) * 0x4000u + ((dispcnt >> 24) & 7) * 0x10000u;
    int hofs = Rd16(io, 0x1C) & 0x1FF, vofs = Rd16(io, 0x1E) & 0x1FF, bpp8 = (bg3 & 0x80) != 0;
    int k, y, nWin = 0, nObj = 0, any = 0, yLo = H, yHi = 0;
    static SignObj wins[128], objs[128];
    u8 win[W], have[W], idx[W];
    u16 col[W];
    const u8 *objPltt = sObjSign.pltt + 0x200;

    if (width < W) {
        width = W;
    }
    if (kept && sObjSign.on && sObjSignPasted.over == over && sObjSignPasted.alpha == alpha &&
        sObjSignPasted.under == under && sObjSignPasted.width == width && sObjSignPasted.origin == origin &&
        sObjSignLast.valid && sObjSignLast.key == ObjSignKey()) {
        /* (the picture kept since the paste but its lines drawn over,
         * NitroPort_Render2DObjSignLinesDrawn, and the same sign: pasted
         * again on those alone) */
        int y, again = 0;

        for (y = 0; y < H; y++) {
            size_t at = (size_t)y * width + origin;
            int x;

            if (!sObjSignLast.row[y] || sObjSignPasted.row[y]) {
                continue;
            }
            memcpy(sObjSignPasted.overWas[y], over + at, W * 2);
            memcpy(sObjSignPasted.alphaWas[y], alpha + at, W);
            if (under != NULL) {
                memcpy(sObjSignPasted.underWas[y], under + at, W * 2);
            }
            sObjSignPasted.row[y] = 1;
            for (x = 0; x < W; x++) {
                if (sObjSignLast.have[y][x]) {
                    over[at + x] = (u16)(sObjSignLast.col[y][x] | OPAQUE);
                    alpha[at + x] = 16;
                    if (under != NULL) {
                        under[at + x] = sObjSignLast.col[y][x];
                    }
                }
            }
            again = 1;
        }
        NitroPort_Render2DObjSignReused++;
        return again ? 1 : 2;
    }
    NitroPort_Render2DObjSignRestore();
    if (!sObjSign.on || over == NULL || alpha == NULL) {
        return 0;
    }
    sObjSignPasted.over = over;
    sObjSignPasted.alpha = alpha;
    sObjSignPasted.under = under;
    sObjSignPasted.width = width;
    sObjSignPasted.origin = origin;
    {
        u32 key = ObjSignKey();

        if (sObjSignLast.valid && sObjSignLast.key == key) {
            ObjSignPasteLast(over, alpha, under, width, origin);
            NitroPort_Render2DObjSignReused++;
            return 2;   /* (the same as before) */
        }
        sObjSignLast.key = key;
        sObjSignLast.valid = 1;
        memset(sObjSignLast.row, 0, sizeof(sObjSignLast.row));
    }
    /* (the window's sprites, and the normal ones front to back: by
     * priority, then by number; those on the screen) */
    for (k = 0; k < 4; k++) {
        int i;

        for (i = 0; i < 128; i++) {
            u16 a0 = Rd16(sObjSign.oam, (u32)i * 8), a1 = Rd16(sObjSign.oam, (u32)i * 8 + 2),
                a2 = Rd16(sObjSign.oam, (u32)i * 8 + 4);
            int mode = (a0 >> 10) & 3;
            SignObj o;

            if (((a0 & 0x200) && !(a0 & 0x100)) || (mode == 2 ? k != 0 : mode != 0 || (int)((a2 >> 10) & 3) != k || k > (int)(bg3 & 3))) {
                continue;
            }
            ObjSignObjOf(dispcnt, a0, a1, a2, &o);
            if (o.x >= W || o.x + o.w <= 0 || o.y >= H || o.y + o.h <= 0) {
                continue;
            }
            if (mode == 2) {
                wins[nWin++] = o;
            } else {
                objs[nObj++] = o;
            }
            if (o.y < yLo) {
                yLo = o.y < 0 ? 0 : o.y;
            }
            if (o.y + o.h > yHi) {
                yHi = o.y + o.h > H ? H : o.y + o.h;
            }
        }
    }
    for (y = yLo; y < yHi; y++) {
        int x, x0, x1, lineAny = 0, winLo = W, winHi = 0;

        /* (the window: where its sprites have a pixel) */
        for (k = 0; k < nWin; k++) {
            const SignObj *o = &wins[k];

            if (y < o->y || y >= o->y + o->h) {
                continue;
            }
            if (winLo > winHi) {
                memset(win, 0, sizeof(win));
            }
            x0 = ObjSignRow(o, y, idx, &x1);
            for (x = x0; x < x1; x++) {
                win[x] |= idx[x] != 0;
            }
            if (x0 < winLo) {
                winLo = x0;
            }
            if (x1 > winHi) {
                winHi = x1;
            }
        }
        memset(have, 0, sizeof(have));
        /* (the normal ones: the first to have a pixel shows it) */
        for (k = 0; k < nObj; k++) {
            const SignObj *o = &objs[k];

            if (y < o->y || y >= o->y + o->h) {
                continue;
            }
            x0 = ObjSignRow(o, y, idx, &x1);
            for (x = x0; x < x1; x++) {
                if (!have[x] && idx[x] != 0) {
                    col[x] = PlttColor(objPltt, o->bpp8 ? idx[x] : o->pal + idx[x]);
                    have[x] = 1;
                    lineAny = 1;
                }
            }
        }
        /* (BG3 inside the window, a tile's row at a time) */
        if (winLo < winHi) {
            int ty = (y + vofs) & 255;
            u32 mapRow = map + (u32)(ty >> 3) * 64u;

            for (x = winLo; x < winHi;) {
                int tx = (x + hofs) & 255, n = 8 - (tx & 7), i;
                u32 entry = Rd16(NitroPort_BgVram, (mapRow + (u32)(tx >> 3) * 2u) & 0x7FFFFu), tile = entry & 0x3FF;
                int py = (entry & 0x800) ? 7 - (ty & 7) : (ty & 7), flip = (entry & 0x400) ? 7 : 0;

                if (n > winHi - x) {
                    n = winHi - x;
                }
                if (bpp8) {
                    const u8 *c = NitroPort_BgVram + ((chr + tile * 64u + (u32)py * 8u) & 0x7FFF8u);

                    for (i = 0; i < n; i++) {
                        u32 index = c[((tx & 7) + i) ^ flip];

                        if (index != 0 && win[x + i] && !have[x + i]) {
                            col[x + i] = PlttColor(sObjSign.pltt, index);
                            have[x + i] = 1;
                            lineAny = 1;
                        }
                    }
                } else {
                    u32 bits = Rd32(NitroPort_BgVram, (chr + tile * 32u + (u32)py * 4u) & 0x7FFFCu);
                    u32 pal = (entry >> 12) << 4;

                    if (bits != 0) {
                        for (i = 0; i < n; i++) {
                            u32 index = (bits >> ((((tx & 7) + i) ^ flip) * 4)) & 15u;

                            if (index != 0 && win[x + i] && !have[x + i]) {
                                col[x + i] = PlttColor(sObjSign.pltt, pal + index);
                                have[x + i] = 1;
                                lineAny = 1;
                            }
                        }
                    }
                }
                x += n;
            }
        }
        if (!lineAny) {
            continue;
        }
        {
            size_t at = (size_t)y * width + origin;

            memcpy(sObjSignPasted.overWas[y], over + at, W * 2);
            memcpy(sObjSignPasted.alphaWas[y], alpha + at, W);
            if (under != NULL) {
                memcpy(sObjSignPasted.underWas[y], under + at, W * 2);
            }
            sObjSignPasted.row[y] = 1;
            for (x = 0; x < W; x++) {
                if (have[x]) {
                    over[at + x] = (u16)(col[x] | OPAQUE);
                    alpha[at + x] = 16;
                    if (under != NULL) {
                        under[at + x] = col[x];
                    }
                }
            }
            sObjSignLast.row[y] = 1;
            memcpy(sObjSignLast.have[y], have, W);
            memcpy(sObjSignLast.col[y], col, W * 2);
            any = 1;
        }
    }
    NitroPort_Render2DObjSignPastes += (uint32_t)any;
    return 1;
}


/* ------------------------------------------- the sign drawn by the GPU
 * (NitroPort_Render2DObjSignGpu) Pasted, the sign still changed the
 * picture each frame it slid: the picture's layers in front of the 3D
 * converted for the GPU again, ~1 ms a frame, and the paste ~0.85 ms
 * (2026-12-30). Drawn by the GPU, the picture stays the same: BG3 inside
 * the window as quads of its picture, one a window's sprite (each a
 * rectangle with every pixel shown), and the normal sprites as quads of
 * their pixels, in the same picture's rows SIGN_ATLAS_Y0 to _Y1 - 1 (no
 * window there), back to front. */
#define SIGN_ATLAS_Y0 64
#define SIGN_ATLAS_Y1 160
static struct {
    u32 key;
    int ok;                /* (drawn so: the windows rectangles, the sprites fitting) */
    short ax[128], ay[128];  /* (each normal sprite's place in the picture, by its order) */
    /* (the window's quads as last worked out, and what from: its sprites'
     * attributes, the content's key) */
    int winValid, nWin, winQuads;
    u32 winKey;
    u16 winAttr[128][3];
    short winQ[128][8];
} sObjSignGpu;

int NitroPort_Render2DObjSignGpu(uint16_t *pic, uint32_t *key, short (*q)[8], int max)
{
    const u8 *io = sObjSign.io;
    u32 dispcnt = Rd32(io, 0);
    u16 bg3 = Rd16(io, 0x0E);
    static SignObj wins[128], objs[128];
    static u16 attr[128][3], winAttr[128][3];
    int nWin = 0, nObj = 0, k, i, n = 0;
    u32 h = 2166136261u;

    if (!sObjSign.on) {
        return -1;
    }
    /* (its sprites as the paste takes them: the window's, and the normal
     * ones front to back) */
    for (k = 0; k < 4; k++) {
        for (i = 0; i < 128; i++) {
            u16 a0 = Rd16(sObjSign.oam, (u32)i * 8), a1 = Rd16(sObjSign.oam, (u32)i * 8 + 2),
                a2 = Rd16(sObjSign.oam, (u32)i * 8 + 4);
            int mode = (a0 >> 10) & 3;
            SignObj o;

            if (((a0 & 0x200) && !(a0 & 0x100)) || (mode == 2 ? k != 0 : mode != 0 || (int)((a2 >> 10) & 3) != k || k > (int)(bg3 & 3))) {
                continue;
            }
            ObjSignObjOf(dispcnt, a0, a1, a2, &o);
            /* (those on the screen, and those near it, above or to the
             * side: the sign's sliding in, which come on one by one, its
             * picture the same all the while; not those parked below it) */
            if (o.x >= W + 64 || o.x + o.w <= -64 || o.y >= H || o.y + o.h <= -64) {
                continue;
            }
            /* (what it shows, not where: its attributes but its place) */
            h = (h ^ ((u32)(a0 & 0xFF00) | (u32)(a1 & 0xFE00) << 16)) * 16777619u;
            h = (h ^ a2) * 16777619u;
            {
                int ty;

                for (ty = 0; ty < o.h; ty += 8) {
                    u32 at = (o.tile + (u32)(ty >> 3) * o.rowStep) & 0x3FFFFu,
                        nb = (u32)(o.w >> 3) * (o.bpp8 ? 64u : 32u);

                    h = ObjSignHash(h, NitroPort_ObjVram + at, at + nb <= 0x40000u ? nb : 0x40000u - at);
                }
            }
            if (mode == 2) {
                winAttr[nWin][0] = a0;
                winAttr[nWin][1] = a1;
                winAttr[nWin][2] = a2;
                wins[nWin++] = o;
            } else {
                attr[nObj][0] = a0;
                attr[nObj][1] = a1;
                attr[nObj][2] = a2;
                objs[nObj++] = o;
            }
        }
    }
    /* (and BG3: its registers, map, tiles; the palettes) */
    h = ObjSignHash(h, io + 0x08, 8);
    h = ObjSignHash(h, io + 0x1C, 4);
    h = (h ^ (dispcnt & 0x3F000010u)) * 16777619u;
    h = ObjSignHash(h, sObjSign.pltt, sizeof(sObjSign.pltt));
    {
        u32 map = ((bg3 >> 8) & 0x1F) * 0x800u + ((dispcnt >> 27) & 7) * 0x10000u;
        u32 chr = ((bg3 >> 2) & 0xF) * 0x4000u + ((dispcnt >> 24) & 7) * 0x10000u;
        u32 bytes = (bg3 & 0x80) ? 64u : 32u, last = 0x400;

        for (i = 0; i < 1024; i++) {
            u32 entry = Rd16(NitroPort_BgVram, (map + (u32)i * 2u) & 0x7FFFFu), tile = entry & 0x3FF;

            h = (h ^ entry) * 16777619u;
            if (tile != last) {
                u32 at = (chr + tile * bytes) & 0x7FFFFu;

                last = tile;
                h = ObjSignHash(h, NitroPort_BgVram + at, at + bytes <= 0x80000u ? bytes : 0x80000u - at);
            }
        }
    }
    h = h == 0 ? 1 : h;
    if (h != *key || h != sObjSignGpu.key) {
        /* (its picture made again: the windows checked, the sprites
         * placed, BG3 and the sprites' pixels) */
        int x, y, shelfX = 0, shelfY = SIGN_ATLAS_Y0, shelfH = 0, hofs = Rd16(io, 0x1C) & 0x1FF,
                  vofs = Rd16(io, 0x1E) & 0x1FF, bpp8 = (bg3 & 0x80) != 0;
        u32 map = ((bg3 >> 8) & 0x1F) * 0x800u + ((dispcnt >> 27) & 7) * 0x10000u;
        u32 chr = ((bg3 >> 2) & 0xF) * 0x4000u + ((dispcnt >> 24) & 7) * 0x10000u;
        u8 idx[W];

        sObjSignGpu.key = h;
        sObjSignGpu.ok = 1;
        for (k = 0; k < nObj && sObjSignGpu.ok; k++) {
            if (shelfX + objs[k].w > W) {
                shelfX = 0;
                shelfY += shelfH;
                shelfH = 0;
            }
            if (shelfY + objs[k].h > SIGN_ATLAS_Y1) {
                sObjSignGpu.ok = 0;   /* (too many to fit) */
                break;
            }
            sObjSignGpu.ax[k] = (short)shelfX;
            sObjSignGpu.ay[k] = (short)shelfY;
            shelfX += objs[k].w;
            if (objs[k].h > shelfH) {
                shelfH = objs[k].h;
            }
        }
        if (sObjSignGpu.ok) {
            memset(pic, 0, 256u * 256u * 2u);
            for (y = 0; y < H; y++) {
                int ty = (y + vofs) & 255;
                u32 mapRow = map + (u32)(ty >> 3) * 64u;

                if (y >= SIGN_ATLAS_Y0 && y < SIGN_ATLAS_Y1) {
                    continue;
                }
                for (x = 0; x < W; x++) {
                    int tx = (x + hofs) & 255;
                    u32 entry = Rd16(NitroPort_BgVram, (mapRow + (u32)(tx >> 3) * 2u) & 0x7FFFFu), tile = entry & 0x3FF,
                        index;
                    int px = (entry & 0x400) ? 7 - (tx & 7) : (tx & 7), py = (entry & 0x800) ? 7 - (ty & 7) : (ty & 7);

                    if (bpp8) {
                        index = NitroPort_BgVram[(chr + tile * 64u + (u32)py * 8u + (u32)px) & 0x7FFFFu];
                    } else {
                        u8 pair = NitroPort_BgVram[(chr + tile * 32u + (u32)py * 4u + (u32)(px >> 1)) & 0x7FFFFu];

                        index = (px & 1) ? (u32)(pair >> 4) : (u32)(pair & 15);
                        if (index != 0) {
                            index += (entry >> 12) << 4;
                        }
                    }
                    if (index != 0) {
                        pic[y * 256 + x] = (u16)(PlttColor(sObjSign.pltt, index) | OPAQUE);
                    }
                }
            }
            /* (the sprites' pixels unflipped, each at its place) */
            for (k = 0; k < nObj; k++) {
                SignObj o = objs[k];
                int ty;

                o.hflip = o.vflip = 0;
                o.x = 0;
                for (ty = 0; ty < o.h; ty++) {
                    int x0, x1;

                    o.y = (short)-ty;   /* (its row ty on line 0) */
                    x0 = ObjSignRow(&o, 0, idx, &x1);
                    for (x = x0; x < x1; x++) {
                        if (idx[x] != 0) {
                            pic[(sObjSignGpu.ay[k] + ty) * 256 + sObjSignGpu.ax[k] + x] =
                                (u16)(PlttColor(sObjSign.pltt + 0x200, o.bpp8 ? idx[x] : o.pal + idx[x]) | OPAQUE);
                        }
                    }
                }
            }
        }
        *key = h;
    }
    if (!sObjSignGpu.ok) {
        return -1;
    }
    /* (the quads: BG3 in each window's rectangle, then the sprites back
     * to front) */
    if (sObjSignGpu.winValid && sObjSignGpu.winKey == h && sObjSignGpu.nWin == nWin &&
        memcmp(sObjSignGpu.winAttr, winAttr, (size_t)nWin * sizeof(winAttr[0])) == 0 &&
        sObjSignGpu.winQuads <= max) {
        /* (the window's sprites where they were, the same: its quads again) */
        memcpy(q, sObjSignGpu.winQ, (size_t)sObjSignGpu.winQuads * sizeof(q[0]));
        n = sObjSignGpu.winQuads;
    } else {
        /* (the window line by line, as the paste has it: its runs, each
         * run the same on the lines after one quad) */
        int y, yLo = H, yHi = 0, open0 = n;
        u8 win[W + 1], idx[W];

        for (k = 0; k < nWin; k++) {
            if (wins[k].y < yLo) {
                yLo = wins[k].y < 0 ? 0 : wins[k].y;
            }
            if (wins[k].y + wins[k].h > yHi) {
                yHi = wins[k].y + wins[k].h > H ? H : wins[k].y + wins[k].h;
            }
        }
        for (y = yLo; y < yHi; y++) {
            int x, any = 0, from = n;

            memset(win, 0, sizeof(win));
            for (k = 0; k < nWin; k++) {
                int x0, x1;

                if (y < wins[k].y || y >= wins[k].y + wins[k].h) {
                    continue;
                }
                x0 = ObjSignRow(&wins[k], y, idx, &x1);
                for (x = x0; x < x1; x++) {
                    win[x] |= idx[x] != 0;
                }
                any = 1;
            }
            if (!any) {
                open0 = n;
                continue;
            }
            if (y >= SIGN_ATLAS_Y0 && y < SIGN_ATLAS_Y1) {
                return -1;   /* (over the sprites' rows of the picture) */
            }
            for (x = 0; x < W;) {
                int x0, j2, merged = 0;

                if (!win[x]) {
                    x++;
                    continue;
                }
                x0 = x;
                while (x < W && win[x]) {
                    x++;
                }
                /* (the line before's same run, its quad ending there: made a line longer) */
                for (j2 = open0; j2 < from; j2++) {
                    if (q[j2][0] == x0 && q[j2][2] == x && q[j2][3] == y) {
                        q[j2][3] = (short)(y + 1);
                        q[j2][7] = (short)(y + 1);
                        merged = 1;
                        break;
                    }
                }
                if (merged) {
                    continue;
                }
                if (n >= max) {
                    return -1;
                }
                q[n][0] = (short)x0;
                q[n][1] = (short)y;
                q[n][2] = (short)x;
                q[n][3] = (short)(y + 1);
                q[n][4] = (short)x0;
                q[n][5] = (short)y;
                q[n][6] = (short)x;
                q[n][7] = (short)(y + 1);
                n++;
            }
        }
    }
    if (n <= (int)(sizeof(sObjSignGpu.winQ) / sizeof(sObjSignGpu.winQ[0]))) {
        memcpy(sObjSignGpu.winQ, q, (size_t)n * sizeof(q[0]));
        memcpy(sObjSignGpu.winAttr, winAttr, (size_t)nWin * sizeof(winAttr[0]));
        sObjSignGpu.nWin = nWin;
        sObjSignGpu.winQuads = n;
        sObjSignGpu.winKey = h;
        sObjSignGpu.winValid = 1;
    }
    for (k = nObj - 1; k >= 0; k--) {
        const SignObj *o = &objs[k];
        int y0 = o->y < 0 ? 0 : o->y, y1 = o->y + o->h > H ? H : o->y + o->h;
        int r0 = y0 - o->y, r1 = y1 - o->y, ax = sObjSignGpu.ax[k], ay = sObjSignGpu.ay[k];

        if (y0 >= y1 || o->x >= W || o->x + o->w <= 0) {
            continue;   /* (off the screen yet) */
        }
        if (o->x < 0 || o->x + o->w > W) {
            return -1;   /* (part of it off the side: not as ObjSignOf has them) */
        }
        if (n >= max) {
            return -1;
        }
        q[n][0] = o->x;
        q[n][1] = (short)y0;
        q[n][2] = (short)(o->x + o->w);
        q[n][3] = (short)y1;
        q[n][4] = (short)(o->hflip ? ax + o->w : ax);
        q[n][6] = (short)(o->hflip ? ax : ax + o->w);
        q[n][5] = (short)(o->vflip ? ay + o->h - r0 : ay + r0);
        q[n][7] = (short)(o->vflip ? ay + o->h - r1 : ay + r1);
        n++;
    }
    return n;
}

void NitroPort_Render2DTakeState(int engine)
{
    State2D *st = &sState[engine ? 1 : 0];
    uint64_t recStart = engine == 0 && __atomic_load_n(&sRecOn, __ATOMIC_ACQUIRE) ? ClockNow() : 0;
    uint64_t partAt = engine == 0 ? ClockNow() : 0, now;

    /* (only what an engine's picture reads: the registers up to 0x400
     * (engine A's, VRAMCNT, POWCNT1) and engine B's block, its own half of
     * the palettes and OAM. All 12 KB each take, both halves, was ~0.17 ms
     * of engine A's take on an Old 3DS, its caches missed, 2026-12-29) */
    {
        u32 half = engine ? 0x400u : 0u;

        memcpy(st->io, NitroPort_IoReg, 0x400);
        if (engine) {
            memcpy(st->io + 0x1000, NitroPort_IoReg + 0x1000, 0x400);
        }
        memcpy(st->pltt + half, NitroPort_Pltt + half, 0x400);
        memcpy(st->oam + half, NitroPort_Oam + half, 0x400);
    }
    st->lines = NitroPort_LineRegs.active;
    if (st->lines) {
        memcpy(st->lineRegs, NitroPort_LineRegs.regs[engine ? 1 : 0], sizeof(st->lineRegs));
    }
    memcpy(st->circles, sCircles[engine ? 1 : 0], sizeof(st->circles));
    if (engine == 0) {
        now = ClockNow();
        NitroPort_Render2DTakePart[0] += now - partAt;
        partAt = now;
        NitroPort_Render2DTakeCount[0]++;
    }
    if (sRecPlaySt != NULL && engine == 0) {
        /* (a recording played, NitroPort_Render2DRecPlay: its lists) */
        memcpy(st->wins, sRecPlaySt->wins, sizeof(st->wins));
        memcpy(st->nwins, sRecPlaySt->nwins, sizeof(st->nwins));
        memcpy(st->splits, sRecPlaySt->splits, sizeof(st->splits));
        memcpy(st->parts, sRecPlaySt->parts, sizeof(st->parts));
        st->nsplits = sRecPlaySt->nsplits;
        st->nparts = sRecPlaySt->nparts;
        st->winSerial = sRecPlaySt->winSerial;
    } else {
        int bg;

        st->winSerial = NitroPort_WideWindowsSerial();
        for (bg = 0; bg < 4; bg++) {
            st->nwins[bg] = NitroPort_WideWindows(engine ? 1 : 0, bg, st->wins[bg], NITRO_WIDE_MAX_WINDOWS);
        }
        st->nsplits = NitroPort_WideSplits(engine ? 1 : 0, st->splits);
        st->nparts = NitroPort_WideParts(engine ? 1 : 0, st->parts);
    }
    if (engine == 0) {
        now = ClockNow();
        NitroPort_Render2DTakePart[1] += now - partAt;
        partAt = now;
    }
    if (engine == 0) {
        ObjSignTake(st);   /* (the place name sign left out: before its maps are taken) */
    }
    st->mapHash = TakeMaps(engine ? 1 : 0, st);
    if (engine == 0 && __atomic_load_n(&sRecOn, __ATOMIC_ACQUIRE)) {
        ObjSignUnpatch(st, 0);
        RecTake(st, ClockNow() - recStart);
        ObjSignUnpatch(st, 1);
    }
    if (getenv("PORT_2D_DIFFLOG") != NULL) {
        /* (diagnosis) what of the engine's small state changed since the
         * frame before: its registers, palette and OAM, byte ranges */
        static u8 prevIo[2][0x70], prevPltt[2][0x400], prevOam[2][0x400];
        static unsigned frames[2];
        int e = engine ? 1 : 0;
        const u8 *io = st->io + (e ? 0x1000 : 0);
        const u8 *pl = st->pltt + (e ? 0x400 : 0);
        const u8 *oa = st->oam + (e ? 0x400 : 0);
        unsigned i, firstIo = 0xFFFF, nIo = 0, firstPl = 0xFFFF, nPl = 0, firstOa = 0xFFFF, nOa = 0;

        for (i = 0; i < 0x70; i++) {
            if (io[i] != prevIo[e][i]) {
                nIo++;
                if (firstIo == 0xFFFF) {
                    firstIo = i;
                }
            }
        }
        for (i = 0; i < 0x400; i++) {
            if (pl[i] != prevPltt[e][i]) {
                nPl++;
                if (firstPl == 0xFFFF) {
                    firstPl = i;
                }
            }
            if (oa[i] != prevOam[e][i]) {
                nOa++;
                if (firstOa == 0xFFFF) {
                    firstOa = i;
                }
            }
        }
        {
            /* (and every frame of engine B's whose registers changed past
             * the BG scrolls (0x10-0x1F), or its palette or OAM: the
             * first 60) */
            static unsigned toldOther;
            unsigned nOther = 0, firstOther = 0xFFFF;

            for (i = 0; i < 0x70; i++) {
                if ((i < 0x10 || i >= 0x20) && io[i] != prevIo[e][i]) {
                    nOther++;
                    if (firstOther == 0xFFFF) {
                        firstOther = i;
                    }
                }
            }
            if ((frames[e]++ % 30u) == 0 ||
                (e == 1 && frames[e] > 1 && (nOther || nPl || nOa) && toldOther++ < 60)) {
                NitroPort_Log("[2ddiff] engine %d: regs %u from %#x (not scrolls %u from %#x), pltt %u from %#x, oam %u "
                              "from %#x",
                              e, nIo, firstIo, nOther, firstOther, nPl, firstPl, nOa, firstOa);
            }
        }
        memcpy(prevIo[e], io, sizeof(prevIo[e]));
        memcpy(prevPltt[e], pl, sizeof(prevPltt[e]));
        memcpy(prevOam[e], oa, sizeof(prevOam[e]));
    }
}

/* EngineSmallSignature's options (its flags): */
#define SIG_NO_OBJS 1u     /* the BGs' palette alone, no OAM */
#define SIG_NO_SCROLL 2u   /* without the BGs' scrolls */
#define SIG_NO_BRIGHT 4u   /* without MASTER_BRIGHT (a split picture: the compositor's) */
#define SIG_NO_OAM 8u      /* without OAM (the sprites' palette still in) */
#define SIG_NO_BLDALPHA 16u   /* without BLDALPHA (sEvaMark's alphas alone) */
#define SIG_NO_MAPS 32u       /* without the taken maps and tiles (BgDirtyLines) */
#define SIG_NO_BGPRIO 64u     /* without the BGs' priorities (BgDirtyLines) */
#define SIG_NO_PLTT 128u      /* without the palettes (BgDirtyLines, ObjPaletteLines) */
#define SIG_NO_BLDY 256u      /* without BLDY (sEvyUnder's and sEvyOver's colours alone) */

/* What an engine's picture is drawn from, in two parts: the small ones
 * (registers, palettes, OAM) and its VRAM (the most part: 864 KB for
 * engine A, read in full to work it out). */
static u32 EngineSmallSignature(int engine, int snapshot, int gpuBg, int gpuObjs, int gpuCircle, unsigned flags,
                                int gpuSign)
{
    int noObjs = (flags & SIG_NO_OBJS) != 0;
    BOOL isA = engine == 0;
    const State2D *st = &sState[isA ? 0 : 1];
    const u8 *ioAll = snapshot ? st->io : NitroPort_IoReg;
    const u8 *io = ioAll + (isA ? 0 : 0x1000);
    u32 regs[0x70 / 4];
    u32 h = 2166136261u;

    /* Not DISP3DCNT's two acknowledge bits (12, 13: the 3D's colour
     * buffer underflow and polygon RAM overflow): the game writes them
     * every frame, alternating, and they change nothing drawn. Counted,
     * engine A's picture was drawn and upscaled again every other frame
     * of the field with nothing on it changed (about 15 times a second, 9
     * ms each on the 3D's core: 2026-10-15). */
    memcpy(regs, io, sizeof(regs));
    if (isA) {
        regs[0x60 / 4] &= ~0x3000u;
    }
    /* (DISPSTAT and VCOUNT: the line being drawn and the interrupts'
     * settings, nothing in the picture. VCOUNT read at a later line once
     * in a while drew engine A whole again, 2026-12-03) */
    regs[0x04 / 4] = 0;
    if (flags & SIG_NO_SCROLL) {
        /* (the BGs' scrolls left out: NitroPort_Render2DSplitIfChanged's
         * check for a change of scroll alone) */
        regs[0x10 / 4] = regs[0x14 / 4] = regs[0x18 / 4] = regs[0x1C / 4] = 0;
    }
    if (flags & SIG_NO_BLDALPHA) {
        regs[0x50 / 4] &= 0x0000FFFFu;   /* (BLDALPHA: 0x52, the word's upper half) */
    }
    if (flags & SIG_NO_BLDY) {
        regs[0x54 / 4] &= 0xFFFF0000u;   /* (BLDY: 0x54, the word's lower half) */
    }
    if (flags & SIG_NO_BGPRIO) {
        regs[0x08 / 4] &= ~0x00030003u;   /* (BG0CNT-BG3CNT's bits 0-1) */
        regs[0x0C / 4] &= ~0x00030003u;
    }
    if (flags & SIG_NO_BRIGHT) {
        /* (MASTER_BRIGHT: not in a split picture, which the compositor
         * fades (NitroRender2DSplit.masterBright, kept up to date without
         * drawing it again). The logo screen's fades and flashes drew it
         * all again every frame they changed it, on the sound's core: 17
         * ms where a frame has 13, a frame missed each time (2026-11-26).) */
        regs[0x6C / 4] &= 0xFFFF0000u;
    }
    /* (a BG the compositor draws itself: its scroll isn't in the picture,
     * which needn't be drawn again as it scrolls) */
    if (isA && gpuBg >= 0) {
        regs[(0x10 + gpuBg * 4) / 4] = 0;
    }
    /* (a band of a BG the compositor draws itself as it scrolls, left out
     * of the picture: its vertical scroll isn't in it) */
    if (isA && gpuSign >= 0) {
        regs[(0x10 + gpuSign * 4) / 4] &= 0xFFFFu;
    }
    /* (a circle fade the compositor draws itself: its windows aren't in
     * the picture) */
    if (isA && gpuCircle) {
        regs[0x40 / 4] = regs[0x44 / 4] = 0;
    }
    if (isA && gpuCircle >= 3 && gpuCircle < 5) {
        regs[0x48 / 4] = 0;   /* (a band of lines: which lines show is in WININ/WINOUT) */
    }
    h = HashWords((const u8 *)regs, 0x70, h);
    h = HashWords(ioAll + 0x240, 0x10, h);              /* VRAMCNT */
    h = (h ^ Rd16(ioAll, 0x304)) * 16777619u;           /* POWCNT1 */
    /* (noObjs: the BGs' palette alone, no OAM: what a picture with no sprite
     * in it is drawn from, NitroPort_Render2DSplitIfChanged's sprites alone) */
    if (!(flags & SIG_NO_PLTT)) {
        h = HashWords((snapshot ? st->pltt : NitroPort_Pltt) + (isA ? 0 : 0x400), noObjs ? 0x200 : 0x400, h);
    }
    if (snapshot && !(flags & SIG_NO_MAPS)) {
        h = (h ^ st->mapHash) * 16777619u;   /* (the maps drawn: the ones taken) */
    }
    if (noObjs || (flags & SIG_NO_OAM)) {
        /* (no OAM) */
    } else if (isA && gpuObjs) {
        /* (the sprites the compositor draws itself: where they are isn't in
         * the picture, which needn't be drawn again as they move; nor which
         * OAM entry shows which of them, so long as the same ones show: the
         * compositor finds each one's picture by what it shows, GpuObjKey,
         * where the game has it in the frame it shows. The rain's drops
         * come and go every step, OAM's entries taken in turn: hashed entry
         * by entry, the upper screen's picture was made again (its sprites
         * alone) and handed over 30 times a second in the rain, ~10 ms each
         * on the geometry's core, 2026-11-05) */
        /* Nor when some of them go: while all that show are of those the
         * last picture left out (sObjKeysMade), it's as that picture had
         * them (each kind of drop isn't shown every step). */
        const u8 *oam = snapshot ? st->oam : NitroPort_Oam;
        u32 keys[128];
        int i, j, n = 0, made = sObjKeysMade.valid;

        for (i = 0; i < 128; i++) {
            u16 a0 = Rd16(oam, (u32)i * 8);

            if ((!(a0 & 0x100) && (a0 & 0x200)) || (a0 >> 14) == 3) {
                continue;   /* (hidden) */
            }
            n = AddObjKey(keys, n, GpuObjKey(oam + (u32)i * 8));
        }
        for (i = 0, j = 0; made && i < n; i++) {
            while (j < sObjKeysMade.n && sObjKeysMade.keys[j] < keys[i]) {
                j++;
            }
            made = j < sObjKeysMade.n && sObjKeysMade.keys[j] == keys[i];
        }
        h = (h ^ (made ? sObjKeysMade.hash : ObjKeysHash(keys, n))) * 16777619u;
    } else {
        h = HashWords((snapshot ? st->oam : NitroPort_Oam) + (isA ? 0 : 0x400), 0x400, h);
    }
    /* (an H-blank effect: each line's registers, but those two bits) */
    if (snapshot ? st->lines : NitroPort_LineRegs.active) {
        const u8(*lines)[NITRO_LINE_REGS] = snapshot ? st->lineRegs : NitroPort_LineRegs.regs[isA ? 0 : 1];
        int y;

        h ^= 0x5A5A5A5Au;
        for (y = 0; y < H; y++) {
            memcpy(regs, lines[y], sizeof(regs));
            if (isA) {
                regs[0x60 / 4] &= ~0x3000u;
            }
            if (isA && gpuCircle) {
                regs[0x40 / 4] = regs[0x44 / 4] = 0;
            }
            if (isA && gpuCircle >= 3 && gpuCircle < 5) {
                regs[0x48 / 4] = 0;
            }
            h = HashWords((const u8 *)regs, 0x70, h);
        }
    }
    return h;
}

static u32 EngineVramSignature(int engine, const u8 *io)
{
    u32 h = 2166136261u;

    if (engine == 0) {
        h = HashWords(NitroPort_BgVram, 0x80000, h);
        h = HashWords(NitroPort_ObjVram, 0x40000, h);
        h = HashWords(NitroPort_LcdcVram + 0x80000, 0x18000, h);   /* E, F, G */
        if (((Rd32(io, 0) >> 16) & 3) == 2) {                       /* VRAM display */
            h = HashWords(NitroPort_LcdcVram + ((Rd32(io, 0) >> 18) & 3) * 0x20000, 0x20000, h);
        }
    } else {
        h = HashWords(NitroPort_DbBgVram, 0x20000, h);
        h = HashWords(NitroPort_DbObjVram, 0x20000, h);
        h = HashWords(NitroPort_LcdcVram + 0x98000, 0xC000, h);    /* H, I */
    }
    return h;
}

/* (ShownVramSignature) An OBJ as a GpuObjKey has it, as far as where its
 * tiles are goes (its shape, size, colours and first tile): FALSE for no
 * shape. */
static BOOL ObjOfKey(u32 key, Obj *obj)
{
    int shape = (int)(key >> 30) & 3;

    if (shape == 3) {
        return FALSE;
    }
    obj->mode = (u8)((key >> 26) & 3);
    obj->bpp8 = (key >> 29) & 1;
    obj->w = sObjSize[shape][(key >> 18) & 3][0];
    obj->h = sObjSize[shape][(key >> 18) & 3][1];
    obj->tile = (u16)(key & 0x3FF);
    return TRUE;
}

/* (ShownVramSignature) An engine's OBJ VRAM, all of it, against a copy of
 * it as the last check found it: a number that changes when it does (the
 * same VRAM, the same number). Each 32 bytes' hash, kept, was read
 * through each check: half of the logo screen's whole check, 0.47 M
 * instructions of 1.5 M, on the core it shares with the sound (2026-11-26);
 * a compare is about a sixth of that. Each part compared when it changed,
 * to tell which did. When some changed and none of those the sprites shown use (mark:
 * a bit a part) did, the tiles alone would have missed it: counted
 * (NitroPort_Render2DObjTilesUnseen); in a battle, when that's so a few
 * checks running (not the sprites loaded as it starts: tiles written
 * again and again, as a bar's are), in the log, with where the sprites
 * shown have their tiles (keys, n), the first few times. */
static u32 sObjShadow[2][0x40000 / 4];
/* (NitroPort_Render2DFast) The parts found changed in this check (a bit
 * each: SplitIfChanged clears them as it starts), for the lines of the
 * sprites that show them: ObjVramChangedLines */
static u32 sObjChangedBits[2][0x40000 / 32 / 32];
static int sObjChangedAny[2];
static u32 sObjShadowGen[2] = {0x2545F491u, 0x6C8E9CF5u};
static int sObjShadowValid[2], sObjTilesUnseenRun[2];
static volatile unsigned sObjTilesUnseen[2];
static volatile int sObjTilesUnseenTold;
#define OBJ_TILES_UNSEEN_TOLD 6
#define OBJ_TILES_UNSEEN_RUN 4

static u32 ObjVramParts(int e, const u8 *objVram, u32 units, u32 objMask, const u32 *mark, u32 dispcnt,
                        const u32 *keys, int n)
{
    u32 *kept = sObjShadow[e], u, first[8];
    int valid = sObjShadowValid[e], shownChanged = 0, otherChanged = 0, nFirst = 0;
    const u32 *now = (const u32 *)(const void *)objVram;
    u32 words = units * 8u, at = 0;

    if (NitroPort_Render2DFast) {
        /* Only the parts the sprites shown use (mark), against the copy:
         * the picture is drawn from those alone. A part not compared now
         * is one no sprite shows; when one shows it again, its OAM entry
         * changed too (the small signature: drawn anyway), and the copy of
         * it, older, at worst differs: drawn once more. All 256 KB read
         * against the copy each check, 512 KB of memory, was most of
         * engine A's check on an Old 3DS: ~4.8 ms of 5.5 each time (no L2,
         * ~80 cycles a line; the console's [2dbench], 2026-12-14). */
        int changed = !valid;
        u32 w;

        for (w = 0; w < units / 32u; w++) {
            u32 bits = mark[w];

            while (bits) {
                u32 part = w * 32u + (u32)__builtin_ctz(bits);
                const u32 *a = now + part * 8u;
                u32 *b = kept + part * 8u;

                bits &= bits - 1u;
                if (((a[0] ^ b[0]) | (a[1] ^ b[1]) | (a[2] ^ b[2]) | (a[3] ^ b[3]) | (a[4] ^ b[4]) |
                     (a[5] ^ b[5]) | (a[6] ^ b[6]) | (a[7] ^ b[7])) != 0) {
                    memcpy(b, a, 32);
                    changed = 1;
                    sObjChangedBits[e][part >> 5] |= 1u << (part & 31u);
                    sObjChangedAny[e] = 1;
                }
            }
        }
        sObjShadowValid[e] = 1;
        if (changed) {
            sObjShadowGen[e] = sObjShadowGen[e] * 16777619u + 0x9E3779B9u;
        }
        return sObjShadowGen[e];
    }
    /* (the same as the copy, the usual: a word compare, eight at a time,
     * stopping at the first that differs) */
    if (valid) {
        while (at < words) {
            const u32 *a = now + at, *b = kept + at;

            if (((a[0] ^ b[0]) | (a[1] ^ b[1]) | (a[2] ^ b[2]) | (a[3] ^ b[3]) | (a[4] ^ b[4]) | (a[5] ^ b[5]) |
                 (a[6] ^ b[6]) | (a[7] ^ b[7])) != 0) {
                break;
            }
            at += 8;
        }
        if (at == words) {
            return sObjShadowGen[e];
        }
    }
    /* (changed: from its first part that did, each part compared, noted
     * and copied) */
    for (u = at / 8u; u < units; u++) {
        u32 *b = kept + u * 8u;
        const u32 *a = now + u * 8u;

        if (memcmp(a, b, 32) == 0) {
            continue;
        }
        if (valid) {
            if (mark[u >> 5] & (1u << (u & 31))) {
                shownChanged++;
            } else {
                if (nFirst < 8) {
                    first[nFirst++] = u;
                }
                otherChanged++;
            }
        }
        memcpy(b, a, 32);
    }
    sObjShadowValid[e] = 1;
    sObjShadowGen[e] = sObjShadowGen[e] * 16777619u + 0x9E3779B9u;
    if (!otherChanged || shownChanged) {
        if (otherChanged || shownChanged) {
            sObjTilesUnseenRun[e] = 0;
        }
    } else {
        __atomic_fetch_add(&sObjTilesUnseen[e], 1u, __ATOMIC_RELAXED);
        if (++sObjTilesUnseenRun[e] == OBJ_TILES_UNSEEN_RUN &&
            __atomic_load_n(&sObjTilesUnseenTold, __ATOMIC_RELAXED) < OBJ_TILES_UNSEEN_TOLD &&
            NitroPort_OverlayLoadedNamed("battle") &&
            __atomic_fetch_add(&sObjTilesUnseenTold, 1, __ATOMIC_RELAXED) < OBJ_TILES_UNSEEN_TOLD) {
            char line[600];
            size_t len;
            int j;

            len = (size_t)snprintf(line, sizeof(line),
                                   "[2d] engine %c's OBJ VRAM changed only where no sprite shown has its tiles, %d "
                                   "checks running; this time %d parts of 32 bytes, at",
                                   e ? 'B' : 'A', OBJ_TILES_UNSEEN_RUN, otherChanged);
            for (j = 0; j < nFirst && len < sizeof(line); j++) {
                len += (size_t)snprintf(line + len, sizeof(line) - len, " %05x", (unsigned)(first[j] * 32u));
            }
            if (len < sizeof(line)) {
                len += (size_t)snprintf(line + len, sizeof(line) - len,
                                        "; DISPCNT %08x; %d sprites shown (key: first byte + bytes):",
                                        (unsigned)dispcnt, n);
            }
            for (j = 0; j < n && j < 20 && len < sizeof(line); j++) {
                Obj obj;

                if (ObjOfKey(keys[j], &obj)) {
                    len += (size_t)snprintf(line + len, sizeof(line) - len, " %08x: %05x+%d", (unsigned)keys[j],
                                            (unsigned)(ObjCharAddr(&obj, dispcnt, 0, 0) & objMask),
                                            obj.w * obj.h / (obj.bpp8 ? 1 : 2));
                }
            }
            NitroPort_Log("%s", line);
        }
    }
    return sObjShadowGen[e];
}

unsigned NitroPort_Render2DObjTilesUnseen(int engine)
{
    return __atomic_exchange_n(&sObjTilesUnseen[engine ? 1 : 0], 0u, __ATOMIC_ACQ_REL);
}

/* What of an engine's VRAM its picture can show, hashed: each BG it shows
 * (its whole map, the tiles the map uses and their palettes: BgKeyT's quick
 * hash; where they are is in the registers, EngineSmallSignature), the
 * OBJs' VRAM and their extended palettes while an OBJ is shown, and the
 * VRAM display's bank. Not the rest: all of it (EngineVramSignature, 864
 * KB for engine A) read each frame nothing changed took engine A's drawer
 * about 15 ms of every 33 on the 3D's core, half of it, and the 3D's own
 * VRAM was in it, its textures' palettes (bank E in the field): a 3D
 * change drew the 2D again, and in-between frames were left out waiting
 * for it (2026-10-30). All of it still with an H-blank effect (registers
 * that change line by line) or a bitmap BG. cheapOnly: only if that's a
 * BG's map and tiles, no more (no OBJ shown, no bitmap, no H-blank effect,
 * no VRAM display); whether it was worked out (into *out). objTilesOnly:
 * the compositor draws engine A's sprites (NitroRender2DSplit.gpuObjs):
 * of the OBJs' VRAM, only the tiles the sprites shown use. */
static int ShownVramSignatureT(int engine, int snapshot, int cheapOnly, int linesOnlyWindows, int noObjs,
                               int objTilesOnly, u32 *out);
/* (the display thread's alone: the BGs left out of ShownVramSignatureT,
 * EngineObjVramSignature) */
static int sVramNoBgs;
/* (the BGs' part of ShownVramSignatureT kept and worked out, each engine:
 * the [2dsplit] line) */
unsigned NitroPort_Render2DBgsKept[2], NitroPort_Render2DBgsHashed[2];
/* (a diagnosis: engine A's VRAM checks' time this frame, the [slow] lines;
 * main_3ds.c clears it each frame) */
uint64_t NitroPort_Render2DVramFrame;
/* (and by part: an H-blank effect's or a VRAM display's whole hash, the
 * BGs' keys, the OBJs', a bitmap's; main_3ds.c's [slow] lines clear it) */
uint64_t NitroPort_Render2DVramPart[4];
#define VRAM_PART_START(k) uint64_t vpT##k = engine == 0 ? ClockNow() : 0
#define VRAM_PART_END(k)                                                    \
    do {                                                                    \
        if (engine == 0) {                                                  \
            NitroPort_Render2DVramPart[k] += ClockNow() - vpT##k;           \
        }                                                                   \
    } while (0)
static int ShownVramSignature(int engine, int snapshot, int cheapOnly, int linesOnlyWindows, int noObjs,
                              int objTilesOnly, u32 *out)
{
    uint64_t t0 = engine == 0 ? ClockNow() : 0;
    int r = ShownVramSignatureT(engine, snapshot, cheapOnly, linesOnlyWindows, noObjs, objTilesOnly, out);

    if (engine == 0) {
        NitroPort_Render2DVramFrame += ClockNow() - t0;
    }
    return r;
}

static int ShownVramSignatureT(int engine, int snapshot, int cheapOnly, int linesOnlyWindows, int noObjs,
                               int objTilesOnly, u32 *out)
{
    static Engine engines[2];   /* (an engine's: one drawer each) */
    Engine *e = &engines[engine ? 1 : 0];
    const State2D *st = &sState[engine ? 1 : 0];
    const u8 *ioAll = snapshot ? st->io : NitroPort_IoReg;
    const u8 *io = ioAll + (engine ? 0x1000 : 0);
    const u8 *oam = (snapshot ? st->oam : NitroPort_Oam) + (engine ? 0x400 : 0);
    u32 dispcnt = Rd32(io, 0);
    u64 h = KEY_START;
    int bg, i, bitmap = 0, objs;

    /* (an H-blank effect: all of it, unless its lines differ in the windows
     * alone, a circle or band of lines the compositor draws: each line
     * shows the BGs as the frame's registers have them. Hashed all through
     * every frame of the building exit's band, 15 ms on the 3D's core, the
     * game's steps held for it: 24 a second for 2 seconds, a log of
     * 2026-10-31) */
    if ((snapshot ? st->lines : NitroPort_LineRegs.active) && !linesOnlyWindows) {
        if (cheapOnly) {
            return 0;
        }
        {
            VRAM_PART_START(0);
            *out = EngineVramSignature(engine, io);
            VRAM_PART_END(0);
        }
        return 1;
    }
    switch ((dispcnt >> 16) & 3) {
    case 1:
        break;
    case 2:   /* VRAM display (engine A): a bank, nothing else */
        if (cheapOnly) {
            return 0;
        }
        *out = engine == 0 ? HashWords(NitroPort_LcdcVram + ((dispcnt >> 18) & 3) * 0x20000, 0x20000, 2166136261u)
                           : 1u;
        return 1;
    default:  /* off (white), or main memory display (not drawn) */
        *out = 1u;
        return 1;
    }
    e->isA = engine == 0;
    e->ioAll = ioAll;
    e->io = io;
    e->bgPltt = (snapshot ? st->pltt : NitroPort_Pltt) + (e->isA ? 0 : 0x400);
    e->bgVram = snapshot ? (e->isA ? sMapShadowA : sMapShadowB) : e->isA ? NitroPort_BgVram : NitroPort_DbBgVram;
    e->mapVram = e->bgVram;
    e->bgMask = e->isA ? 0x7FFFF : 0x1FFFF;
    FindExtPalettes(e);
    VRAM_PART_START(1);
    {
        /* (the BGs' part kept while nothing it reads changed: from a taken
         * state, BgKeyT reads the maps and their tiles in the take's shadow,
         * which counts each take that changed it (sTakeGen, with
         * NitroPort_Render2DFast); the same registers, BG palette and count:
         * the same part. Not with extended palettes (VRAM the take doesn't
         * copy). Each map's entries hashed again every frame were ~0.35 ms
         * of engine A's ~0.8 ms check, on the game's core, 2026-12-29) */
        static struct {
            int valid, bitmap;
            u32 gen, dispcnt;
            u8 bgcnt[8];
            u8 pltt[0x200];
            u64 h;
        } kept[2];
        int ei = engine ? 1 : 0;
        int keep = snapshot && NitroPort_Render2DFast && !sVramNoBgs && !(dispcnt & 0x40000000u);
        u32 gen = __atomic_load_n(&sTakeGen[ei], __ATOMIC_ACQUIRE);

        if (!NitroPort_Render2DFast) {
            kept[ei].valid = 0;   /* (the take not counting: what was kept is no longer known) */
        }
        if (keep && kept[ei].valid && kept[ei].gen == gen && kept[ei].dispcnt == dispcnt &&
            memcmp(kept[ei].bgcnt, io + 8, sizeof(kept[ei].bgcnt)) == 0 &&
            memcmp(kept[ei].pltt, e->bgPltt, sizeof(kept[ei].pltt)) == 0) {
            h = kept[ei].h;
            bitmap = kept[ei].bitmap;
            NitroPort_Render2DBgsKept[ei]++;
        } else {
            for (bg = 0; bg < 4; bg++) {
                u16 bgcnt = Rd16(io, 8 + bg * 2);
                int kind;

                if (!(dispcnt & (0x100u << bg))) {
                    continue;
                }
                kind = BgKind(e, bg, dispcnt);
                if (sVramNoBgs && kind != BG_3D && kind != BG_NONE) {
                    continue;   /* (the BGs left out: BgDirtyLines has them) */
                }
                if (kind == BG_TEXT || kind == BG_AFFINE || (kind == BG_EXTENDED && !(bgcnt & 0x80))) {
                    u64 key = BgKeyT(e, bg, kind, bgcnt, dispcnt, 1);

                    h = QuickAdd(QuickAdd(h, (u32)bg), (u32)key);
                    h = QuickAdd(h, (u32)(key >> 32));
                } else if (kind != BG_3D && kind != BG_NONE) {
                    bitmap = 1;
                }
            }
            if (keep) {
                kept[ei].valid = 1;
                kept[ei].gen = gen;
                kept[ei].dispcnt = dispcnt;
                memcpy(kept[ei].bgcnt, io + 8, sizeof(kept[ei].bgcnt));
                memcpy(kept[ei].pltt, e->bgPltt, sizeof(kept[ei].pltt));
                kept[ei].h = h;
                kept[ei].bitmap = bitmap;
            }
            NitroPort_Render2DBgsHashed[ei]++;
        }
    }
    VRAM_PART_END(1);
    for (i = 0; i < 128 && (dispcnt & 0x9000u); i++) {   /* (the OBJs, or the OBJ window) */
        u16 a0 = Rd16(oam, (u32)i * 8u);

        if ((a0 & 0x300) == 0x200) {
            continue;   /* (disabled) */
        }
        if (!sEngineTall[engine ? 1 : 0] && (a0 >> 14) != 3) {
            /* (below the screen, all its lines: where the game leaves the
             * OAM entries it doesn't use, y 192. With none shown the OBJ
             * VRAM, 256 KB for engine A, was compared each check: in a
             * fade at a map's entry, every frame, 3-5 ms of it with the
             * game writing the VRAM, 2026-12-03) */
            int h = sObjSize[a0 >> 14][Rd16(oam, (u32)i * 8u + 2u) >> 14][1], y = a0 & 0xFF;

            if ((a0 & 0x100) && (a0 & 0x200)) {
                h *= 2;   /* (an affine one's double size) */
            }
            if (y >= H && y + h <= 256) {
                continue;
            }
        }
        break;   /* (one shown) */
    }
    objs = (dispcnt & 0x9000u) && i < 128 && !noObjs;   /* (noObjs: a picture without them) */
    /* (the OBJs' VRAM. With the sprites drawn by the compositor (the
     * rain's drops: objTilesOnly), the tiles the OBJs shown use, each
     * once, where they are and what's in them; all of it with a bitmap
     * OBJ. All of it, 256 KB for engine A, hashed while any OBJ showed, was
     * most of the check's time in the field with the rain's drops: 1.8 ms
     * each time, 0.3 without them, and up to 60 times a second at 4x speed,
     * on the geometry's core above it (a log of 2026-11-05). While all the
     * sprites shown are of those engine A's last picture left out
     * (sObjKeysMade, as EngineSmallSignature has it), the tiles of all of
     * those: the rain's drops come and go, each kind not shown every step,
     * and the tiles shown with them; quick, it's noted as the picture's
     * drawn, as the BGs' are: not drawn again the next time to be sure.
     * Otherwise all of it, as before that (not worked out with a change to
     * the rest: the picture's drawn again the next time, to be sure): with
     * the tiles alone everywhere, a battle's HP and EXP bars (their tiles
     * written every frame as they move) moved in jumps on the 3DS, a few
     * times a second (a video of 2026-11-05), the text printed just after
     * them smoothly) */
    VRAM_PART_START(2);
    if (objs) {
        const u8 *objVram = e->isA ? NitroPort_ObjVram : NitroPort_DbObjVram;
        u32 objMask = e->isA ? 0x3FFFFu : 0x1FFFFu, units = (objMask + 1u) / 32u, u;
        static u32 used[2][0x40000 / 32 / 32], shownKeys[2][128];
        u32 *mark = used[engine ? 1 : 0], *keys = shownKeys[engine ? 1 : 0];
        const u32 *from;
        int n = 0, k, bitmapObj = 0;

        for (i = 0; i < 128; i++) {
            u16 a0 = Rd16(oam, (u32)i * 8u);

            if ((!(a0 & 0x100) && (a0 & 0x200)) || (a0 >> 14) == 3) {
                continue;   /* (hidden, as ReadObj has it) */
            }
            if (((a0 >> 10) & 3) == 3) {
                bitmapObj = 1;   /* (a bitmap OBJ: all of it) */
                break;
            }
            n = AddObjKey(keys, n, GpuObjKey(oam + (u32)i * 8u));
        }
        from = keys;
        if (!bitmapObj && e->isA && sObjKeysMade.valid) {
            int j = 0, made = 1;

            for (k = 0; made && k < n; k++) {
                while (j < sObjKeysMade.n && sObjKeysMade.keys[j] < keys[k]) {
                    j++;
                }
                made = j < sObjKeysMade.n && sObjKeysMade.keys[j] == keys[k];
            }
            if (made) {
                from = sObjKeysMade.keys;
                n = sObjKeysMade.n;
            }
        }
        if (bitmapObj) {
            if (cheapOnly) {
                return 0;
            }
            h = QuickAdd(h, HashWords(objVram, objMask + 1u, 2166136261u));
        } else {
            u32 t = 2166136261u;

            if (cheapOnly && !objTilesOnly && !NitroPort_Render2DFast) {
                return 0;   /* (all of it: not with a change to the rest, as before) */
            }
            /* (with NitroPort_Render2DFast the parts shown alone, quick:
             * noted with the picture, so the next one can be drawn on the
             * changed sprites' lines. Without it, after any picture drawn
             * whole the town's snow, never still, drew whole every time,
             * 2026-12-14) */
            memset(mark, 0, units / 8u);
            for (k = 0; k < n; k++) {
                /* (a key's tiles: its shape, size, colours and first tile,
                 * GpuObjKey's attribute bits) */
                int tx, ty;
                Obj obj;

                if (!ObjOfKey(from[k], &obj)) {
                    continue;
                }
                for (ty = 0; ty < obj.h; ty += 8) {
                    for (tx = 0; tx < obj.w; tx += 8) {
                        u = (ObjCharAddr(&obj, dispcnt, tx, ty) & objMask) >> 5;
                        mark[u >> 5] |= 1u << (u & 31);
                        if (obj.bpp8 && u + 1 < units) {
                            mark[(u + 1) >> 5] |= 1u << ((u + 1) & 31);
                        }
                    }
                }
            }
            if (objTilesOnly) {
                for (u = 0; u < units; u += 32) {
                    u32 bits = mark[u >> 5];

                    while (bits) {
                        u32 c = u + (u32)__builtin_ctz(bits);

                        bits &= bits - 1u;
                        t = (t ^ c) * 16777619u;
                        t = HashWords(objVram + c * 32u, 32, t);
                    }
                }
            } else {
                t = ObjVramParts(engine ? 1 : 0, objVram, units, objMask, mark, dispcnt, from, n);
            }
            h = QuickAdd(h, t);
        }
        if ((dispcnt & 0x80000000u) && e->objExt != NULL) {
            h = QuickAdd(h, HashWords(e->objExt, 0x2000, 2166136261u));
        }
    }
    VRAM_PART_END(2);
    if (cheapOnly && bitmap) {
        return 0;
    }
    if (bitmap) {
        VRAM_PART_START(3);
        h = QuickAdd(h, HashWords(e->bgVram, e->bgMask + 1u, 2166136261u));
        VRAM_PART_END(3);
    }
    *out = (u32)h ^ (u32)(h >> 32);
    return 1;
}

static u32 EngineShownVramSignature(int engine, int snapshot, int linesOnlyWindows, int objTilesOnly)
{
    u32 h = 0;

    (void)ShownVramSignature(engine, snapshot, 0, linesOnlyWindows, 0, objTilesOnly, &h);
    return h;
}

/* (the sprites' VRAM alone, and the bitmaps': EngineShownVramSignature
 * without the BGs' maps and tiles, which BgDirtyLines compares) */
static u32 EngineObjVramSignature(int engine, int snapshot)
{
    u32 h = 0;

    sVramNoBgs = 1;
    (void)ShownVramSignature(engine, snapshot, 0, 0, 0, 0, &h);
    sVramNoBgs = 0;
    return h;
}

/* The lines of a taken picture (snapshot) whose BG maps or tiles changed
 * since the blocks in `dirty` were taken: each text BG's map entry seen on
 * a line, and the tile it shows (scrolls as they were). A BG whose
 * priority changed (was: the registers drawn last), all the lines it shows
 * anything on: the game's double-buffered panels swap two BGs' priorities
 * each frame they draw (BG2 and BG3, 0 and 1: 2026-12-03). 0 with a BG it
 * can't follow (affine, a bitmap, mosaic, its other settings changed):
 * drawn whole then. */
static int BgDirtyLines(int engine, const u8 *io, const u8 *was, const u32 *dirty, const u8 *plttWas,
                        const u8 *plttNow, u8 *lines, int xFrom, int xTo)
{
    const u8 *shadow = engine ? sMapShadowB : sMapShadowA;
    /* (the BG palette's 16-colour banks with a colour changed, colour 0 of
     * each, which a 16-colour tile doesn't show, left out; any colour) */
    u32 banks = 0, anyColour = 0;
    int k;

    memset(lines, 0, H);
    for (k = 0; k < 256; k++) {
        if (Rd16(plttWas, (u32)k * 2u) != Rd16(plttNow, (u32)k * 2u)) {
            if (k == 0) {
                memset(lines, 1, H);   /* (the backdrop: every line) */
                return 1;
            }
            anyColour = 1;
            if (k & 15) {
                banks |= 1u << (k >> 4);
            }
        }
    }
    if (anyColour && (Rd32(io, 0) & 0x40000000u)) {
        return 0;   /* (the extended palettes: drawn whole) */
    }
    Engine e;
    u32 dispcnt = Rd32(io, 0);
    u32 mask = engine ? 0x1FFFFu : 0x7FFFFu;
    int bg;

    memset(&e, 0, sizeof(e));
    e.isA = engine == 0;
    for (bg = 0; bg < 4; bg++) {
        u16 bgcnt = Rd16(io, 8 + (u32)bg * 2);
        int kind, ty, row, c0, c1;
        u32 sz, mapW, mapH, blocksX, mapBase, charBase, tileBytes, hofs, vofs;

        if (!(dispcnt & (0x100u << bg))) {
            continue;
        }
        kind = BgKind(&e, bg, dispcnt);
        if (kind == BG_3D || kind == BG_NONE) {
            continue;
        }
        if (kind != BG_TEXT || (bgcnt & 0x40) || ((bgcnt ^ Rd16(was, 8 + (u32)bg * 2)) & ~3u)) {
            return 0;
        }
        if (anyColour && (bgcnt & 0x80)) {
            return 0;   /* (256 colours: which lines use a colour isn't in the map) */
        }
        sz = bgcnt >> 14;
        mapW = 256u << (sz & 1);
        mapH = 256u << (sz >> 1);
        blocksX = (sz & 1) ? 2u : 1u;
        mapBase = ScreenBase(&e, bgcnt, dispcnt);
        charBase = CharBase(&e, bgcnt, dispcnt);
        tileBytes = (bgcnt & 0x80) ? 64u : 32u;
        hofs = Rd16(io, 0x10 + (u32)bg * 4) & 0x1FFu;
        vofs = Rd16(io, 0x12 + (u32)bg * 4) & 0x1FFu;
        /* (the map's rows of tiles on the screen: 25, or 24 lined up) */
        for (row = 0; row <= H / 8; row++) {
            int y0 = row * 8 - (int)(vofs & 7u), y, col, changed = 0;

            if (y0 >= H) {
                break;
            }
            ty = (int)((((vofs >> 3) + (u32)row) & (mapH / 8u - 1u)));
            /* (the columns of tiles from DS x xFrom to xTo - 1: a wider
             * canvas's, and the DS's own, where its moved windows come
             * from) */
            c0 = ((int)hofs + xFrom) >> 3;
            c1 = ((int)hofs + xTo - 1) >> 3;
            for (col = c0; col <= c1 && !changed; col++) {
                u32 tx = (u32)col & (mapW / 8u - 1u);
                u32 at = (mapBase + ((tx >> 5) + ((u32)ty >> 5) * blocksX) * 0x800u +
                          ((((u32)ty & 31u) * 32u + (tx & 31u)) * 2u)) & mask;
                u32 b = at >> 5, tile, t0, t1;

                if (dirty[b >> 5] & (1u << (b & 31u))) {
                    changed = 1;
                    break;
                }
                tile = Rd16(shadow, at) & 0x3FFu;
                if (banks & (1u << (Rd16(shadow, at) >> 12))) {
                    changed = 1;   /* (its palette bank changed) */
                    break;
                }
                if ((bgcnt ^ Rd16(was, 8 + (u32)bg * 2)) & 3u) {
                    /* (its priority changed: a line it shows anything on) */
                    u32 k, from = (charBase + tile * tileBytes) & mask;

                    for (k = 0; k < tileBytes && !changed; k++) {
                        changed = shadow[(from + k) & mask] != 0;
                    }
                    if (changed) {
                        break;
                    }
                }
                t0 = ((charBase + tile * tileBytes) & mask) >> 5;
                t1 = ((charBase + tile * tileBytes + tileBytes - 1u) & mask) >> 5;
                if ((dirty[t0 >> 5] & (1u << (t0 & 31u))) || (dirty[t1 >> 5] & (1u << (t1 & 31u)))) {
                    changed = 1;
                }
            }
            if (changed) {
                for (y = y0 < 0 ? 0 : y0; y < y0 + 8 && y < H; y++) {
                    lines[y] = 1;
                }
            }
        }
    }
    return 1;
}

/* (engine A's sprites' lines' check) Each line's priority of a text BG
 * opaque all across it (every pixel of each tile it shows there not 0), in
 * front of the sprites behind it, now and in the picture drawn last (was:
 * its registers; BgDirtyLines marks the lines whose maps or tiles changed),
 * in cover (4: none). The sprites behind it don't show there: the season's
 * screen (Winter, its BG3 black all over) over a weather's flakes, still
 * falling behind it, drew all of it again each frame, ~15 ms each on the
 * Old 3DS, 2026-12-30. 0 if none can: no windows, the normal display; no
 * alpha blend with the sprites under such a BG. */
static int ObjCoverLines(const u8 *io, const u8 *was, int xFrom, int xTo, u8 *cover)
{
    const u8 *shadow = sMapShadowA;
    const u32 mask = 0x7FFFFu;
    u32 dispcnt = Rd32(io, 0), dispWas = Rd32(was, 0);
    u16 bldcnt = Rd16(io, 0x50), bldWas = Rd16(was, 0x50);
    static u8 memo[1024];
    Engine e;
    int bg, any = 0;

    memset(cover, 4, H);
    if (((dispcnt | dispWas) & 0xE080u) || ((dispcnt >> 16) & 3) != 1 || ((dispWas >> 16) & 3) != 1) {
        return 0;
    }
    memset(&e, 0, sizeof(e));
    e.isA = 1;
    for (bg = 0; bg < 4; bg++) {
        u16 bgcnt = Rd16(io, 8 + (u32)bg * 2);
        int prio = bgcnt & 3, row;
        u32 sz, mapW, mapH, blocksX, mapBase, charBase, tileBytes, hofs, vofs;

        if (!(dispcnt & dispWas & (0x100u << bg)) || BgKind(&e, bg, dispcnt) != BG_TEXT ||
            BgKind(&e, bg, dispWas) != BG_TEXT || bgcnt != Rd16(was, 8 + (u32)bg * 2) || (bgcnt & 0x40)) {
            continue;
        }
        if ((((bldcnt >> 6) & 3) == 1 && (bldcnt & (1u << bg)) && (bldcnt & 0x1000)) ||
            (((bldWas >> 6) & 3) == 1 && (bldWas & (1u << bg)) && (bldWas & 0x1000))) {
            continue;   /* (blended with what's under it: a sprite there shows) */
        }
        sz = bgcnt >> 14;
        mapW = 256u << (sz & 1);
        mapH = 256u << (sz >> 1);
        blocksX = (sz & 1) ? 2u : 1u;
        mapBase = ScreenBase(&e, bgcnt, dispcnt);
        charBase = CharBase(&e, bgcnt, dispcnt);
        tileBytes = (bgcnt & 0x80) ? 64u : 32u;
        hofs = Rd16(io, 0x10 + (u32)bg * 4) & 0x1FFu;
        vofs = Rd16(io, 0x12 + (u32)bg * 4) & 0x1FFu;
        memset(memo, 0, sizeof(memo));   /* (each tile's: 1 opaque, 2 not) */
        for (row = 0; row <= H / 8; row++) {
            int y0 = row * 8 - (int)(vofs & 7u), y, col, c0, c1, opaque = 1;
            u32 ty;

            if (y0 >= H) {
                break;
            }
            ty = ((vofs >> 3) + (u32)row) & (mapH / 8u - 1u);
            c0 = ((int)hofs + xFrom) >> 3;
            c1 = ((int)hofs + xTo - 1) >> 3;
            for (col = c0; col <= c1 && opaque; col++) {
                u32 tx = (u32)col & (mapW / 8u - 1u);
                u32 at = (mapBase + ((tx >> 5) + (ty >> 5) * blocksX) * 0x800u + (((ty & 31u) * 32u + (tx & 31u)) * 2u)) &
                         mask;
                u32 tile = Rd16(shadow, at) & 0x3FFu, k, from;

                if (memo[tile] == 0) {
                    /* (a word at a time: one of its pixels 0, a nibble or a
                     * byte of it 0) */
                    u32 lo = tileBytes == 64u ? 0x01010101u : 0x11111111u, hi = lo << (tileBytes == 64u ? 7 : 3);

                    from = (charBase + tile * tileBytes) & mask & ~3u;
                    memo[tile] = 1;
                    for (k = 0; k < tileBytes; k += 4) {
                        u32 w = Rd32(shadow, (from + k) & mask);

                        if ((w - lo) & ~w & hi) {
                            memo[tile] = 2;
                            break;
                        }
                    }
                }
                opaque = memo[tile] == 1;
            }
            if (!opaque) {
                continue;
            }
            for (y = y0 < 0 ? 0 : y0; y < y0 + 8 && y < H; y++) {
                if (prio < cover[y]) {
                    cover[y] = (u8)prio;
                    any = 1;
                }
            }
        }
    }
    return any;
}

/* (each engine's pictures drawn again by Render2D*IfChanged, and why:
 * NitroPort_Render2DChangeStats) */
static volatile unsigned sChangedSmall[2], sChangedVram[2];
/* (and where NitroPort_Render2DSplitIfChanged's time goes, with a clock:
 * NitroPort_Render2DSetClock, NitroPort_Render2DTimes) */
static uint64_t (*sClock)(void);
static uint64_t sCheckTicks[2], sDrawTicks[2], sObjTicks[2];

void NitroPort_Render2DSetClock(uint64_t (*clock)(void))
{
    sClock = clock;
}

void NitroPort_Render2DTimes(int engine, uint64_t *checking, uint64_t *drawing, uint64_t *sprites)
{
    int e = engine ? 1 : 0;

    *checking = __atomic_exchange_n(&sCheckTicks[e], 0u, __ATOMIC_ACQ_REL);
    *drawing = __atomic_exchange_n(&sDrawTicks[e], 0u, __ATOMIC_ACQ_REL);
    *sprites = __atomic_exchange_n(&sObjTicks[e], 0u, __ATOMIC_ACQ_REL);
}

static uint64_t ClockNow(void)
{
    return sClock ? sClock() : 0;
}

/* Drawn by NitroPort_Render2DSplitIfChanged, timed. */
static void RenderTimed(int engine, u16 *out, NitroRender2DSplit *split)
{
    uint64_t start = ClockNow();

    Render(engine, out, split);
    __atomic_fetch_add(&sDrawTicks[engine ? 1 : 0], ClockNow() - start, __ATOMIC_RELAXED);
}

void NitroPort_Render2DChangeStats(int engine, unsigned *registers, unsigned *vram)
{
    int e = engine ? 1 : 0;

    *registers = __atomic_exchange_n(&sChangedSmall[e], 0u, __ATOMIC_ACQ_REL);
    *vram = __atomic_exchange_n(&sChangedVram[e], 0u, __ATOMIC_ACQ_REL);
}

static u32 EngineSignature(int engine)
{
    return (EngineSmallSignature(engine, 0, -1, 0, 0, 0, -1) * 31u) ^ EngineShownVramSignature(engine, 0, 0, 0);
}

/* (NitroPort_Render2DSplitIfChanged) What its picture is drawn from but
 * the VRAM, hashed; noObjs: but the sprites (OAM, their palette) too. */
static u32 SmallSignatureOf(int e, const NitroRender2DSplit *split, int gpuBg, int gpuObjs, int gpuCircle, u8 rowsShown,
                            unsigned flags, int gpuSign, int signMasked)
{
    u32 small = EngineSmallSignature(e, split->snapshot, gpuBg, gpuObjs, gpuCircle, flags | SIG_NO_BRIGHT, signMasked);
    small = (small ^ (u32)(gpuBg + 1) ^ ((u32)split->gpuBgs << 4) ^ ((u32)gpuObjs << 8) ^ ((u32)gpuCircle << 9) ^
             ((u32)rowsShown << 12)) *
            16777619u;
    small = (small ^ (u32)(gpuSign + 1) ^ ((u32)(signMasked + 1) << 3) ^ ((u32)split->gpuSigns << 6)) * 16777619u;

    /* the canvas, and where the windows are */
    small = (small ^ (u32)split->width ^ ((u32)split->origin << 9) ^
             ((u32)split->anchorWindows << 18) ^ ((u32)(split->windowsToEdge != 0) << 19) ^ ((u32)split->clip[0] << 20) ^
             ((u32)split->clip[1] << 21) ^ ((u32)split->clip[2] << 22) ^
             ((u32)split->clip[3] << 23)) * 16777619u;
    small = (small ^ (u32)split->height ^ ((u32)split->top << 12)) * 16777619u;   /* (a tall picture) */
    {
        /* (a circle fade's windows) */
        const WindowCircle *c = split->snapshot ? sState[e].circles : sCircles[e];
        int w;

        for (w = 0; w < 2; w++) {
            if (gpuCircle == w + 1) {
                small = (small ^ (u32)(c[w].on != 0)) * 16777619u;   /* (where it is and how big: not in the picture) */
                continue;
            }
            small = (small ^ (u32)(c[w].on ? 1 + c[w].cx * 7 + c[w].cy * 131 + c[w].r * 4099 : 0)) * 16777619u;
        }
    }
    small = (small ^ (u32)__atomic_load_n(&sSmoothObjs[e], __ATOMIC_ACQUIRE)) * 16777619u;
    if (split->gpuSpans) {
        small = (small ^ 0x5350414Eu) * 16777619u;   /* (the windows perhaps left out: over without them) */
    }
    if (split->width > W) {
        /* (the windows decide the edges' look, and where the anchored ones
         * are; hand-drawn pictures loaded again) */
        small = (small ^ (split->snapshot ? sState[e].winSerial : NitroPort_WideWindowsSerial())) * 16777619u;
        small = (small ^ NitroPort_WideArtSerial()) * 16777619u;
    }
    return small;
}

/* The sprites alone changed. Engine A's sprites drawn by the compositor
 * (NitroRender2DSplit.gpuObjs) aren't in the picture: when nothing else it
 * is drawn from changed since the last one (sPicture: drawn into the same
 * layers, nothing drawn into them since), only the sprites are made again
 * (their places and the atlas: Render, as far as that, sObjsOnly), the
 * layers left as they are. The HM cut-in changes its sprites every game
 * step and nothing else (its band's lines are the compositor's): its
 * picture was drawn whole each time, 12-25 ms on the geometry's core on
 * Route 206, 10-14 pictures a second, and the in-between scenes gave way
 * (log c090eb75, 2026-11-03). */
static volatile unsigned sSpritesOnly[2];   /* (NitroPort_Render2DSpritesOnly) */
static volatile int sLastSpritesOnly[2];    /* (NitroPort_Render2DLastSpritesOnly) */

unsigned NitroPort_Render2DSpritesOnly(int engine)
{
    return __atomic_exchange_n(&sSpritesOnly[engine ? 1 : 0], 0u, __ATOMIC_ACQ_REL);
}

int NitroPort_Render2DLastSpritesOnly(int engine)
{
    return __atomic_load_n(&sLastSpritesOnly[engine ? 1 : 0], __ATOMIC_ACQUIRE);
}

/* (NitroPort_Render2DSplitIfChanged) A picture that changed: its sprites
 * alone when they're all that did (sPicture), else drawn whole (and noted
 * for the next time, when its sprites were left out). */
static void DrawChanged(int engine, u16 *under, NitroRender2DSplit *split, int gpuBg, int gpuObjs, int gpuCircle,
                        u8 rowsShown, int gpuSign, int signMasked)
{
    int e = engine ? 1 : 0, known = 0;
    u32 small = 0, vram = 0;
    uint64_t start;

    if (e == 0) {
        sEvaOk = 0;
        sEvaMarked = 0;
        sEvyOk = 0;
    }
    /* (its VRAM but the sprites' as quick to work out as the check's: its
     * BGs' maps and tiles; not a bitmap BG, an H-blank effect: drawn whole) */
    if (e == 0 && gpuObjs && split->over != NULL) {
        small = SmallSignatureOf(e, split, gpuBg, gpuObjs, gpuCircle, rowsShown, SIG_NO_OBJS, gpuSign, signMasked);
        known = ShownVramSignature(e, split->snapshot, 1, gpuCircle != 0, 1, gpuObjs != 0, &vram);
    }
    if (known && sPicture[e].valid && sPicture[e].under == under && sPicture[e].over == split->over &&
        sPicture[e].small == small && sPicture[e].vram == vram) {
        start = ClockNow();
        sObjsOnly[e] = 1;
        sObjsOnlyDone[e] = 0;
        Render(engine, under, split);
        sObjsOnly[e] = 0;
        __atomic_fetch_add(&sDrawTicks[e], ClockNow() - start, __ATOMIC_RELAXED);
        if (sObjsOnlyDone[e]) {
            /* (the lines' 3D scrolls, the line by line part not gone through:
             * the picture's, as nothing they come from changed) */
            split->scroll3dLines = sPicture[e].scroll3dLines;
            memcpy(split->scroll3dLine, sPicture[e].scroll3dLine, sizeof(split->scroll3dLine));
            __atomic_fetch_add(&sSpritesOnly[e], 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&sLastSpritesOnly[e], 1, __ATOMIC_RELEASE);
            return;
        }
        /* (not left out after all: drawn whole, as below) */
        LayersDrawnInto(under, split->over);
    } else {
        LayersDrawnInto(under, split->over);
        RenderTimed(engine, under, split);
    }
    if (e == 0) {
        sEvaOk = sEvaMarked && sEvaOver == split->overAlpha;
        sEvyOk = sEvaMarked && sEvyOut == under && sEvyOverOut == split->over;
    }
    sPicture[e].valid = known && split->gpuObjsLeftOut;
    if (sPicture[e].valid) {
        sPicture[e].under = under;
        sPicture[e].over = split->over;
        sPicture[e].small = small;
        sPicture[e].vram = vram;
        sPicture[e].scroll3dLines = split->scroll3dLines;
        memcpy(sPicture[e].scroll3dLine, split->scroll3dLine, sizeof(sPicture[e].scroll3dLine));
    }
}

/* NitroPort_Render2D, unless nothing it draws from changed since the last
 * time for this engine (then out is left as it is, and 0 returned). Working
 * that out reads what of the engine's VRAM it shows, once (its BGs' maps
 * and tiles: EngineShownVramSignature): far less than drawing it. A 3D
 * layer counts as changed whenever a new 3D image is out. While the 3D
 * keeps changing, the screen is drawn for each new 3D image only, nothing
 * hashed: in step with the 3D (a moving camera moves evenly), and no
 * drawing in between that would hold the next 3D image up. */
#define QUIET_3D_CALLS 4   /* calls without a new 3D image: the 3D has stopped */
/* When only BG scrolls changed since the picture was drawn (regs the
 * registers it was drawn from, the engine's first 0x70 bytes): the lines
 * the scrolled BGs can draw on, before or after, as lo to hi - 1 (lo >= hi:
 * none), and 1; or 0 when that isn't known (anything but text BGs, an
 * H-blank effect, mosaic, a canvas not the DS's: the picture is drawn
 * whole). A text BG draws nothing on a line whose map row shows only clear
 * tiles (every pixel 0), and scrolled across, nothing new on a line whose
 * map row is one tile of one colour a row, all along: the title's logo
 * screen scrolls its band of ice across, and nothing else, every frame. */
/* (OamChangedLines) The lines an OAM entry's sprite is on, marked. */
static void MarkObjLinesCovered(const u8 *oam, int i, u8 *lines, const u8 *cover);

static void MarkObjLines(const u8 *oam, int i, u8 *lines)
{
    MarkObjLinesCovered(oam, i, lines, NULL);
}

/* (as MarkObjLines) cover (if not NULL): each line's priority of the BG
 * in front of everything else there (ObjCoverLines; 4: none): a sprite
 * behind it isn't seen on that line, nor marked. */
static void MarkObjLinesCovered(const u8 *oam, int i, u8 *lines, const u8 *cover)
{
    u16 a0 = Rd16(oam, (u32)i * 8u), a1 = Rd16(oam, (u32)i * 8u + 2u);
    int shape = (a0 >> 14) & 3, y = a0 & 0xFF, h, k, prio = (Rd16(oam, (u32)i * 8u + 4u) >> 10) & 3;

    if ((!(a0 & 0x100) && (a0 & 0x200)) || shape == 3) {
        return;   /* (hidden) */
    }
    h = sObjSize[shape][(a1 >> 14) & 3][1];
    if ((a0 & 0x100) && (a0 & 0x200)) {
        h *= 2;   /* (double size) */
    }
    for (k = 0; k < h; k++) {
        int line = (y + k) & 0xFF;

        if (line < H && (cover == NULL || prio <= cover[line])) {
            lines[line] = 1;
        }
    }
}

/* The OBJ palette changed since the picture was drawn: the lines of the
 * sprites with a changed colour in their 16-colour bank (colour 0 left
 * out), all 256-colour ones with any changed. 0 with the extended
 * palettes: drawn whole then. */
static int ObjPaletteLines(u32 dispcnt, const u8 *oam, const u8 *plttWas, const u8 *plttNow, u8 *lines)
{
    u32 banks = 0, anyColour = 0;
    int k, i;

    for (k = 0; k < 256; k++) {
        if (Rd16(plttWas, 0x200u + (u32)k * 2u) != Rd16(plttNow, 0x200u + (u32)k * 2u)) {
            anyColour = 1;
            if (k & 15) {
                banks |= 1u << (k >> 4);
            }
        }
    }
    if (!anyColour) {
        return 1;
    }
    if (dispcnt & 0x80000000u) {
        return 0;
    }
    for (i = 0; i < 128; i++) {
        u16 a0 = Rd16(oam, (u32)i * 8u), a2 = Rd16(oam, (u32)i * 8u + 4u);

        if (((a0 >> 10) & 3) == 2) {
            continue;   /* (the OBJ window: its shape, not its colours) */
        }
        if ((a0 & 0x2000) || (banks & (1u << (a2 >> 12)))) {
            MarkObjLines(oam, i, lines);
        }
    }
    return 1;
}

/* When OAM changed since the picture was drawn (was: as it was drawn): the
 * lines a sprite that changed is on, before or after, marked in lines. An affine sprite's parameters (attribute 3 of each group
 * of four entries) changed: the lines of the sprites that use them. On a
 * DS-sized canvas (ScrollOnlyLines' checks): the PRESS START of the logo
 * screen blinks every 32 frames, which drew all of it again (2026-11-26). */
static void OamChangedLines(const u8 *was, const u8 *now, u8 *lines, const u8 *cover)
{
    int i;

    for (i = 0; i < 128; i++) {
        const u8 *a = was + i * 8, *b = now + i * 8;

        if (memcmp(a, b, 6) != 0) {
            MarkObjLinesCovered(was, i, lines, cover);
            MarkObjLinesCovered(now, i, lines, cover);
        }
        if (Rd16(a, 6) != Rd16(b, 6)) {
            int group = i >> 2, j;

            for (j = 0; j < 128; j++) {
                u16 wa0 = Rd16(was, (u32)j * 8u), na0 = Rd16(now, (u32)j * 8u);

                if ((wa0 & 0x100) && ((Rd16(was, (u32)j * 8u + 2u) >> 9) & 0x1F) == group) {
                    MarkObjLines(was, j, lines);
                }
                if ((na0 & 0x100) && ((Rd16(now, (u32)j * 8u + 2u) >> 9) & 0x1F) == group) {
                    MarkObjLines(now, j, lines);
                }
            }
        }
    }
}

/* (engine A, NitroPort_Render2DFast) The lines of the sprites in oam that
 * show a part of the OBJ VRAM this check found changed (sObjChangedBits): a
 * battle's HP and EXP bars, their tiles written as they move, drew all of
 * the picture again each time, 2026-12-14. 0 with a bitmap OBJ (all of it
 * then). */
static int ObjVramChangedLines(u32 dispcnt, const u8 *oam, u8 *lines)
{
    const u32 *bits = sObjChangedBits[0];
    const u32 units = 0x40000u / 32u;
    int i;

    for (i = 0; i < 128; i++) {
        u16 a0 = Rd16(oam, (u32)i * 8u);
        Obj obj;
        int tx, ty, hit = 0;

        if ((!(a0 & 0x100) && (a0 & 0x200)) || (a0 >> 14) == 3) {
            continue;   /* (hidden) */
        }
        if (((a0 >> 10) & 3) == 3) {
            return 0;   /* (a bitmap OBJ) */
        }
        if (!ObjOfKey(GpuObjKey(oam + (u32)i * 8u), &obj)) {
            continue;
        }
        for (ty = 0; ty < obj.h && !hit; ty += 8) {
            for (tx = 0; tx < obj.w && !hit; tx += 8) {
                u32 u = (ObjCharAddr(&obj, dispcnt, tx, ty) & 0x3FFFFu) >> 5;

                hit = ((bits[u >> 5] >> (u & 31u)) & 1u) ||
                      (obj.bpp8 && u + 1 < units && ((bits[(u + 1) >> 5] >> ((u + 1) & 31u)) & 1u));
            }
        }
        if (hit) {
            MarkObjLines(oam, i, lines);
        }
    }
    return 1;
}

/* (the sprites' lines' check) The OBJ VRAM as the picture had it (was), or
 * changed only in parts whose sprites' lines (now's and the picture's) are
 * marked: 1, with *now the signature now. */
static int ObjVramFollowed(u32 dispcnt, const u8 *oamNow, const u8 *oamWas, u32 was, u8 *lines, u32 *now)
{
    *now = EngineObjVramSignature(0, 1);
    if (*now == was) {
        return 1;
    }
    if (!NitroPort_Render2DFast || !sObjChangedAny[0] || (dispcnt & 0x80000000u)) {
        return 0;   /* (and the OBJs' extended palettes: in the signature, not in the parts) */
    }
    return ObjVramChangedLines(dispcnt, oamNow, lines) && ObjVramChangedLines(dispcnt, oamWas, lines);
}

unsigned NitroPort_Render2DPartial[2];   /* (the [probe] line) pictures drawn in part */
static int ScrollOnlyLines(int e, const NitroRender2DSplit *split, const u8 *regs, int *lo, int *hi, u8 *mark)
{
    const State2D *st = &sState[e];
    const u8 *ioAll = split->snapshot ? st->io : NitroPort_IoReg;
    const u8 *io = ioAll + (e ? 0x1000 : 0);
    u32 dispcnt = Rd32(io, 0);
    Engine eng;
    u8 lines[H];
    int bg, y, any = 0;

    if ((split->snapshot ? st->lines : NitroPort_LineRegs.active) || (dispcnt & 7) != 0 || Rd16(io, 0x4C) != 0 ||
        (split->width != 0 && split->width != W) || (split->height != 0 && split->height != H) || split->top != 0) {
        return 0;
    }
    SetUpEngine(&eng, e, split);
    if (eng.width != W || eng.height != H || eng.top != 0) {
        return 0;
    }
    memset(lines, 0, sizeof(lines));
    for (bg = 0; bg < 4; bg++) {
        u32 oldH = (u32)regs[0x10 + bg * 4] | ((u32)regs[0x11 + bg * 4] << 8);
        u32 oldV = (u32)regs[0x12 + bg * 4] | ((u32)regs[0x13 + bg * 4] << 8);
        u32 newH = Rd16(io, 0x10 + bg * 4), newV = Rd16(io, 0x12 + bg * 4);
        u16 bgcnt = Rd16(io, 0x08 + bg * 2);
        u32 sz = bgcnt >> 14, mapW = 256u << (sz & 1), mapH = 256u << (sz >> 1), blocksX = (sz & 1) ? 2u : 1u;
        u32 mapBase = ((bgcnt >> 8) & 0x1Fu) * 0x800u + (e ? 0u : ((dispcnt >> 27) & 7u) * 0x10000u);
        u32 charBase = ((bgcnt >> 2) & 15u) * 0x4000u + (e ? 0u : ((dispcnt >> 24) & 7u) * 0x10000u);
        u32 tileBytes = (bgcnt & 0x80) ? 64u : 32u, k, tx, ty;
        u8 rowShown[64], tileClear[1024];

        if (((oldH ^ newH) & 0x1FF) == 0 && ((oldV ^ newV) & 0x1FF) == 0) {
            continue;   /* (not scrolled) */
        }
        if (!(dispcnt & (0x100u << bg))) {
            continue;   /* (not shown: its scroll changes nothing) */
        }
        /* (each tile's pixels looked at once: clear (1), not (2), not yet (0)) */
        memset(tileClear, 0, sizeof(tileClear));
        for (ty = 0; ty < mapH / 8u; ty++) {
            u32 shown = 0;

            if (((oldV ^ newV) & 0x1FF) == 0) {
                /* (scrolled across only: a row of one tile, the same entry
                 * all along, each of its rows of pixels one colour, looks
                 * the same wherever it's scrolled to) */
                u32 first = Rd16(eng.mapVram, (mapBase + (ty >> 5) * blocksX * 0x800u + (ty & 31u) * 64u) & eng.bgMask);
                u32 same = 1, at = charBase + (first & 0x3FFu) * tileBytes, r, c;

                for (tx = 1; tx < mapW / 8u && same; tx++) {
                    u32 addr = mapBase + ((tx >> 5) + (ty >> 5) * blocksX) * 0x800u + (((ty & 31u) * 32u + (tx & 31u)) * 2u);

                    same = Rd16(eng.mapVram, addr & eng.bgMask) == first;
                }
                for (r = 0; r < 8u && same; r++) {
                    const u32 rowBytes = tileBytes / 8u;
                    u8 b0 = eng.bgVram[(at + r * rowBytes) & eng.bgMask];

                    if (rowBytes == 4u && (b0 >> 4) != (b0 & 15u)) {
                        same = 0;   /* (4 bits a pixel: both of the byte's the same) */
                    }
                    for (c = 1; c < rowBytes && same; c++) {
                        same = eng.bgVram[(at + r * rowBytes + c) & eng.bgMask] == b0;
                    }
                }
                if (same) {
                    rowShown[ty] = 0;
                    continue;
                }
            }

            for (tx = 0; tx < mapW / 8u && !shown; tx++) {
                u32 addr = mapBase + ((tx >> 5) + (ty >> 5) * blocksX) * 0x800u + (((ty & 31u) * 32u + (tx & 31u)) * 2u);
                u32 tile = Rd16(eng.mapVram, addr & eng.bgMask) & 0x3FFu;

                if (!tileClear[tile]) {
                    u32 at = charBase + tile * tileBytes, any = 0;

                    for (k = 0; k < tileBytes && !any; k++) {
                        any = eng.bgVram[(at + k) & eng.bgMask];
                    }
                    tileClear[tile] = any ? 2 : 1;
                }
                shown = tileClear[tile] == 2;
            }
            rowShown[ty] = (u8)(shown != 0);
        }
        for (y = 0; y < H; y++) {
            if (rowShown[((y + oldV) & (mapH - 1)) >> 3] || rowShown[((y + newV) & (mapH - 1)) >> 3]) {
                lines[y] = 1;
                any = 1;
            }
        }
    }
    *lo = 0;
    *hi = 0;
    if (any) {
        for (y = 0; !lines[y]; y++) {
        }
        *lo = y;
        for (y = H - 1; !lines[y]; y--) {
        }
        *hi = y + 1;
    }
    memcpy(mark, lines, sizeof(lines));
    return 1;
}

static int SplitIfChanged(int engine, u16 *under, NitroRender2DSplit *split);

void NitroPort_Render2DLastLines(int engine, int *lo, int *hi, const uint8_t **mask)
{
    int e = engine ? 1 : 0;

    *lo = sDrewHi[e] < 0 ? 0 : sDrewLo[e];
    *hi = sDrewHi[e];   /* (-1: all of them) */
    *mask = sDrewHi[e] < 0 ? NULL : sDrewMask[e];
}

int NitroPort_Render2DSplitIfChanged(int engine, u16 *under, NitroRender2DSplit *split)
{
    int e = engine ? 1 : 0;

    sDrewHi[e] = -1;   /* (all, unless Render draws some lines alone) */
    int rec = e == 0 && __atomic_load_n(&sRecOn, __ATOMIC_ACQUIRE);
    uint64_t recT[4] = { 0, 0, 0, 0 }, recWall = 0;
    unsigned recPath[5] = { 0, 0, 0, 0, 0 };

    if (rec) {
        RecSplitExtra x;

        memset(&x, 0, sizeof(x));
        x.smoothObjs = sSmoothObjs[0];
        x.widePictures = NitroPort_WidePictures();
        x.wideArtCount = NitroPort_WideArtCount();
        memcpy(x.oamMoveTold, sOamMoveTold, sizeof(x.oamMoveTold));
        memcpy(x.oamMoveX, sOamMoveX, sizeof(x.oamMoveX));
        memcpy(x.oamMoveY, sOamMoveY, sizeof(x.oamMoveY));
        memcpy(x.bgFine, sBgFine, sizeof(x.bgFine));
        RecPut(REC_SPLIT, split, sizeof(*split));
        RecPut(REC_SPLIT + 16, &x, sizeof(x));
        recT[0] = sCheckTicks[0];
        recT[1] = sDrawTicks[0];
        recT[2] = sObjTicks[0];
        recPath[0] = NitroPort_Render2DPartial[0];
        recPath[1] = sObjLinesA;
        recPath[2] = sSpritesOnly[0];
        recPath[3] = sEvaFast;
        recPath[4] = sEvyFast;
        recWall = ClockNow();
    }
    int drawn = SplitIfChanged(engine, under, split);

    if (rec) {
        RecResult r;
        int w = split->width > W ? split->width : W, h = split->height > H ? split->height : H;

        memset(&r, 0, sizeof(r));
        r.wallTicks = ClockNow() - recWall;
        r.drawn = drawn | (int)((NitroPort_Render2DPartial[0] != recPath[0]) << 1) |
                  (int)((sObjLinesA != recPath[1]) << 2) | (int)((sSpritesOnly[0] != recPath[2]) << 3) |
                  (int)((sEvaFast != recPath[3]) << 4) | (int)((sEvyFast != recPath[4]) << 5);
        r.width = w;
        r.height = h;
        r.underHash = RecHash(under, (size_t)w * h * 2u);
        r.overHash = split->over != NULL ? RecHash(split->over, (size_t)w * h * 2u) : 0;
        r.alphaHash = split->overAlpha != NULL && split->over != NULL
                          ? RecAlphaHash(split->over, split->overAlpha, (size_t)w * h)
                          : 0;
        r.alphaShown = 1;
        r.takeTicks = sRecTakeTicks;
        r.checkTicks = sCheckTicks[0] - recT[0];
        r.drawTicks = sDrawTicks[0] - recT[1];
        r.objTicks = sObjTicks[0] - recT[2];
        sRecTakeTicks = 0;
        RecPut(REC_RESULT, &r, sizeof(r));
    }

    /* (MASTER_BRIGHT as it is now, drawn or not: it isn't in the picture,
     * nor in what decides whether it's drawn again, SIG_NO_BRIGHT) */
    split->masterBright = Rd16((split->snapshot ? sState[e].io : NitroPort_IoReg) + (e ? 0x1000 : 0), 0x6C);
    return drawn;
}

/* (debug: PORT_2D_BENCH's [2dbench] lines) engine A's check's time by its
 * parts, clock ticks: CHECK_PART(k) adds the time since the last one */
uint64_t NitroPort_Render2DCheckPart[8];
int NitroPort_Render2DCheckPartOn;   /* (on while PORT_2D_BENCH plays) */
/* (both engines' always, for the [2dsplit] lines: engine A's check ~0.8 ms
 * of core 0 a field frame, B's ~0.9 of core 1's, 2026-12-29) */
uint64_t NitroPort_Render2DCheckPartE[2][8];
#define CHECK_PART(k)                                                                    \
    do {                                                                                 \
        uint64_t now_ = ClockNow();                                                      \
        __atomic_fetch_add(&NitroPort_Render2DCheckPartE[e][k], now_ - partAt, __ATOMIC_RELAXED); \
        if (e == 0 && NitroPort_Render2DCheckPartOn) {                                   \
            NitroPort_Render2DCheckPart[k] += now_ - partAt;                             \
        }                                                                                \
        partAt = now_;                                                                   \
    } while (0)

static int SplitIfChanged(int engine, u16 *under, NitroRender2DSplit *split)
{
    /* (its own record: the 3D doesn't come into these layers) */
    static struct {
        u32 small, vram, noScroll, noScrollOam, vramAll, noBldalpha;
        u32 noBldy, noBldySmall;   /* (noBldy worked out for the picture of small: else stale) */
        u32 mapHash, ioMore;   /* (the [objwhy] diagnosis) */
        u32 vramObj;           /* (EngineObjVramSignature, engine A's lines of changes) */
        u8 pltt[0x400];        /* (the [objwhy] diagnosis) */
        int valid, vramValid, vramWhole;
        u8 regs[0x70];
        u8 oam[0x400];   /* (engine B: its OAM as drawn, OamChangedLines) */
    } last[2];
    int e = engine ? 1 : 0;
    /* (a BG the compositor would draw itself now: GpuBgOf, as drawing
     * would find; drawn when that changes) */
    int gpuBg = -1;
    /* (the sprites the compositor would draw itself now: GpuObjsOf, as
     * drawing would find, unless a picture couldn't leave them out) */
    int gpuObjs = 0;
    /* (a circle fade the compositor would draw: 1 + its window; a band of
     * lines: 3 + its window; or 0) */
    int gpuCircle = 0;
    /* (a band of a BG the compositor would draw itself: GpuSignOf; and
     * that BG when the last picture left it out) */
    int gpuSign = -1, signMasked = -1;
    u8 rowsShown = 0;
    int rowsColumns = 0;   /* (the band of lines a band of columns: the gate's wipe) */
    int rowsBg = -1;       /* (a BG's band, gpuCircle 5: its BG, 4 none) */
    u32 small, noScroll, noScrollOam, vram = 0;
    const u8 *oamNow = (split->snapshot ? sState[e].oam : NitroPort_Oam) + (e ? 0x400 : 0);
    uint64_t checkStart = ClockNow(), partAt = checkStart;
    u32 objVramNow = 0;   /* (ObjVramFollowed's) */

    (void)partAt;
    /* (engine A's BG blocks the takes changed since its last check: the
     * lines of changed maps and tiles, BgDirtyLines) */
    static u32 dirtyNow[sizeof(sMapDirtyA) / sizeof(sMapDirtyA[0])];

    if (e == 0 && ObjLinesOn()) {
        size_t w;

        for (w = 0; w < sizeof(dirtyNow) / sizeof(dirtyNow[0]); w++) {
            dirtyNow[w] = __atomic_exchange_n(&sMapDirtyA[w], 0u, __ATOMIC_ACQ_REL);
        }
    }
    CHECK_PART(0);
    __atomic_store_n(&sLastSpritesOnly[e], 0, __ATOMIC_RELEASE);
    if (sObjChangedAny[e]) {
        memset(sObjChangedBits[e], 0, sizeof(sObjChangedBits[e]));
        sObjChangedAny[e] = 0;
    }
    if (e == 0 && split->gpuBgs) {
        const State2D *st = &sState[0];

        gpuBg = GpuBgOf(split->snapshot ? st->io : NitroPort_IoReg, split->snapshot ? st->oam : NitroPort_Oam,
                        split->snapshot ? st->lines : NitroPort_LineRegs.active, split->gpuBgs);
        if (gpuBg < 0) {
            gpuBg = GpuBgEmptyWindowOf(split->snapshot ? st->io : NitroPort_IoReg, split->snapshot ? st->oam : NitroPort_Oam,
                                       split->snapshot ? st->lines : NitroPort_LineRegs.active, split->gpuBgs);
        }
    }
    if (e == 0 && !split->gpuObjs) {
        sGpuObjsRefused = 0;
    }
    if (e == 0 && split->gpuCircle && !split->stretch) {
        const State2D *st = &sState[0];

        const u8 *io = split->snapshot ? st->io : NitroPort_IoReg;
        const u8(*lines)[NITRO_LINE_REGS] =
            split->snapshot ? (st->lines ? (const u8(*)[NITRO_LINE_REGS])st->lineRegs : NULL)
                            : (NitroPort_LineRegs.active ? (const u8(*)[NITRO_LINE_REGS])NitroPort_LineRegs.regs[0] : NULL);
        int top, bottom, w, lo, hi;
        u8 shown;

        gpuCircle = 1 + GpuCircleOf(io, lines, split->snapshot ? st->circles : sCircles[0]);
        if (gpuCircle == 0 &&
            (w = GpuRowsOf(io, lines, split->snapshot ? st->circles : sCircles[0], &top, &bottom, &lo, &hi, &shown)) >=
                0) {
            gpuCircle = 3 + w;   /* (a band of lines: 3 + its window) */
            rowsShown = shown;   /* (what its lines show: in the picture) */
            rowsColumns = lo != 0 || hi != W;
        }
        if (gpuCircle == 0 && (split->gpuCircle & 2)) {
            const u8 *oam = split->snapshot ? st->oam : NitroPort_Oam;
            int bandBg = GpuBgOutsideBandOf(io, oam, lines != NULL, split->gpuBgs);

            int lo, hi;

            if ((rowsBg = GpuBandRowsOf(io, lines, oam, split->snapshot ? sMapShadowA : NitroPort_BgVram,
                                        GpuBandObjsOut(split) ? split->gpuObjs : 0, bandBg, &top, &bottom, &lo, &hi)) >= 0) {
                gpuCircle = 5;   /* (a BG's band: its window's lines not in the picture) */
                if (bandBg >= 0) {
                    gpuBg = bandBg;   /* (and the BG the compositor draws under it, as drawing finds) */
                }
            }
        }
    }
    /* (a band of a BG the compositor would draw itself as it scrolls:
     * GpuSignOf, as drawing would find, unless a circle or a band is the
     * compositor's; its scroll not a change once a picture has left it out:
     * a hand-drawn picture of it keeps it in) */
    if (e == 0 && split->gpuSigns && (gpuCircle == 0 || ((gpuCircle == 3 || gpuCircle == 4) && rowsColumns))) {
        const State2D *st = &sState[0];
        int sy, srows, srow0;

        gpuSign = GpuSignOf(split, split->snapshot ? st->io : NitroPort_IoReg, split->snapshot ? st->oam : NitroPort_Oam,
                            split->snapshot ? st->lines : NitroPort_LineRegs.active,
                            split->snapshot ? sMapShadowA : NitroPort_BgVram, gpuCircle ? rowsShown : -1, &sy, &srows,
                            &srow0);
        if (gpuSign >= 0 && gpuSign == __atomic_load_n(&sSignDrawn, __ATOMIC_ACQUIRE)) {
            signMasked = gpuSign;
        }
    }
    /* (with the sign as drawing would find: a weather's sprites behind it) */
    if (e == 0 && split->gpuObjs && split->gpuObj != NULL && split->gpuObjAtlas != NULL && !split->stretch &&
        !sGpuObjsRefused) {
        const State2D *st = &sState[0];

        gpuObjs = GpuObjsOf(split->snapshot ? st->io : NitroPort_IoReg, split->snapshot ? st->oam : NitroPort_Oam,
                            split->snapshot ? st->lines : NitroPort_LineRegs.active,
                            split->snapshot ? sMapShadowA : NitroPort_BgVram, split->gpuObjs, gpuSign,
                            gpuCircle == 5 && rowsBg < 4 ? rowsBg : -1, NULL);
    }
    CHECK_PART(1);
    if (sDebugRedraw) {
        sDebugRedraw = 0;
        last[e].valid = 0;
        last[e].vramValid = 0;
        sPicture[e].valid = 0;
    }
    small = SmallSignatureOf(e, split, gpuBg, gpuObjs, gpuCircle, rowsShown, 0, gpuSign, signMasked);
    noScroll = SmallSignatureOf(e, split, gpuBg, gpuObjs, gpuCircle, rowsShown, SIG_NO_SCROLL, gpuSign, signMasked);
    noScrollOam = e == 0 && !ObjLinesOn() ? 0 : SmallSignatureOf(e, split, gpuBg, gpuObjs, gpuCircle, rowsShown, SIG_NO_SCROLL | SIG_NO_OAM | (e == 0 ? SIG_NO_MAPS | SIG_NO_BGPRIO | SIG_NO_PLTT : 0u), gpuSign,
                                   signMasked);
    CHECK_PART(2);
    /* Only BG scrolls changed, the VRAM the same: the lines the scrolled
     * BGs show on drawn again, the rest as they were (engine B: its
     * picture, the logo screen's, has no 3D nor the compositor's parts). */
    {
        /* (engine A showing a VRAM bank, LCDC: drawn each frame, a copy of
         * the bank cheaper than reading it through to see whether it
         * changed; the title's afterimage changes it every frame) */
        const u8 *ioA = split->snapshot ? sState[0].io : NitroPort_IoReg;

        if (e == 0 && ((Rd32(ioA, 0) >> 16) & 3) == 2 && !split->gpuCircle && !split->gpuBgs && !split->gpuObjs) {
            last[e].valid = 0;
            last[e].vramValid = 0;
            __atomic_fetch_add(&sChangedVram[e], 1u, __ATOMIC_RELAXED);
            __atomic_fetch_add(&sCheckTicks[e], ClockNow() - checkStart, __ATOMIC_RELAXED);
            DrawChanged(engine, under, split, gpuBg, gpuObjs, gpuCircle, rowsShown, gpuSign, signMasked);
            return 1;
        }
    }
    if (e == 1 && getenv("PORT_2D_DIFFLOG") != NULL && last[e].valid && small != last[e].small) {
        static unsigned told;

        if (told++ % 30u == 0) {
            NitroPort_Log("[2dwhy] engine 1: vramWhole %d, only scrolls %d", last[e].vramWhole,
                          noScroll == last[e].noScroll);
        }
    }
    if (e == 1 && last[e].valid && small != last[e].small) {
        /* Engine B, only its palettes changed since the frame before (the
         * C-Gear's lamps and panels fade by palette, each frame): drawn every
         * other such frame, the picture before shown meanwhile, a frame late
         * at most. All of the sub screen drawn for a colour cost the display
         * thread ~7 ms a frame there, and the frames went late (56 a second
         * with the C-Gear and 3D on, 2026-12-05). PORT_PLTT_HALF=0: each. */
        static u32 sPrevNoPltt[2];
        static int sPrevKnown[2], sSkipped[2], sHalf = -1;
        u32 noPltt = SmallSignatureOf(e, split, gpuBg, gpuObjs, gpuCircle, rowsShown, SIG_NO_PLTT, gpuSign, signMasked);
        int plttOnly = sPrevKnown[e] && noPltt == sPrevNoPltt[e];

        if (sHalf < 0) {
            const char *v = getenv("PORT_PLTT_HALF");

            sHalf = v == NULL || atoi(v) != 0;
        }
        sPrevNoPltt[e] = noPltt;
        sPrevKnown[e] = 1;
        if (sHalf && plttOnly && !sSkipped[e]) {
            sSkipped[e] = 1;
            __atomic_fetch_add(&sCheckTicks[e], ClockNow() - checkStart, __ATOMIC_RELAXED);
            return 0;
        }
        sSkipped[e] = 0;
    }
    if (e == 1 && last[e].valid && last[e].vramWhole && small != last[e].small && noScrollOam == last[e].noScrollOam) {
        int lo, hi;

        u8 *mark = sLineMask[e];
        int scrollOnly = ScrollOnlyLines(e, split, last[e].regs, &lo, &hi, mark);

        /* (and the sprites that changed: their lines too) */
        if (scrollOnly && noScroll != last[e].noScroll) {
            int y;

            OamChangedLines(last[e].oam, oamNow, mark, NULL);
            for (y = 0; y < H && !mark[y]; y++) {
            }
            lo = y;
            for (y = H - 1; y >= 0 && !mark[y]; y--) {
            }
            hi = y + 1;
        }
        u32 vramAll = scrollOnly ? EngineShownVramSignature(e, split->snapshot, gpuCircle != 0, gpuObjs != 0) : 0;

        if (scrollOnly && vramAll != last[e].vramAll && getenv("PORT_2D_DIFFLOG") != NULL) {
            /* (diagnosis) which of the shown VRAM changed: the BGs' or the sprites' */
            static u32 lastBg;
            static unsigned told;
            u32 bg = 0;

            (void)ShownVramSignature(e, split->snapshot, 0, gpuCircle != 0, 1, 0, &bg);
            if (told++ % 30u == 0) {
                NitroPort_Log("[2dvram] engine %d: shown VRAM changed; the BGs' %s", e,
                              bg != lastBg ? "changed" : "the same (the sprites')");
            }
            lastBg = bg;
        }
        if (scrollOnly && vramAll == last[e].vramAll) {
            last[e].small = small;
            last[e].noScrollOam = noScrollOam;   /* (the picture's, with small: else stale, 2026-12-14) */
            last[e].noScroll = noScroll;
            memcpy(last[e].oam, oamNow, sizeof(last[e].oam));
            memcpy(last[e].regs, (split->snapshot ? sState[e].io : NitroPort_IoReg) + 0x1000, sizeof(last[e].regs));
            __atomic_fetch_add(&sCheckTicks[e], ClockNow() - checkStart, __ATOMIC_RELAXED);
            if (lo >= hi) {
                return 0;   /* (nothing shown moved) */
            }
            __atomic_fetch_add(&sChangedSmall[e], 1u, __ATOMIC_RELAXED);
            {
                static unsigned told;
                static int toldLo = -1, toldHi = -1;

                if (told++ % 600u == 0 || lo != toldLo || hi != toldHi) {
                    toldLo = lo;
                    toldHi = hi;
                    NitroPort_Log("[2d] engine %d: a scroll or sprites alone, lines %d-%d drawn again (%u times)", e,
                                  lo, hi - 1, told);
                }
            }
            sLineLo[e] = lo;
            sLineHi[e] = hi;
            sLineMaskOn[e] = 1;
            NitroPort_Render2DPartial[e]++;
            DrawChanged(engine, under, split, gpuBg, gpuObjs, gpuCircle, rowsShown, gpuSign, signMasked);
            return 1;
        }
    }
    /* The small parts changed (a scroll, a sprite, a colour: most frames of
     * anything moving): drawn, without reading the VRAM through to find
     * out about that as well. Only when they're the same is the VRAM
     * compared (once it's known: the first time after a change it's just
     * noted, and drawn). */
    /* (engine A: its sprites alone changed, none of them the compositor's,
     * nor its circle, sign or BG; no H-blank effect, the DS's canvas, no
     * scroll, the VRAM as the picture had it: the lines the changed
     * sprites were and are on drawn again, the rest as they were. A
     * panel's 19 OBJ window sprites sliding, every other frame, drew the
     * whole picture each time, 11-18 ms, a frame missed for each:
     * 2026-12-03) */
    if (e == 0 && ObjLinesOn() == 2 && last[e].valid && small != last[e].small) {
        /* (PORT_OBJLINES_CHECK: why not, the [objwhy] lines) */
        static int told;
        const u8 *ioWhy = split->snapshot ? sState[0].io : NitroPort_IoReg;
        u32 ioMore = Rd32(ioWhy, 0x240) ^ (Rd32(ioWhy, 0x244) * 3u) ^ (Rd16(ioWhy, 0x304) * 7u);
        const char *why = !split->snapshot ? "live"
                          : noScrollOam != last[e].noScrollOam
                              ? (ioMore != last[e].ioMore ? "more than OAM and maps: VRAMCNT/POWCNT"
                                                          : "more than OAM and maps: registers or palettes")
                          : !last[e].vramValid ? "vram unknown"
                          : gpuBg >= 0 ? "gpu bg"
                          : gpuObjs ? "gpu objs"
                          : gpuCircle ? "circle"
                          : gpuSign >= 0 ? "sign"
                          : split->stretch ? "stretch"
                          : (split->snapshot ? sState[0].lines : NitroPort_LineRegs.active) ? "line regs"
                          : !(split->height == 0 || split->height == H) ? "height"
                          : split->top != 0 ? "top"
                          : memcmp((split->snapshot ? sState[0].io : NitroPort_IoReg) + 0x10, last[e].regs + 0x10, 0x10) != 0 ? "scroll"
                          : EngineObjVramSignature(e, 1) != last[e].vramObj ? "sprites' VRAM"
                          : NULL;

        if (why != NULL && told < 1500) {
            char d[160];
            size_t at = 0;
            int r, pal = 0;

            told++;
            d[0] = 0;
            for (r = 0; r < 0x70 && at < sizeof(d) - 16; r += 2) {
                if (Rd16(ioWhy, (u32)r) != Rd16(last[e].regs, (u32)r) && (r < 0x10 || r >= 0x20)) {
                    at += (size_t)snprintf(d + at, sizeof(d) - at, " %02x:%04x>%04x", r, Rd16(last[e].regs, (u32)r),
                                           Rd16(ioWhy, (u32)r));
                }
            }
            for (r = 0; r < 0x400 && split->snapshot; r += 2) {
                pal += Rd16(sState[0].pltt, (u32)r) != Rd16(last[e].pltt, (u32)r);
            }
            NitroPort_Log("[objwhy] not on sprites' lines: %s; regs%s, palette words %d, rows %d smooth %d", why, d, pal,
                          (int)rowsShown, (int)sSmoothObjs[0]);
        }
    }
    if (e == 0 && ObjLinesOn() && split->snapshot && last[e].valid && small != last[e].small &&
        noScrollOam == last[e].noScrollOam && last[e].vramValid && gpuBg < 0 && !gpuObjs && !gpuCircle && gpuSign < 0 &&
        !split->stretch && !sState[0].lines && (split->height == 0 || split->height == H) && split->top == 0 &&
        memcmp(sState[0].io + 0x10, last[e].regs + 0x10, 0x10) == 0 &&
        (NitroPort_Render2DFast || EngineObjVramSignature(e, 1) == last[e].vramObj) &&
        BgDirtyLines(0, sState[0].io, last[e].regs, dirtyNow, last[e].pltt, sState[0].pltt, sLineMask[e],
                     split->width > W ? -split->origin : 0, split->width > W ? split->width - split->origin : W) &&
        ObjPaletteLines(Rd32(sState[0].io, 0), oamNow, last[e].pltt, sState[0].pltt, sLineMask[e]) &&
        ObjPaletteLines(Rd32(sState[0].io, 0), last[e].oam, last[e].pltt, sState[0].pltt, sLineMask[e]) &&
        (!NitroPort_Render2DFast || ObjVramFollowed(Rd32(sState[0].io, 0), oamNow, last[e].oam, last[e].vramObj,
                                                    sLineMask[e], &objVramNow))) {
        u8 *mark = sLineMask[e];
        int y, lo, hi;

        if (NitroPort_Render2DFast) {
            last[e].vramObj = objVramNow;   /* (the sprites' changed parts' lines marked above) */
        }

        CHECK_PART(3);
        /* (BgDirtyLines marked the changed maps' and tiles' lines) */
        {
            /* (the sprites behind a BG opaque all across a line: not seen
             * there. PORT_OBJ_COVER=0: marked) */
            static int coverOn = -1;
            static u8 cover[H];

            if (coverOn < 0) {
                const char *v = getenv("PORT_OBJ_COVER");

                coverOn = v == NULL || atoi(v) != 0;
            }
            OamChangedLines(last[e].oam, oamNow, mark,
                            coverOn && ObjCoverLines(sState[0].io, last[e].regs, split->width > W ? -split->origin : 0,
                                                     split->width > W ? split->width - split->origin : W, cover)
                                ? cover
                                : NULL);
        }
        for (y = 0; y < H && !mark[y]; y++) {
        }
        lo = y;
        for (y = H - 1; y >= 0 && !mark[y]; y--) {
        }
        hi = y + 1;
        last[e].small = small;
        last[e].noScrollOam = noScrollOam;   /* (the picture's, with small: else stale, 2026-12-14) */
        last[e].noScroll = noScroll;
        memcpy(last[e].oam, oamNow, sizeof(last[e].oam));
        memcpy(last[e].regs, sState[0].io, sizeof(last[e].regs));
        memcpy(last[e].pltt, sState[0].pltt, sizeof(last[e].pltt));
        __atomic_fetch_add(&sCheckTicks[e], ClockNow() - checkStart, __ATOMIC_RELAXED);
        if (lo >= hi) {
            return 0;   /* (nothing shown moved) */
        }
        __atomic_fetch_add(&sChangedSmall[e], 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&sObjLinesA, 1u, __ATOMIC_RELAXED);
        sLineLo[e] = lo;
        sLineHi[e] = hi;
        sLineMaskOn[e] = 1;
        NitroPort_Render2DPartial[e]++;
        DrawChanged(engine, under, split, gpuBg, gpuObjs, gpuCircle, rowsShown, gpuSign, signMasked);
        if (NitroPort_Render2DFast) {
            sEvaOk = 0;   /* (as below: the marks of the lines not drawn) */
            sEvyOk = 0;
        }
        {
            /* (PORT_OBJLINES_CHECK=1, a diagnosis: drawn whole as well, and
             * the two compared: the [objcheck] lines) */
            static int check = -1;
            static u16 partUnder[512 * H], partOver[512 * H];
            static u8 partAlpha[512 * H];
            static unsigned checks, bad;

            if (check < 0) {
                const char *v = getenv("PORT_OBJLINES_CHECK");

                check = v != NULL && v[0] == '1';
            }
            if (check) {
                int k, d = 0, first = -1, cw = split->width > W ? split->width : W;

                memcpy(partUnder, under, (size_t)cw * H * 2u);
                memcpy(partOver, split->over, (size_t)cw * H * 2u);
                memcpy(partAlpha, split->overAlpha, (size_t)cw * H);
                DrawChanged(engine, under, split, gpuBg, gpuObjs, gpuCircle, rowsShown, gpuSign, signMasked);
                for (k = 0; k < cw * H; k++) {
                    if (partUnder[k] != under[k] || partOver[k] != split->over[k] ||
                        ((split->over[k] & OPAQUE) && partAlpha[k] != split->overAlpha[k])) {
                        d++;
                        if (first < 0) {
                            first = k;
                        }
                    }
                }
                checks++;
                if (d) {
                    bad++;
                }
                if (d && bad <= 30) {
                    NitroPort_Log("[objcheck] %u of %u differ: %d pixels, first %d,%d (lines %d-%d drawn): under "
                                  "%04x/%04x over %04x/%04x (part/whole)",
                                  bad, checks, d, first % cw, first / cw, lo, hi - 1, partUnder[first], under[first],
                                  partOver[first], split->over[first]);
                } else if (checks % 20u == 1) {
                    NitroPort_Log("[objcheck] %u checked, %u differed", checks, bad);
                }
            }
        }
        return 1;
    }
    /* (engine A: BLDY alone changed, the pixels its effect reached made
     * again from their colours before it: sEvyUnder, sEvyOver) */
    if (e == 0 && last[e].valid && small != last[e].small && sEvyOk && last[e].vramValid &&
        last[e].noBldySmall == last[e].small &&
        SmallSignatureOf(e, split, gpuBg, gpuObjs, gpuCircle, rowsShown, SIG_NO_BLDY, gpuSign, signMasked) ==
            last[e].noBldy &&
        EngineShownVramSignature(e, split->snapshot, gpuCircle != 0, gpuObjs != 0) == last[e].vram) {
        const u8 *ioA = split->snapshot ? sState[0].io : NitroPort_IoReg;
        u16 bldcnt = Rd16(ioA, 0x50);
        int effect = (bldcnt >> 6) & 3, evy = Rd16(ioA, 0x54) & 31;
        int y, x, h = sEvaH, w = sEvaW, bad = effect < 2;

        evy = evy > 16 ? 16 : evy;
        for (y = 0; y < h && !bad; y++) {
            bad = (sEvyLine[y] & 4) != 0;
        }
        if (sEvaCheck < 0) {
            const char *v = getenv("PORT_EVA_CHECK");

            sEvaCheck = v != NULL && v[0] == '1';
        }
        if (!bad) {
            for (y = 0; y < h; y++) {
                if (sEvyLine[y] & 1) {
                    const u16 *b = sEvyUnder + y * w;
                    u16 *row = under + y * w;

                    for (x = 0; x < w; x++) {
                        if (b[x]) {
                            row[x] = effect == 2 ? Brighten(b[x] & 0x7FFF, evy) : Darken(b[x] & 0x7FFF, evy);
                        }
                    }
                }
                if (sEvyLine[y] & 2) {
                    const u16 *b = sEvyOver + y * w;
                    u16 *row = split->over + y * w;

                    for (x = 0; x < w; x++) {
                        if (b[x]) {
                            row[x] = (u16)((effect == 2 ? Brighten(b[x] & 0x7FFF, evy)
                                                        : Darken(b[x] & 0x7FFF, evy)) | OPAQUE);
                        }
                    }
                }
            }
            split->evy = evy;
            split->tint3d = (split->has3d && (bldcnt & 1) && evy != 0) ? effect : 0;
            if (sEvaCheck) {
                /* (drawn whole below too, and compared: [evacheck]) */
                size_t n = (size_t)w * (size_t)h;

                memcpy(sEvaCheckOver, split->over, n * sizeof(u16));
                memcpy(sEvaCheckAlpha, split->overAlpha, n);
                memcpy(sEvaCheckUnder, under, n * sizeof(u16));
                sEvaCheckPending = 1;
            } else {
                last[e].small = small;
                last[e].noScrollOam = noScrollOam;   /* (the picture's, with small: else stale, 2026-12-14) */
                last[e].noBldySmall = small;
                last[e].noScroll = noScroll;
                memcpy(last[e].regs, ioA, sizeof(last[e].regs));
                __atomic_fetch_add(&sEvyFast, 1u, __ATOMIC_RELAXED);
                __atomic_fetch_add(&sCheckTicks[e], ClockNow() - checkStart, __ATOMIC_RELAXED);
                return 1;
            }
        }
    }
    /* (engine A: BLDALPHA alone changed, its picture's alphas over the 3D
     * set to the new EVA: sEvaMark) */
    if (e == 0 && last[e].valid && small != last[e].small && sEvaOk && last[e].vramValid &&
        SmallSignatureOf(e, split, gpuBg, gpuObjs, gpuCircle, rowsShown, SIG_NO_BLDALPHA, gpuSign, signMasked) ==
            last[e].noBldalpha &&
        EngineShownVramSignature(e, split->snapshot, gpuCircle != 0, gpuObjs != 0) == last[e].vram) {
        const u8 *ioA = split->snapshot ? sState[0].io : NitroPort_IoReg;
        u16 bldalpha = Rd16(ioA, 0x52);
        int eva = bldalpha & 31, evb = (bldalpha >> 8) & 31;
        int y, x, cpu = 0;

        eva = eva > 16 ? 16 : eva;
        evb = evb > 16 ? 16 : evb;
        for (y = 0; y < sEvaH && !cpu; y++) {
            cpu = sEvaCpuLine[y];
        }
        if (!cpu) {
            u8 *alpha = split->overAlpha;

            for (y = 0; y < sEvaH; y++) {
                const u8 *mark = sEvaMark + y * sEvaW;
                u8 *a = alpha + y * sEvaW;

                if (!sEvaMarkLine[y]) {
                    continue;
                }
                for (x = 0; x < sEvaW; x++) {
                    if (mark[x]) {
                        a[x] = (u8)eva;
                    }
                }
            }
            split->eva = eva;
            split->evb = evb;
            if (split->gpuBgLeftOut) {
                split->gpuBgEva = eva;
                split->gpuBgEvb = evb;
            }
            if (sEvaCheck < 0) {
                const char *v = getenv("PORT_EVA_CHECK");

                sEvaCheck = v != NULL && v[0] == '1';
            }
            if (sEvaCheck) {
                /* (drawn whole below too, and compared) */
                size_t n = (size_t)sEvaW * (size_t)sEvaH;

                memcpy(sEvaCheckOver, split->over, n * sizeof(u16));
                memcpy(sEvaCheckAlpha, split->overAlpha, n);
                memcpy(sEvaCheckUnder, under, n * sizeof(u16));
                sEvaCheckPending = 1;
            } else {
                if (sSnapFadeAt < 0) {
                    const char *v = getenv("PORT_SNAP_FADE");

                    sSnapFadeAt = v != NULL ? atoi(v) : 0;
                }
                if (sSnapFadeAt > 0 && ++sSnapFadeCount == (unsigned)sSnapFadeAt) {
                    NitroPort_Render2DWantSnap = 1;
                }
                last[e].small = small;
                last[e].noScrollOam = noScrollOam;   /* (the picture's, with small: else stale, 2026-12-14) */
                last[e].noScroll = noScroll;
                memcpy(last[e].regs, ioA, sizeof(last[e].regs));
                __atomic_fetch_add(&sEvaFast, 1u, __ATOMIC_RELAXED);
                __atomic_fetch_add(&sCheckTicks[e], ClockNow() - checkStart, __ATOMIC_RELAXED);
                return 1;
            }
        }
    }
    if (!last[e].valid || small != last[e].small) {
        if (e == 0 && last[e].valid) {
            /* (the [2dregs] lines, a diagnosis: engine A drawn again for
             * its registers; which of them changed, or none: then the
             * sprites, a circle or the canvas) */
            static unsigned told;
            const u8 *now = split->snapshot ? sState[0].io : NitroPort_IoReg;

            if (told < 600) {
                char line[200];
                size_t at = 0;
                int r;

                for (r = 0; r < (int)sizeof(last[e].regs) && at < sizeof(line) - 16; r += 2) {
                    if (Rd16(now, r) != Rd16(last[e].regs, r)) {
                        at += (size_t)snprintf(line + at, sizeof(line) - at, " %02x:%04x>%04x", r,
                                               (unsigned)Rd16(last[e].regs, r), (unsigned)Rd16(now, r));
                    }
                }
                told++;
                if (at) {
                    NitroPort_Log("[2dregs] A drawn again:%s", line);
                } else {
                    /* (which then: OAM entries, palette words; and whether
                     * the compositor drew the sprites) */
                    static u8 oamWas[0x400], plttWas[0x400];
                    const u8 *oamNow = split->snapshot ? sState[0].oam : NitroPort_Oam;
                    const u8 *plttNow = split->snapshot ? sState[0].pltt : NitroPort_Pltt;
                    int i, oamN = 0, bgPal = 0, objPal = 0;

                    for (i = 0; i < 0x400; i += 2) {
                        if (Rd16(plttNow, (u32)i) != Rd16(plttWas, (u32)i)) {
                            if (i < 0x200) {
                                bgPal++;
                            } else {
                                objPal++;
                            }
                        }
                    }
                    for (i = 0; i < 128; i++) {
                        if (memcmp(oamNow + i * 8, oamWas + i * 8, 6) != 0) {
                            if (oamN < 4 && at < sizeof(line) - 40) {
                                at += (size_t)snprintf(line + at, sizeof(line) - at, " #%d %04x %04x %04x>%04x %04x %04x",
                                                       i, Rd16(oamWas, (u32)i * 8u), Rd16(oamWas, (u32)i * 8u + 2u),
                                                       Rd16(oamWas, (u32)i * 8u + 4u), Rd16(oamNow, (u32)i * 8u),
                                                       Rd16(oamNow, (u32)i * 8u + 2u), Rd16(oamNow, (u32)i * 8u + 4u));
                            }
                            oamN++;
                        }
                    }
                    NitroPort_Log("[2dregs] A drawn again, no register: OAM entries %d, palette words BG %d OBJ %d; "
                                  "gpuObjs %d (asked %d, refused %d), circle %d, sign %d, bg %d;%s",
                                  oamN, bgPal, objPal, gpuObjs, split->gpuObjs, sGpuObjsRefused, gpuCircle, gpuSign,
                                  gpuBg, line);
                    memcpy(oamWas, oamNow, sizeof(oamWas));
                    memcpy(plttWas, plttNow, sizeof(plttWas));
                }
            }
        }
        last[e].small = small;
        last[e].noScroll = noScroll;
        last[e].noScrollOam = noScrollOam;
        last[e].mapHash = split->snapshot ? sState[e].mapHash : 0;
        last[e].vramObj = e == 0 && ObjLinesOn() && split->snapshot ? EngineObjVramSignature(0, 1) : 0;
        if (e == 0 && split->snapshot) {
            memcpy(last[e].pltt, sState[0].pltt, sizeof(last[e].pltt));
        }
        {
            const u8 *ioWhy = split->snapshot ? sState[0].io : NitroPort_IoReg;

            last[e].ioMore = Rd32(ioWhy, 0x240) ^ (Rd32(ioWhy, 0x244) * 3u) ^ (Rd16(ioWhy, 0x304) * 7u);
        }
        memcpy(last[e].oam, oamNow, sizeof(last[e].oam));
        last[e].noBldalpha = e == 0 ? SmallSignatureOf(e, split, gpuBg, gpuObjs, gpuCircle, rowsShown, SIG_NO_BLDALPHA,
                                                       gpuSign, signMasked)
                                    : 0;
        if (e == 0) {
            last[e].noBldy = SmallSignatureOf(e, split, gpuBg, gpuObjs, gpuCircle, rowsShown, SIG_NO_BLDY, gpuSign,
                                              signMasked);
            last[e].noBldySmall = small;
        }
        last[e].valid = 1;
        memcpy(last[e].regs, (split->snapshot ? sState[e].io : NitroPort_IoReg) + (e ? 0x1000 : 0),
               sizeof(last[e].regs));
        /* (engine B: all the VRAM it shows, noted for the scroll check above;
         * before the drawing, as below) */
        last[e].vramWhole = e == 1;
        if (e == 1) {
            last[e].vramAll = EngineShownVramSignature(e, split->snapshot, gpuCircle != 0, gpuObjs != 0);
        }
        /* (the VRAM noted now, as it's drawn, when that's quick: else the
         * next time, and drawn again then, to be sure. Before the drawing,
         * never after: the game goes on writing the VRAM on its own core
         * while the picture's drawn here, and what it writes after the
         * picture read it but before a note would be in the note and not
         * in the picture, never drawn. Noted after it for 2026-11-05's
         * rain check, the Underground's lower screen stayed black and the
         * battle's HP and EXP bars moved in jumps, on the 3DS) */
        CHECK_PART(6);
        last[e].vramValid = ShownVramSignature(e, split->snapshot, 1, gpuCircle != 0, 0, gpuObjs != 0, &vram);
        last[e].vram = vram;
        CHECK_PART(7);
        __atomic_fetch_add(&sChangedSmall[e], 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&sCheckTicks[e], ClockNow() - checkStart, __ATOMIC_RELAXED);
        {
            int checkW = sEvaW, checkH = sEvaH, checkEva = split->eva, checkEvb = split->evb;

            DrawChanged(engine, under, split, gpuBg, gpuObjs, gpuCircle, rowsShown, gpuSign, signMasked);
            if (e == 0 && sEvaCheckPending) {
                static unsigned checks, bad;
                int k, n = checkW * checkH, dOver = 0, dAlpha = 0, dUnder = 0, first = -1;

                sEvaCheckPending = 0;
                checks++;
                for (k = 0; k < n; k++) {
                    int d = 0;

                    if (sEvaCheckOver[k] != split->over[k]) {
                        dOver++, d = 1;
                    }
                    if (sEvaCheckAlpha[k] != split->overAlpha[k] &&
                        ((sEvaCheckOver[k] | split->over[k]) & OPAQUE)) {
                        dAlpha++, d = 1;
                    }
                    if (sEvaCheckUnder[k] != under[k]) {
                        dUnder++, d = 1;
                    }
                    if (d && first < 0) {
                        first = k;
                    }
                }
                if (checkW != sEvaW || checkH != sEvaH || checkEva != split->eva || checkEvb != split->evb) {
                    dOver += 1000000;
                }
                if (first >= 0 || dOver) {
                    bad++;
                }
                if (bad <= 40 && (first >= 0 || dOver)) {
                    NitroPort_Log("[evacheck] %u of %u differ: over %d, alpha %d, under %d; first at %d,%d: over %04x/%04x "
                                  "alpha %u/%u under %04x/%04x (fast/whole)",
                                  bad, checks, dOver, dAlpha, dUnder, first < 0 ? -1 : first % checkW,
                                  first < 0 ? -1 : first / checkW, first < 0 ? 0 : sEvaCheckOver[first],
                                  first < 0 ? 0 : split->over[first], first < 0 ? 0 : sEvaCheckAlpha[first],
                                  first < 0 ? 0 : split->overAlpha[first], first < 0 ? 0 : sEvaCheckUnder[first],
                                  first < 0 ? 0 : under[first]);
                } else if (checks % 10u == 1) {
                    NitroPort_Log("[evacheck] %u checked, %u differed", checks, bad);
                }
            }
        }
        return 1;
    }
    CHECK_PART(4);
    vram = EngineShownVramSignature(e, split->snapshot, gpuCircle != 0, gpuObjs != 0);
    CHECK_PART(5);
    __atomic_fetch_add(&sCheckTicks[e], ClockNow() - checkStart, __ATOMIC_RELAXED);
    if (last[e].vramValid && vram == last[e].vram) {
        return 0;
    }
    if (NitroPort_Render2DFast && e == 0 && ObjLinesOn() && split->snapshot && last[e].valid && last[e].vramValid &&
        gpuBg < 0 && !gpuObjs && !gpuCircle && gpuSign < 0 && !split->stretch && !sState[0].lines &&
        (split->height == 0 || split->height == H) && split->top == 0 &&
        BgDirtyLines(0, sState[0].io, last[e].regs, dirtyNow, last[e].pltt, sState[0].pltt, sLineMask[e],
                     split->width > W ? -split->origin : 0, split->width > W ? split->width - split->origin : W) &&
        ObjVramFollowed(Rd32(sState[0].io, 0), oamNow, last[e].oam, last[e].vramObj, sLineMask[e], &objVramNow)) {
        /* (the VRAM alone changed: the lines of the BGs' changed maps and
         * tiles and of the sprites showing changed parts drawn again, as
         * above; a battle's HP bar, its tiles rewritten as it moves, drew
         * all of the picture each time, 2026-12-14) */
        u8 *mark = sLineMask[e];
        int y, lo, hi;

        for (y = 0; y < H && !mark[y]; y++) {
        }
        lo = y;
        for (y = H - 1; y >= 0 && !mark[y]; y--) {
        }
        hi = y + 1;
        last[e].vram = vram;
        last[e].vramValid = 1;
        last[e].vramObj = objVramNow;
        last[e].noScrollOam = noScrollOam;
        if (lo >= hi) {
            return 0;
        }
        __atomic_fetch_add(&sChangedVram[e], 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&sObjLinesA, 1u, __ATOMIC_RELAXED);
        sLineLo[e] = lo;
        sLineHi[e] = hi;
        sLineMaskOn[e] = 1;
        NitroPort_Render2DPartial[e]++;
        DrawChanged(engine, under, split, gpuBg, gpuObjs, gpuCircle, rowsShown, gpuSign, signMasked);
        /* (the alphas' and BLDY's marks of the lines not drawn may not be
         * the picture's: the next change of those alone drawn whole; a
         * battle's start, 2026-12-14) */
        sEvaOk = 0;
        sEvyOk = 0;
        return 1;
    }
    __atomic_fetch_add(last[e].vramValid ? &sChangedVram[e] : &sChangedSmall[e], 1u, __ATOMIC_RELAXED);
    last[e].vram = vram;
    last[e].vramValid = 1;
    last[e].noScrollOam = noScrollOam;
    if (NitroPort_Render2DFast && e == 0 && ObjLinesOn() && split->snapshot) {
        last[e].vramObj = EngineObjVramSignature(0, 1);   /* (the picture's: else stale) */
    }
    DrawChanged(engine, under, split, gpuBg, gpuObjs, gpuCircle, rowsShown, gpuSign, signMasked);
    return 1;
}

/* (debug: PORT_2D_BENCH) A recording (NitroPort_Render2DRecStart's) played
 * through engine A here, each take and draw as recorded, timed with the
 * clock (NitroPort_Render2DSetClock): the PC's replay
 * (port/tools/render2d_replay) on the console itself, for its times. The
 * engine's registers, palettes, OAM and VRAM are the recording's after
 * (the caller's to put back). out: frames, drawn, pictures differing from
 * the recording's (from the first drawn whole), and the ticks of the takes,
 * checks and draws. */
void NitroPort_Render2DRecPlay(const uint8_t *data, size_t size, uint16_t *under, uint16_t *over, uint8_t *alpha,
                               NitroGpuObj *gpuObj, uint16_t *gpuAtlas, uint64_t out[6])
{
    unsigned char *const vram[3] = { NitroPort_BgVram, NitroPort_ObjVram, NitroPort_LcdcVram };
    static State2D take;
    static NitroRender2DSplit split;
    size_t at = 8;
    int synced = 0;
    uint64_t t;

    memset(out, 0, 6 * sizeof(out[0]));
    sDebugRedraw = 1;
    while (at + 8 <= size) {
        u32 type, n;
        const u8 *p;

        memcpy(&type, data + at, 4);
        memcpy(&n, data + at + 4, 4);
        p = data + at + 8;
        at += 8 + ((n + 3u) & ~3u);
        if (at > size) {
            break;
        }
        switch (type) {
        case REC_VRAM: {
            u32 k, off;

            memcpy(&k, p, 4);
            memcpy(&off, p + 4, 4);
            if (k < 3) {
                memcpy(vram[k] + off, p + 8, 256);
            }
            break;
        }
        case REC_TAKE:
            memcpy(&take, p, n < sizeof(take) ? n : sizeof(take));
            memcpy(NitroPort_IoReg, take.io, sizeof(take.io));
            memcpy(NitroPort_Pltt, take.pltt, sizeof(take.pltt));
            memcpy(NitroPort_Oam, take.oam, sizeof(take.oam));
            memcpy(sCircles[0], take.circles, sizeof(take.circles));
            sRecPlaySt = &take;
            {
                /* (the lines' registers: the recording's, as the take reads
                 * them; the live ones put back after) */
                int wasActive = NitroPort_LineRegs.active;

                NitroPort_LineRegs.active = 0;
                t = ClockNow();
                NitroPort_Render2DTakeState(0);
                out[3] += ClockNow() - t;
                NitroPort_LineRegs.active = wasActive;
                sState[0].lines = take.lines;
                if (take.lines) {
                    memcpy(sState[0].lineRegs, take.lineRegs, sizeof(take.lineRegs));
                }
            }
            sRecPlaySt = NULL;
            break;
        case REC_SPLIT:
            memcpy(&split, p, n < sizeof(split) ? n : sizeof(split));
            split.over = over;
            split.overAlpha = alpha;
            split.gpuObj = split.gpuObj != NULL ? gpuObj : NULL;
            split.gpuObjAtlas = split.gpuObjAtlas != NULL ? gpuAtlas : NULL;
            break;
        case REC_SPLIT + 16: {
            RecSplitExtra x;

            memset(&x, 0, sizeof(x));
            memcpy(&x, p, n < sizeof(x) ? n : sizeof(x));
            sSmoothObjs[0] = x.smoothObjs;
            memcpy(sOamMoveTold, x.oamMoveTold, sizeof(sOamMoveTold));
            memcpy(sOamMoveX, x.oamMoveX, sizeof(sOamMoveX));
            memcpy(sOamMoveY, x.oamMoveY, sizeof(sOamMoveY));
            memcpy(sBgFine, x.bgFine, sizeof(sBgFine));
            break;
        }
        case REC_RESULT: {
            RecResult r;
            uint64_t c0 = sCheckTicks[0], d0 = sDrawTicks[0];
            int drawn, w, h, bad;

            memset(&r, 0, sizeof(r));
            memcpy(&r, p, n < sizeof(r) ? n : sizeof(r));
            drawn = SplitIfChanged(0, under, &split);
            out[4] += sCheckTicks[0] - c0;
            out[5] += sDrawTicks[0] - d0;
            w = split.width > W ? split.width : W;
            h = split.height > H ? split.height : H;
            bad = synced && (drawn != (r.drawn & 1) || RecHash(under, (size_t)w * h * 2u) != r.underHash ||
                             RecHash(over, (size_t)w * h * 2u) != r.overHash ||
                             (r.alphaShown && RecAlphaHash(over, alpha, (size_t)w * h) != r.alphaHash));
            if ((r.drawn & 1) && !(r.drawn & 0x3E)) {
                synced = 1;
            }
            out[0]++;
            out[1] += (uint64_t)drawn;
            out[2] += (uint64_t)bad;
            break;
        }
        default:
            break;
        }
    }
    sDebugRedraw = 1;
}

unsigned NitroPort_Render2DMasterBright(int engine, int snapshot)
{
    const u8 *io = (snapshot ? sState[engine ? 1 : 0].io : NitroPort_IoReg) + (engine ? 0x1000 : 0);

    return Rd16(io, 0x6C);
}

void NitroPort_Render2DLineSpansNow(int toEdge, NitroLineSpans *out)
{
    int slices;

    out->on = 0;
    out->slices = 0;
    if (!NitroPort_LineRegs.active || sCircles[0][0].on || sCircles[0][1].on) {
        return;
    }
    out->on = LinesSpans((const u8(*)[NITRO_LINE_REGS])NitroPort_LineRegs.regs[0], toEdge != 0, out->lo, out->hi,
                         out->scroll, &slices);
    out->slices = out->on && slices;
}

/* (NitroPort_LineSpansHalfway) A frame's line's shown part as its hidden
 * widths, left and right: when it shows none, as hidden from the side
 * where the other frame's part doesn't reach the edge (shrunk away towards
 * the side it touches). 0 when that can't be told (the other frame's part
 * touching neither side). */
static int SpanSides(int lo, int hi, int otherLo, int otherHi, float *left, float *right)
{
    if (lo < hi) {
        *left = (float)lo;
        *right = (float)(W - hi);
        return 1;
    }
    if (otherLo >= otherHi || otherLo == 0) {
        *left = 0.0f;   /* (none either: all of it hidden) */
        *right = (float)W;
        return 1;
    }
    if (otherHi == W) {
        *left = (float)W;
        *right = 0.0f;
        return 1;
    }
    return 0;
}

#define SPANS_JUMP 128   /* (NitroPort_LineSpansHalfway: a line's scroll moved further, after's) */

void NitroPort_LineSpansHalfway(const NitroLineSpans *before, const NitroLineSpans *after, float scroll[192],
                                float lo[192], float hi[192])
{
    int y;

    for (y = 0; y < H; y++) {
        int sa = after->scroll[y] & 0x1FF, la = after->lo[y], ha = after->hi[y];

        scroll[y] = (float)(sa >= 256 ? sa - 512 : sa);
        lo[y] = (float)la;
        hi[y] = (float)ha;
        if (before == NULL || !before->on || !after->on) {
            continue;
        }
        {
            int sb = before->scroll[y] & 0x1FF, lb = before->lo[y], hb = before->hi[y];
            int d = ((sa - sb + 256) & 0x1FF) - 256;   /* (after's less before's, the shorter way round) */
            float mid, leftB, rightB, leftA, rightA, left, right;

            if (d > SPANS_JUMP || d < -SPANS_JUMP || !SpanSides(lb, hb, la, ha, &leftB, &rightB) ||
                !SpanSides(la, ha, lb, hb, &leftA, &rightA)) {
                continue;
            }
            mid = (float)(sb >= 256 ? sb - 512 : sb) + (float)d * 0.5f;
            if (mid >= 256.0f) {
                mid -= 512.0f;
            } else if (mid < -256.0f) {
                mid += 512.0f;
            }
            left = (leftB + leftA) * 0.5f;
            right = (rightB + rightA) * 0.5f;
            /* (a side hidden in one frame only: no further than the 3D,
             * moved halfway, leaves it uncovered. The grass's slices going
             * from 3 pixels one way to 29 the other: their 4 hidden on the
             * left halfway to none, 2 of them over the 3D moved 13 left.) */
            if (leftB == 0.0f || leftA == 0.0f) {
                float uncovered = mid < 0.0f ? -mid : 0.0f;

                left = left < uncovered ? left : uncovered;
            }
            if (rightB == 0.0f || rightA == 0.0f) {
                float uncovered = mid > 0.0f ? mid : 0.0f;

                right = right < uncovered ? right : uncovered;
            }
            scroll[y] = mid;
            lo[y] = left;
            hi[y] = (float)W - right > left ? (float)W - right : left;
        }
    }
}

int NitroPort_Render2DIfChanged(int engine, u16 *out)
{
    static struct { u32 signature; u32 images; int valid; int following; } last[2];
    int e = engine ? 1 : 0;
    u32 images = NitroPort_Gx3dImageCount();
    u32 dispcnt = Rd32(NitroPort_IoReg, 0);
    BOOL uses3D = e == 0 && (dispcnt & 0x0108) == 0x0108;   /* BG0 on, as 3D */
    u32 signature;

    if (uses3D && images != last[e].images) {
        /* New 3D: draw, and check the rest again once the 3D stops. */
        last[e].images = images;
        last[e].valid = 0;
        last[e].following = QUIET_3D_CALLS;
        NitroPort_Render2D(engine, out);
        return 1;
    }
    if (uses3D && last[e].following > 0) {
        last[e].following--;
        return 0;
    }
    signature = EngineSignature(e);
    if (last[e].valid && signature == last[e].signature) {
        return 0;
    }
    last[e].signature = signature;
    last[e].images = images;
    last[e].valid = 1;
    NitroPort_Render2D(engine, out);
    return 1;
}

/* Debug: the sub engine's OBJ state, as the title's ClAct Kyurem needs it:
 * the sub OAM entries (the ClAct's manager starts at 4), the sub DISPCNT
 * and its OBJ bit, and the sub OBJ VRAM. */
void NitroPort_Render2dDebugObj(void)
{
    const u8 *oam = NitroPort_Oam + 0x400;
    u32 dispcnt = Rd32(NitroPort_IoReg, 0x1000);
    unsigned i;

    NitroPort_Log("[subobj] enter");
    NitroPort_Log("[subobj] dispcnt %08lx obj %u mode %lu, oam %p objVram %p",
                  (unsigned long)dispcnt, (unsigned)((dispcnt >> 12) & 1u),
                  (unsigned long)(dispcnt & 7u), (const void *)oam,
                  (const void *)NitroPort_DbObjVram);
    for (i = 0; i < 20; i++) {
        NitroPort_Log("[subobj] %u %04x %04x %04x", i, Rd16(oam, i * 8),
                      Rd16(oam, i * 8 + 2), Rd16(oam, i * 8 + 4));
    }
}
