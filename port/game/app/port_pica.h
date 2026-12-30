/*
 * The 3DS program's GPU side, shared by port_gx3d_pica.c (the DS's
 * polygons) and port_compose_pica.c (the screens put together on the GPU).
 * Everything here runs on the GPU thread only.
 */
#ifndef PORT_PICA_H
#define PORT_PICA_H
#ifdef __3DS__
#include <3ds.h>

/* (main_3ds.c) PORT_NO_HIGH_CORES=1 in env.txt: the threads asked for on a
 * New 3DS's cores 2 and 3 go to core 0 instead (testing Rosalina's menu,
 * which froze the console) */
Thread Port_ThreadCreate(ThreadFunc entry, void *arg, size_t stack, int prio, int core, bool detached);
#ifndef PORT_THREAD_CREATE_REAL
#define threadCreate(entry, arg, stack, prio, core, detached) Port_ThreadCreate(entry, arg, stack, prio, core, detached)
#endif
#include <citro3d.h>
#include <nitro_port_gx3d.h>
#include <nitro_port_gx3d_vertex.h>
#include <nitro_port_render2d.h>

/* ---------------------------------------------------- the polygon drawer */

int NitroPort_PicaInit(void);
void NitroPort_PicaExit(void);
/* (the 3D's thread) The screens' pictures drawn by the GPU: each 256 x 256
 * RGB565 rows in linear memory (the DS's 192 rows at the top; topRight
 * NULL: the left for both eyes; bottom NULL: the lower screen left as it
 * is), the upper one placed at topX, topY, topW x topH of its 400 x 240,
 * the lower one over all of its 320 x 240; transferred and swapped. 0 if
 * it couldn't. */
/* The upper screen composed by the GPU (step 2): topLeft is then the 2D
 * behind the 3D (RGB565); over the 3D of each eye (raw3d[1] NULL: the
 * left's for both), linear premultiplied RGBA8 256 x 192 in the colour
 * buffer's byte order, moved left by scroll3d (BG0HOFS, 0-511); then over,
 * the 2D in front (the same format, NULL none); then the master
 * brightness (mbMode 1 brighter, 2 darker, by mbFactor / 16). */
/* (Black 2's place name sign, drawn by the GPU over the 2D in front:
 * NitroPort_Render2DObjSignGpu's quads) A quad of the sign's texture: its
 * DS place x0, y0 to x1, y1 (pixels) and its texels u0, v0 to u1, v1 there
 * (a flip: u1 < u0). */
typedef struct NitroPortSignQuad {
    short x0, y0, x1, y1, u0, v0, u1, v1;
} NitroPortSignQuad;
#define NITRO_PORT_SIGN_QUADS 128
typedef struct NitroPortSign {
    /* (its texture: 256 x 256 RGBA8, premultiplied, tiled as the pictures;
     * NULL: no sign) */
    const u32 *tex;
    int n;
    NitroPortSignQuad q[NITRO_PORT_SIGN_QUADS];
} NitroPortSign;

typedef struct NitroPortPresentCompose {
    const u32 *raw3d[2];
    /* (the GPU's read-back images they're copies of: the 3D drawn at twice
     * the size for them is used instead when it's still there) */
    const u32 *src3d[2];
    const u32 *over;
    int scroll3d;
    int mbMode, mbFactor;
    /* (raw3d and over 256 x 256, in the texture's tiled order as the
     * pictures are (NitroPort_PicaPresentSetTiled): read where they are,
     * without an upload's transfer) */
    int tiled;
    /* (every pixel of the 3D opaque: the 2D behind it isn't drawn) */
    int opaque3d;
    /* (raw3d not read back: the 3D only from its ring texture, src3d) */
    int ring3d;
    /* (the 2D behind the 3D all one colour, underColor (0xAABBGGRR, as the
     * texture shows it): no pass of its own, the 3D's pass blends over it) */
    int underUniform;
    u32 underColor;
    /* (the wider screen's sides of the 2D, or NULL: a 128 x 256 RGBA8
     * texture, tiled, columns 0-31 and 32-63 the 2D behind's left and right
     * bands, 64-127 the 2D in front's, premultiplied) */
    const u32 *sides;
    /* (BLDCNT's brightness effect on the 3D: 2 brighter, 3 darker, by evy
     * sixteenths; over the 3D's opaque pixels, as the DS does) */
    int tint3d, evy;
    /* (an H-blank effect: scroll3d on each of the 192 lines, when it
     * differs from line to line; else 0. The 3D drawn as strips, one for
     * each run of lines with one scroll: a field's door) */
    int scroll3dLines;
    short scroll3dLine[192];
    /* (the place name sign over the 2D in front, its quads in order; n 0 none) */
    NitroPortSign sign;
    /* (a weather's sprites, drawn by the GPU: their quads on the DS's 256
     * columns, back to front, before the sign; objsUnder: before the 2D in
     * front, behind it; objSides: those on the wider screen's sides, the
     * DS's x -32 to -1 and 256 to 287) */
    NitroPortSign objs, objSides;
    int objsUnder;
} NitroPortPresentCompose;
int NitroPort_PicaPresent(const u16 *topLeft, const u16 *topRight, const u16 *bottom, float topX, float topY,
                          float topW, float topH, const NitroPortPresentCompose *compose);
/* (on: the pictures given to NitroPort_PicaPresent are in the texture's
 * tiled order, rows from the bottom, as the upload's transfer wrote them:
 * the textures read them where they are, without a transfer) */
void NitroPort_PicaPresentSetTiled(int on);
/* (another thread) The screens as the GPU last drew them, copied by the
 * next present: RGB565, the framebuffers' layout (240-pixel columns, bottom
 * to top), the upper screen's left eye 240 x 400 then the lower 240 x 320.
 * 0 if no present came within timeoutMs. */
int NitroPort_PicaShot(const u16 **top, const u16 **bottom, int timeoutMs);
/* Whether NitroPort_PicaPresent can compose (its textures are there). */
int NitroPort_PicaPresentCanCompose(void);
/* (the display's thread) A display capture of the wider view is armed: the
 * next present keeps the screen as shown, for the capture's texture
 * (port_gx3d_pica.c, NitroPort_Gx3dNoteCapture). */
void NitroPort_PicaCaptureSnap(void);
/* The classic path: a 256x192 image of the scene, read back and handed to
 * the 2D renderer (NitroPort_Gx3dSubmitRGBA8). */
int NitroPort_PicaRender(const NitroGx3dScene *scene, unsigned *dropped);
/* The last scene's image, as read back (valid until the renderer has drawn
 * two more scenes: three image buffers, used in turn). For the GPU/CPU
 * comparison (PORT_GPU_AB, main_3ds.c). */
const uint32_t *NitroPort_PicaLastImage(void);
/* The last scene's depth/stencil words, read back beside the image (D24S8:
 * the depth low 24 bits, the stencil above), or NULL when the depth wasn't
 * read back (no edge marking and NitroPort_PicaAbDepth off). */
const uint32_t *NitroPort_PicaLastDepth(void);
/* PORT_GPU_AB: read back every scene's depth/stencil buffer too, so the
 * harness can compare the PICA's stored depths with the CPU rasterizer's. */
void NitroPort_PicaAbDepth(int on);
/* Log each new texture (PORT_GPU_AB's inspection: [tex] lines). */
void NitroPort_PicaTexLog(int on);
/* PORT_GPU_BATCHLOG: log each batch's screen box and W range ([pbat] lines),
 * for one texture (the given param) or every batch (0xFFFFFFFF). */
void NitroPort_PicaBatchLog(uint32_t tex);
/* PORT_GPU_SKIPTEX: leave the batches with this texture out of the draw. */
void NitroPort_PicaSkipTex(uint32_t tex);
void NitroPort_PicaTimes(u64 *build, u64 *wait, u64 *publish);
void NitroPort_PicaTextureStats(u32 *converted, u64 *texels, u64 *ticks);
/* The GPU command list's peak use (0-1) and the draws left out for want of
 * room in it, since last asked; NoteCmdUse after each C3D_FrameEnd. */
void NitroPort_PicaCmdStats(float *peak, unsigned *cut);
/* Edge marking: each outline pass draws only the triangles it needs (on:
 * `edges pruned`), or every one (off, the default: on a 3DS working them out
 * cost the CPU more than it saved the GPU). */
void NitroPort_PicaEdgePruning(int on);
/* Since last asked: the time working out those triangles (ms, each time),
 * how many times (and failed: every triangle drawn then), and the share of
 * the outline passes' triangles drawn in the moved passes (A) and the
 * outlines drawn (D), in percent. */
void NitroPort_PicaPruneStats(float *ms, unsigned *runs, unsigned *fails, float *a, float *d);
/* Edge marking: the left and right moved passes' buffers copied from the
 * screen's depth/stencil by the transfer engine (on, the default), or drawn
 * (off: `edges drawn`). */
void NitroPort_PicaEdgeCopy(int on);
/* For a frame, after its scene is prepared (edges: edge marking on this
 * frame): the directions (bits) whose edge buffers will be copied (the
 * caller doesn't fill those, and clears the screen's depth/stencil to the
 * edge buffers' value), or 0. */
unsigned NitroPort_PicaEdgeCopies(int edges);
/* The command list cut here, always (on a profiled frame: a part named
 * `part`, as NitroPort_PicaProfileMark). */
void NitroPort_PicaCut(const char *part);
/* The remaster's frames (port_compose_pica.c), built while the GPU draws
 * the one before: two command lists in turn (NitroPort_PicaFramesInit;
 * 0 if there's no memory for them). Open a frame's list; cut it (into a
 * GX command list, to the queue bound); close it (the mark: sFrame then).
 * Tell when a frame's queue runs, and when it's done (the textures it
 * drew may change then); wait: what waits for the frame running (a
 * texture it may read is about to change). */
int NitroPort_PicaFramesInit(void);
void NitroPort_PicaFramesFree(void);
void NitroPort_PicaFrameOpen(void);
void NitroPort_PicaFrameSplit(void);
u32 NitroPort_PicaFrameClose(void);
void NitroPort_PicaFrameRunning(u32 mark);
void NitroPort_PicaFrameDone(u32 mark);
void NitroPort_PicaGpuWait(void (*wait)(void));
/* A shader blob's DVLE (its shaders, in the order assembled), as libctru
 * lays them out (port_pica_abi.c: its enums are a different size from the
 * port's); NULL past the last. dvlb: a DVLB_s *. And libctru's DVLE_s's
 * size, for the log. */
void *NitroPort_PicaDvle(void *dvlb, unsigned index);
unsigned NitroPort_PicaDvleSize(void);
/* A C3D_FrameBuf in libctru's layout, likewise (16 bytes there, 24 in the
 * port: C3D_SetFrameBuf read the port's as garbage): a render target's
 * (a C3D_RenderTarget *) with another D24S8 depth/stencil buffer, into out
 * (outSize bytes: PICA_FRAMEBUF_BYTES is enough). Point at it as a
 * C3D_FrameBuf *; never read its fields past width and height. */
#define PICA_FRAMEBUF_BYTES 32
unsigned NitroPort_PicaFrameBufSize(void);
int NitroPort_PicaFrameBufWithDepth(void *out, unsigned outSize, const void *target, void *depth);
/* The same of buffers the caller has: RGBA8 (rgb565: RGB565) colour, D24S8
 * depth/stencil, width x height (the framebuffer's: 240 across a screen's
 * height). */
int NitroPort_PicaFrameBufMake(void *out, unsigned outSize, void *color, void *depth, unsigned width,
                               unsigned height, int rgb565);
/* (port_pica_abi.c) A render target's own D24S8 depth buffer and its rows, set
 * in libctru's layout of C3D_FrameBuf. */
int NitroPort_PicaTargetSetDepth(void *target, void *depth, unsigned height);
/* Where the display thread's drawing is (for the log when it hangs): the
 * stage set last (any thread sets one), and the last draw's first vertex,
 * count and the draws so far. */
void NitroPort_PicaStage(const char *stage);
const char *NitroPort_PicaStageNow(unsigned *first, unsigned *count, unsigned *draws);
/* GPU timings (port_compose_pica.c): on a profiled frame (one every five
 * seconds or so with a 3D scene), the command list is cut at each mark
 * and the GPU's completion of each part timed, into [gpu] log lines. A
 * mark names the part just drawn; nothing happens on other frames. The
 * display thread's. */
void NitroPort_PicaProfileMark(const char *part);
/* The memory left (both heaps), as a [perf] memory line. Any thread. */
void NitroPort_PicaLogMemory(void);
void NitroPort_PicaNoteCmdUse(void);
/* How 3D textures are sampled from now on: 0 nearest (as the DS), 1
 * bilinear, 2 sharp (each texel 2x2, then bilinear: as the remaster draws
 * the 2D). The compose path sets it from its filter. */
void NitroPort_PicaTextureFilter(int mode);
/* The remaster's look on the 3D (port_shadow.c): sun shadows on or off,
 * the colour grade on or off, and the sun: by the clock (the time of day,
 * as the game's), or fixed (degrees above the ground, and from the
 * screen's left, 0, towards its top, 90). */
void NitroPort_PicaLook(int shadows, int grade, int fixedSun, float elevation, float azimuth);
/* Debug only: submit and wait between shadow passes. Watchdog stages then
 * identify the outstanding GPU work, rather than the last CPU submission. */
void NitroPort_PicaShadowDebug(int enabled);
/* The parked sun shadow map's hunt (no longer on the options page: its
 * SUN SHADOWS is the shadows from the sprites, NitroPort_PicaGroundShadows;
 * the map stays parked): 0 leaves it parked; 1 the map from the
 * scene's own triangles only, nothing received; 2 the whole map (what only
 * casts, the cards turned to the sun), nothing received; 3 the receivers'
 * pass with the scene's own program (a constant shade); 4 with the
 * receivers' program; 5 the shadow map bound but its result not used; 6
 * used: the shadows, without texture unit 1 (no cut-outs); 7 all of it. */
void NitroPort_PicaShadowTest(int level);
/* The sun shadows (the options page's SUN SHADOWS: ON): each character
 * (on the game's round shadow) laid on the ground from it, to the screen's
 * lower right, drawn softly with its texture after the opaque polygons,
 * and its round shadow left out; no shadow map. The 3D thread. */
void NitroPort_PicaGroundShadows(int on);

/* The compose path: the scene's polygons drawn straight into a screen's
 * render target, between the 2D layers. */

/* Where the DS's screen goes on a 3DS screen: a rectangle in that screen's
 * pixels (x from the left, y from the top), on a screen width x height. */
typedef struct PicaRect {
    float x0, y0, x1, y1;
} PicaRect;

/* The vertex program's view matrix for polygons in the DS's clip space
 * (x and y in -w..w over the DS's screen), putting that screen at rect on a
 * rotated 240 x screenWidth render target. */
void NitroPort_PicaViewMatrix(C3D_Mtx *m, int screenWidth, int screenHeight, const PicaRect *rect);
/* The same for vertices given in the screen's pixels (x, y, z, 1). */
void NitroPort_PicaPixelMatrix(C3D_Mtx *m, int screenWidth, int screenHeight);
/* Set the vertex program's uniforms: the view matrix, and the stereoscopic
 * shift (strength in screen widths, signed for the eye; the convergence
 * distance in the DS's units of w). */
void NitroPort_PicaSetView(const C3D_Mtx *m, float strength, float convergence);
/* The vertex attribute layout (position, colour, texture coordinates) of
 * NitroGx3dGpuVertex, as the program takes it: a buffer of them bound. */
void NitroPort_PicaBindVertices(const void *vertices);

/* Prepare a scene's polygons for drawing (once per scene; a scene stays
 * prepared until the next): returns the triangle count, or -1. */
int NitroPort_PicaPrepareScene(const NitroGx3dScene *scene, unsigned *dropped);
/* (for the [hitch] lines) The last prepared scene's time: its triangles
 * into batches, their depths, the cache flushed (ticks); its triangles and
 * batches. */
void NitroPort_PicaPrepareSplit(u64 ticks[3], unsigned *triangles, unsigned *batches);
/* The time spent drawing the 3D scene's batches (NitroPort_PicaDrawScene),
 * and how many times, since the program started. */
void NitroPort_PicaDrawStats(u64 *ticks, unsigned *calls);
/* The prepared scene's preparing timed step by step, into the log. */
void NitroPort_PicaProfilePrepare(const NitroGx3dScene *scene);

typedef struct PicaView {
    C3D_FrameBuf *fb;        /* the screen's render target (colour, depth/stencil) */
    /* The same colour buffer with an edge marking depth/stencil buffer of
     * its own for each direction (left, right, up, down), each filled by
     * the caller with NitroPort_PicaEdgeClearValue before the scene is
     * drawn; NULL: no edge marking. */
    C3D_FrameBuf *edgeFb[4];
    int screenWidth, screenHeight;
    PicaRect rect;           /* where the DS's screen goes */
    float stereo;            /* the eye's shift, in screen widths (0: none) */
    float convergence;       /* the distance (w) at which there's no shift */
    int part;                /* PICA_DRAW_*: what of the scene to draw */
    /* the same frame's scene again (another part of the screen, its own
     * place: an H-blank effect's lines): its textures as they were checked
     * for the first */
    int again;
    /* only these of the framebuffer's pixels (C3D_SetScissor's left, top,
     * right, bottom: an H-blank effect's run of lines); 0: all of them */
    int scissor;
    u32 scissorRect[4];
    /* only the screen's rows bandTop .. bandBottom - 1 (band: an H-blank
     * effect's run of lines): the viewport just them, so the GPU clips the
     * polygons to them and draws nothing elsewhere (the scissor alone
     * still had each run's polygons gone through everywhere: a battle's
     * start took 62 ms of the GPU a frame, 2026-10-21) */
    int band, bandTop, bandBottom;
    /* the viewport only the framebuffer's first viewWidth x viewHeight
     * pixels, from its corner (a framebuffer that's a texture too, its
     * sides powers of two, bigger than the screen: an H-blank effect's 3D
     * drawn into it once, port_compose_pica.c's slices); 0: all of it */
    int viewWidth, viewHeight;
} PicaView;
/* What NitroPort_PicaDrawScene draws: all of it; or, for the smooth 3D
 * with the outlines (port_compose_pica.c), first the opaque polygons alone
 * into the 2x2 framebuffer, then (once that's scaled down into the
 * screen's) their depth and polygon IDs alone, their outlines and the
 * translucent polygons into the screen's own. */
enum {
    PICA_DRAW_ALL,
    PICA_DRAW_OPAQUE,
    PICA_DRAW_AFTER
};

/* Draw the prepared scene into view->fb (depth/stencil cleared by the
 * caller): the opaque polygons, their outlines (edge marking, when the
 * game has it on and view->edgeFb is given), the translucent ones. The
 * rear plane (the clear colour) is the caller's. */
void NitroPort_PicaDrawScene(const PicaView *view);
/* Whether the game has edge marking on, and what the edge marking
 * depth/stencil buffers are to be filled with first (D24S8: the farthest
 * depth, the rear plane's polygon ID). */
int NitroPort_PicaEdgeClearValue(u32 *value);
/* The prepared scene's rear plane: colour (RGB555), alpha 0-31, and
 * whether its pixels of alpha 1-30 blend (DISP3DCNT). */
void NitroPort_PicaRearPlane(uint16_t *color, unsigned *alpha);

/* ------------------------------------------------------- the compositor */

/* How the 2D pictures are scaled up (remaster.txt's filter setting). */
enum {
    COMPOSE_FILTER_SHARP,    /* each pixel 2x2 texels, then bilinear: the pixels as they are, edges a texel soft */
    COMPOSE_FILTER_NEAREST,  /* nearest: the pixels as they are, unevenly sized (1.25 times) */
    COMPOSE_FILTER_SMOOTH,   /* bilinear from the DS's pixels: blurry */
    COMPOSE_FILTER_SCALE2X   /* Scale2x (EPX), then bilinear: rounded diagonals */
};

/* What the screens are made of and how: see port_compose_pica.c. */
typedef struct ComposeConfig {
    int wide;                /* the upper screen's full width: the 2D's wider canvas and the 3D's wider view */
    int filter;              /* COMPOSE_FILTER_* */
    int stereo;              /* the 3D slider gives depth */
    float stereoStrength;    /* the shift at full slider, in screen widths */
    float convergence;       /* 0: worked out from each scene */
    int edges;               /* edge marking (the game's outlines) on the GPU: 1, or 2 with each pass
                              * only the polygons it needs (NitroPort_PicaEdgePruning), or 3 with all
                              * their moved passes drawn (NitroPort_PicaEdgeCopy off) */
    int smooth3d;            /* the upper screen drawn at twice the resolution each way and scaled
                              * down (no jagged edges): 0 never, 1 with the 3D slider up, 2 always
                              * (with the slider down the outlines go on at its own resolution) */
    int edges3d;             /* the outlines with the 3D slider up too (off by default: each eye's
                              * outlines cost as much as the rest of its 3D, and the depth makes the
                              * shapes stand apart anyway) */
    int flipV;               /* (if the 2D comes out upside down) */
    int filter3d;            /* the 3D's textures: 0 nearest (the DS's), 1 bilinear, 2 sharp (2x2, bilinear),
                              * 3 xbrz (2x by xBRZ, nearest), 4 xbrz smooth (bilinear) */
    int shadows;             /* sun shadows on the 3D */
    int shadowDebug;         /* waits between passes to locate a hardware hang */
    int grade;               /* the colour grade on the 3D's textures */
    int sunFixed;            /* the sun where sunElevation, sunAzimuth say, not by the clock */
    float sunElevation, sunAzimuth;   /* (degrees; NitroPort_PicaLook) */
} ComposeConfig;

int NitroPort_ComposeInit(const ComposeConfig *config);
void NitroPort_ComposeExit(void);
void NitroPort_ComposeSetSmooth3d(int smooth3d);

/* The 2D layers of an engine's picture: the drawer's working buffers
 * (owned by the compositor; one set per engine), filled by the 2D renderer
 * (NitroPort_Render2DSplit), then published: upscaled into a texture the
 * GPU draws from. Publishing is the drawer's work (on its own core). */
typedef struct ComposeLayers {
    uint16_t *under;         /* width x height */
    uint16_t *over;          /* width x 192 (when split.has3d) */
    uint8_t *overAlpha;      /* width x 192 */
    int width;               /* the picture's width: 256, or up to 320 (the wider upper screen), 400 (the field at the DS's pixel size) */
    /* its rows: 192, or NITRO_LOWERMENU_TALL_LINES (the lower screen as a
     * tall panel: nitro_port_lowermenu.h; the DS's width then) */
    int height;
    /* (the field at the DS's pixel size: NitroRender2DSplit.top) the DS's
     * line 0 at the picture's line top, the picture (width x height:
     * 400 x 240) at a pixel a pixel, the 3D on all its lines; else 0 */
    int top;
    /* (a battle's start on the wider field: NitroRender2DSplit.stretch)
     * the picture (the DS's 256 x 192) stretched over the whole screen,
     * the 3D at the screen's own size, its H-blank scrolls stretched too */
    int stretch;
    /* NitroRender2DSplit, as the 2D renderer filled it (declared in
     * nitro_port.h, which can't be included next to 3ds.h): the fields the
     * compositor needs, copied by the caller. */
    int has3d, scroll3d, tint3d, eva, evb, evy, masterBright, backdrop;
    /* (an H-blank effect) scroll3d on each of the 192 lines, when it
     * differs from line to line (the battles' start slides the 3D's lines
     * apart; a wavy screen) */
    int scroll3dLines;
    short scroll3dLine[192];
    /* (a battle's start: NitroRender2DSplit.gpuSpansOn) The H-blank effect's
     * windows left out of the picture: each line's part they show (spanLo to
     * spanHi - 1, the DS's x), the backdrop drawn by the compositor on the
     * rest of it, in front of the layers, with the 3D's lines as the frame
     * shown has them (NitroPort_ComposeNoteLines), halfway in an in-between
     * frame; else 0. */
    int gpuSpansOn;
    short spanLo[192], spanHi[192];
    int displayOff;          /* nothing drawn (the engine is off) */
    uint32_t stamp;          /* the V-blank count when the game's display state was read */
    /* A BG left out of the picture for the compositor to draw itself
     * (NitroRender2DSplit.gpuBgLeftOut: the field's weather), or -1: its
     * blending onto the 3D (eva, evb: 0-16), its scroll when the picture
     * was drawn (the 3D scene's are newer: NitroGx3dScene.bg_ofs), and its
     * picture's key (NitroPort_Render2DBgPicture made again when it
     * changes). */
    int gpuBg, gpuBgEva, gpuBgEvb, gpuBgHofs, gpuBgVofs;
    uint64_t gpuBgKey;
    /* (the drawer's) its picture (NitroPort_Render2DBgPicture: 256 x 256
     * RGBA5551), made as the game's state was read, when the key changed */
    const uint16_t *gpuBgPicture;
    /* A band of a BG's lines left out of the picture for the compositor to
     * draw itself over it (NitroRender2DSplit.gpuSignLeftOut: the place
     * name sign sliding in and out), or -1: its band's top line on the
     * canvas with its vertical scroll 0, its lines, its vertical scroll when
     * the picture was drawn (the frame's are noted: drawn moved up by that
     * of the frame shown, halfway in an in-between frame), its picture's
     * key, what its band shows (drawn only in a frame noted with the same:
     * NitroPort_Render2DSignNow), and (the drawer's) its picture
     * (NitroPort_Render2DSignPicture: width x gpuSignRows RGBA5551), made
     * when the key changed. */
    int gpuSign, gpuSignY, gpuSignRows, gpuSignVofs;
    uint64_t gpuSignKey;
    uint32_t gpuSignContent;
    const uint16_t *gpuSignPicture;
    /* Engine A's sprites left out of the picture for the compositor to draw
     * itself (NitroRender2DSplit.gpuObjsLeftOut: the HM cut-in's), or -1:
     * how many, and (the drawer's, as the game's state was read) what they
     * show and their pixels (NITRO_GPU_OBJ_ATLAS_W x _H RGBA5551). Drawn in
     * front of it all where the game had them in the frame shown
     * (NitroPort_ComposeNoteObjs), halfway in an in-between frame. */
    int gpuObjCount;
    const NitroGpuObj *gpuObj;
    const uint16_t *gpuObjAtlas;
    /* (a weather's: NitroPort_GpuSprites 2) Those sprites behind the place
     * name sign left out with them (gpuSign): drawn before it. */
    int gpuObjsUnderSign;
    /* (NitroRender2DSplit.gpuObjsUnder) Those sprites behind the layer in
     * front of the 3D (a weather's drops under the HM cut-in's band, or
     * under the text box): 1 + the priority they're behind, those of a
     * priority above it drawn before that layer (over the rest), the
     * others after it; 0 all after it. */
    int gpuObjsUnder;
    /* A circle fade left out of the picture for the compositor to draw
     * (NitroRender2DSplit.gpuCircleOn): its middle on the canvas, radius and
     * the colour outside it (RGB555), as the picture was drawn; drawn where
     * the game had it in the frame shown (NitroPort_ComposeNoteFrame),
     * halfway in an in-between frame. gpuCircle 2: a band of lines instead
     * (gpuCircleY to gpuCircleR - 1), the colour above and below it. 3: one
     * BG (gpuBg) in a band of lines, over the rest, the colour behind it;
     * in its columns gpuCircleX to gpuCircleRight - 1 only. */
    int gpuCircle, gpuCircleX, gpuCircleY, gpuCircleR, gpuCircleColor, gpuCircleRight;
} ComposeLayers;
/* Whether the compositor can draw a BG itself (its picture's textures
 * made: NitroRender2DSplit.gpuBgs). Any thread. */
int NitroPort_ComposeDrawsBgs(void);
/* Whether the compositor can draw a band of a BG itself as it scrolls (its
 * picture's textures made: NitroRender2DSplit.gpuSigns). Any thread. */
int NitroPort_ComposeDrawsSigns(void);
/* (the game's thread, each frame it hands over: after its V-blank work)
 * Engine A's BG scrolls in the frame of this V-blank count, with this many
 * SWAP_BUFFERS made (NitroPort_Gx3dSwapsMade): what a BG the compositor
 * draws itself is scrolled by with the 3D shown in it (a scene whose
 * swap_seq is that: the first frame after it, as the DS has it). */
void NitroPort_ComposeNoteBgOffsets(uint32_t stamp, uint32_t swaps, const int32_t fine[8], int sign,
                                    uint32_t signContent);
/* Whether the compositor can draw engine A's sprites itself (their
 * textures made: NitroRender2DSplit.gpuObjs). Any thread. */
int NitroPort_ComposeDrawsObjs(void);
/* (the game's thread, each frame it hands over, while its sprites are
 * drawn by the compositor) Engine A's sprites in the frame of this V-blank
 * count, with this many SWAP_BUFFERS made (NitroPort_Render2DObjPlaces): where they're drawn with a scene of
 * that stamp, and halfway to them in the in-between frame before. */
void NitroPort_ComposeNoteObjs(uint32_t stamp, uint32_t swaps, const NitroGpuObj *objs, int count);
/* (the game's thread, each frame it hands over) Engine A's master
 * brightness (its MASTER_BRIGHT register) and circle fade then
 * (NitroPort_Render2DCircleNow: on, or -1 when not drawn by the compositor;
 * its middle and radius), as NitroPort_ComposeNoteObjs. */
void NitroPort_ComposeNoteFrame(uint32_t stamp, uint32_t swaps, int bright, int on, int x, int y, int r);
/* (the game's thread, each frame it hands over, while a battle's start
 * plays in the field) Engine A's lines then (NitroPort_Render2DLineSpansNow:
 * the 3D's scroll and the windows' part on each), as NitroPort_ComposeNoteObjs:
 * an H-blank effect whose windows the compositor draws (ComposeLayers.
 * gpuSpansOn) is drawn so with a scene of that frame, halfway to them in
 * the in-between frame before it. */
void NitroPort_ComposeNoteLines(uint32_t stamp, uint32_t swaps, const NitroLineSpans *lines);
ComposeLayers *NitroPort_ComposeLayersOf(int engine);
/* Into the textures of the screen (0 upper, 1 lower) the engine is on. */
/* 0: no set free to publish into (one the GPU's drawing, one the frame
 * being built, the newest): draw it all again next time. */
int NitroPort_ComposePublish(int engine, int screen);
/* How many times each engine's layers have been published. */
uint32_t NitroPort_ComposePublished(int engine);

/* Draw and show whatever changed (new layers, a new scene, the slider,
 * the engines swapping screens): returns the screens drawn (bit 0 upper,
 * bit 1 lower), 0 if nothing was. scene: the newest 3D scene (prepared
 * here), or NULL. A new scene waits for the 2D it's shown with; flush:
 * not any longer (the next scene has come). Waits for the GPU. */
int NitroPort_ComposeFrame(const NitroGx3dScene *scene, uint32_t sceneSerial, int aOnTop,
                           float slider, int forced, int flush, int mid);
/* (its bits: the screens drawn, and when a wanted frame wasn't, why) */
#define COMPOSE_DRAWN_UPPER 1
#define COMPOSE_DRAWN_LOWER 2
#define COMPOSE_NO_BUFFER_UPPER 4   /* no LCD framebuffer of the screen's free: the next V-blank frees one, draw it again then */
#define COMPOSE_NO_BUFFER_LOWER 8
#define COMPOSE_MID_LATE 16         /* the in-between scene's V-blank has come: its scene's turn */
/* (mid: scene is the in-between scene of the scene of serial sceneSerial
 * (NitroPort_Gx3dMidOf), shown a V-blank before it; draw it first.) Whether
 * in-between scenes fit now, the slider and the screens as they are (60
 * frames a second: the GPU has 16.7 ms a frame; the 3D drawn more cheaply,
 * then off, while frames take longer: port_compose_pica.c auto_fps60). */
int NitroPort_ComposeWantsMid(float slider, int aOnTop);
/* The look (sun shadows and the colour grade, NitroPort_PicaLook) on or
 * off from the next frame drawn. Any thread (L + R + B). */
void NitroPort_ComposeLook(int on);
/* The options page's SUN SHADOWS (0 OFF, 1 ON), from the next frame:
 * NitroPort_PicaGroundShadows. Any thread. */
void NitroPort_ComposeSunShadows(int level);

/* Whether the lower screen was last drawn as the port's menu
 * (nitro_port_lowermenu.h): its touches go through the menu then, else to
 * the DS's screen filling the 3DS's. Any thread. */
int NitroPort_ComposeLowerMenuShown(void);
/* Whether that scene is waiting for its 2D (not drawn yet). */
int NitroPort_ComposeSceneWaiting(uint32_t sceneSerial);
/* For the [perf] line: frames drawn, the time building them (CPU) and the
 * GPU time waited for, publishing (upscaling) by the drawers, the V-blanks
 * from a scene's making to its showing (lag), of the 3D frames (timed)
 * how many were late, the scenes never shown (overtaken), and the frames
 * drawn in stereo. Counts since the start. */
typedef struct ComposeStats {
    u32 frames, published, timed, late, dropped, stereo;
    u32 underFills;          /* screens drawn whose picture behind the 3D was all one colour (the clear) */
    u32 smooth;              /* frames whose upper screen was drawn 2x2 (smooth3d) */
    u32 smoothHalf;          /* and 2x1 (60 frames a second while 2x2 doesn't fit) */
    u64 waitTicks;           /* the display thread waiting for the GPU (to finish the frame before) */
    u32 stereoEdges;         /* frames drawn in stereo with outlines (they're left out while they don't fit) */
    u32 midFrames;           /* frames of in-between scenes (60 frames a second) */
    u32 midLate;             /* of them, late for their V-blank (shown at their scene's, or left out) */
    u64 gpuTicks, cpuTicks, publishTicks;
    int lag;
} ComposeStats;
void NitroPort_ComposeStats(ComposeStats *stats);
/* The GPU still drawing a frame (it's given one and goes on with it while
 * the next is built): what draws on the screens itself waits for it. */
int NitroPort_ComposeGpuBusy(void);
/* A V-blank happened: the frames due go onto the LCD (the V-blank thread
 * calls this, each V-blank); and how many V-blanks there have been (any
 * thread). */
void NitroPort_ComposeVBlank(void);
/* Nothing put on the LCD while on (the HOME menu has the screens, or the
 * program is closing); the frames waiting are dropped. */
void NitroPort_ComposeHold(int on);
u32 NitroPort_ComposeVBlanks(void);
/* Engine A's 2D (the 3D's screen), for pairing a new scene with it: the
 * game offered a frame of it (stamp: the V-blank count), the drawer was
 * handed one, the drawer is done with one (published, or unchanged). */
void NitroPort_Compose2DOffered(u32 stamp);
void NitroPort_Compose2DHanded(u32 stamp);
void NitroPort_Compose2DDone(u32 stamp);
/* A screen's (0 upper, 1 lower) newest published picture is the game's as
 * of the frame at stamp: published then, or unchanged since (not when its
 * publish found no set free). For the lower menu's waits for a picture
 * made since (NitroPort_LowerMenuPanelShown, UpperLetGoShows). */
void NitroPort_Compose2DCurrent(int screen, u32 stamp);
#endif
#endif
