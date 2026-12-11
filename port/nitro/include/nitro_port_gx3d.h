/*
 * DS geometry-engine command capture. Renderer independent: these clipped,
 * screen-space triangles will also be the input to the future 3DS GPU path.
 * No game assets, NitroSDK headers or libctru are needed to consume a scene.
 */
#ifndef NITRO_PORT_GX3D_H
#define NITRO_PORT_GX3D_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NITRO_GX3D_WIDTH 256
#define NITRO_GX3D_HEIGHT 192
#define NITRO_GX3D_MAX_TRIANGLES 4096u
#define NITRO_GX3D_MAX_POLYGONS 2048u
#define NITRO_GX3D_MAX_VERTICES 6144u
/* Triangles kept for the sun shadows only (NitroGx3dScene.shadow_triangles). */
#define NITRO_GX3D_MAX_SHADOW_TRIANGLES 8192u

typedef struct NitroGx3dVertex {
    /* Projection-space homogeneous coordinates, signed 20.12 fixed point. */
    int32_t clip[4];
    /* Screen coordinates (16.8), depth 0..0xFFFFFF, reciprocal W for
     * perspective-correct interpolation, and texture S/T in 1/16 texel. */
    int32_t x, y;
    uint32_t depth;
    float inv_w, s, t;
    uint16_t color;               /* DS RGB555 */
} NitroGx3dVertex;

typedef struct NitroGx3dTriangle {
    NitroGx3dVertex v[3];
    uint32_t polygon_attr;
    uint32_t texture_param;
    uint32_t palette_base;
    /* The DS's drawing order key of the polygon it belongs to: bit 16 set
     * for a translucent polygon, then its bottom and top screen lines
     * ((bottom << 8) | top). See NitroPort_Gx3dDrawOrder. */
    uint32_t sort_key;
    /* (PIXEL PERFECT's sprites, port_gx3d_vertex.c) Which way the polygon
     * moves on the screen by a fraction of a pixel a frame, as the
     * in-between scenes found it (NITRO_GX3D_SOFT_X across, _Y down; 0:
     * still, a whole number of pixels, or not known): a sprite is placed on
     * half pixels that way, moving with the ground under it, instead of on
     * whole ones (where it fell behind the ground and caught up a pixel at
     * a time, a jiggle). */
    uint32_t soft;
} NitroGx3dTriangle;
/* (not the DS's: its POLYGON_ATTR leaves bits 30-31 unused) The polygon
 * is drawn at the screen's depth with the slider up, not shifted for the
 * eyes (NitroPort_Gx3dStereoFlat). */
#define NITRO_GX3D_ATTR_STEREO_FLAT (1u << 31)
#define NITRO_GX3D_SOFT_X 1u
#define NITRO_GX3D_SOFT_Y 2u

#define NITRO_GX3D_REGS_AT 0x320u
#define NITRO_GX3D_REGS_SIZE 0xA0u
/* (an Old 3DS: the GPU path, docs/gpu-vertex-plan.md) A vertex of the GPU
 * path: its clip coordinates (20.12, as the CPU path makes them), its
 * colour (RGB555, lit or COLOR's) and texture coordinates (1/16 texel,
 * through the texture matrix already). */
typedef struct NitroGx3dGpuSrc {
    int32_t clip[4];
    int32_t s, t;
    uint16_t color;
} NitroGx3dGpuSrc;
/* A draw of the GPU path: its vertices and triangles (indices into the
 * scene's gpu_verts), the polygons' state (as a batch's) and viewport. */
typedef struct NitroGx3dGpuDraw {
    int32_t viewport[4];
    uint32_t polygon_attr, texture_param, palette_base;
    uint32_t vfirst, vcount, ifirst, icount;
} NitroGx3dGpuDraw;
#define NITRO_GX3D_GPU_VERTS 12288u
#define NITRO_GX3D_GPU_INDICES 36864u
#define NITRO_GX3D_GPU_DRAWS 512u
/* Whether the geometry may put the polygons of long runs of plain opaque
 * ones on the GPU path (port_gx3d.c; set by the program each frame: an
 * Old 3DS, no sun shadows). */
extern volatile int NitroPort_Gx3dGpuVertices;

typedef struct NitroGx3dScene {
    uint32_t count, dropped, serial;
    /* W-buffer/Z-buffer mode belongs to the completed frame (SWAP_BUFFERS),
     * not to polygons submitted before the swap command. */
    uint32_t swap_param;
    /* The view's width this scene was made for (NitroPort_Gx3dSetWideView):
     * 256, or the screen's width when the view is wider. */
    uint32_t screen_width;
    /* And its height (NitroPort_Gx3dSetView): 192, or taller. */
    uint32_t screen_height;
    /* The projection matrix at its SWAP_BUFFERS (20.12, rows as the DS's:
     * clip = position x projection): the camera's, in the field, which
     * every polygon of the scene went through (sun shadows, port_shadow.c,
     * take the vertices back to the camera's space with it). */
    int32_t projection[16];
    /* When the game ended it: NitroPort_Gx3dStamp() at its SWAP_BUFFERS
     * (the platform's clock; the 3DS's counts V-blanks). */
    uint32_t stamp;
    /* The 3D's registers as the game had them at its SWAP_BUFFERS (on the
     * game's thread): DISP3DCNT, and 0x4000320-0x40003BF (the edge
     * colours, the alpha test, the clear colour and depth, the fog, the
     * toon table) at regs3d[offset - NITRO_GX3D_REGS_AT]. What draws the
     * scene later reads them here, not as they are by then (the game may
     * have changed them for its next scene). */
    uint32_t disp3dcnt;
    uint8_t regs3d[NITRO_GX3D_REGS_SIZE];
    /* And engine A's BG scrolls then (BG0-3's HOFS and VOFS, 0x4000010-
     * 0x400001F, as words of 9 bits): what a BG the compositor draws itself
     * is scrolled by in the frame with this 3D (NitroRender2DSplit.gpuBgs:
     * the field's weather). An in-between scene's: halfway, the shorter way
     * round the map, from the scene before's. (The game sets its scrolls
     * in the V-blank after the SWAP: these are a frame behind the 2D the
     * DS shows the scene with; the compositor has those, by stamp, and
     * these only when it hasn't.) */
    uint16_t bg_ofs[8];
    /* The stamp of the scene before an in-between scene's (its own stamp
     * is the newer scene's); a scene's own: its stamp. */
    uint32_t stamp_before;
    /* Which of the game's SWAP_BUFFERS it is (NitroPort_Gx3dSwapsMade then,
     * counting it), and for an in-between scene the scene before's: what
     * the game set as it made this scene shows from the next V-blank's
     * work, when NitroPort_Gx3dSwapsMade is this; that, not the V-blank
     * clock (stamp), says which frame's scrolls go with it (the game's
     * frames don't keep step with the 3DS's V-blanks). */
    uint32_t swap_seq, swap_seq_before;
    NitroGx3dTriangle triangles[NITRO_GX3D_MAX_TRIANGLES];
    /* With the sun shadows on (NitroPort_SunShadows), the opaque triangles
     * that aren't drawn but can still cast a shadow into the view: those
     * facing away from the camera (culled), and those outside the view's
     * sides or crossing them (whole, not clipped; a crossing one is also
     * among triangles, clipped), up to one and a half views beyond them,
     * in front of the camera. Their vertices' screen x and y are as
     * to_screen gives them (off the screen for most), the rest as in
     * triangles; sort_key 0. Kept apart (NITRO_GX3D_MAX_SHADOW_TRIANGLES
     * of them), made when the shadows are first turned on: NULL before,
     * with shadow_count 0 (most players never turn them on, and the 3DS's
     * memory is tight). */
    uint32_t shadow_count;
    NitroGx3dTriangle *shadow_triangles;
    /* The GPU path's (NitroPort_Gx3dGpuVertices): polygons whose clipping,
     * staging and drawing order are the GPU's, drawn before the opaque
     * batches; gpu_lost: polygons that didn't fit. The arrays are made the
     * first time it's on (NULL before, the counts 0). */
    uint32_t gpu_vcount, gpu_icount, gpu_dcount, gpu_lost;
    NitroGx3dGpuSrc *gpu_verts;
    uint16_t *gpu_indices;
    NitroGx3dGpuDraw *gpu_draws;
} NitroGx3dScene;

/* In-between scenes (60 frames a second in the field; port_gx3d.c): with
 * them on, each scene's polygons are kept as the game drew them (before
 * clipping), and at each SWAP_BUFFERS a scene halfway between the one
 * before and the new one is made, each polygon matched with the same one
 * of the scene before and its vertices halfway. On from the next
 * SWAP_BUFFERS (any thread); off by default, at no cost. */
void NitroPort_Gx3dSetInterpolation(int on);
int NitroPort_Gx3dInterpolation(void);
/* The newest in-between scene (between the newest scene and the one
 * before it), or NULL (off, the first scene, or too little in common: a
 * cut). matched/polygons: the newest scene's polygons placed halfway, of
 * all it has. The geometry thread's (single-threaded inspection: the PC
 * runner). */
const NitroGx3dScene *NitroPort_Gx3dMidScene(unsigned *matched, unsigned *polygons);
/* An acquired scene's in-between scene (between it and the scene before
 * it; made before it was published, with it), or NULL: as stable as the
 * scene, till it's released. */
const NitroGx3dScene *NitroPort_Gx3dMidOf(const NitroGx3dScene *scene);

/* Reset engine and scene state, without clearing the 2D registers. */
void NitroPort_Gx3dReset(void);

/* Direct opcode/register writes, or a 32-bit word of the packed GXFIFO.
 * The SDK direct-call interception and the port's DMA driver use these. */
void NitroPort_GxDirectWrite(int opcode, uint32_t value);
void NitroPort_GxFifoWord(uint32_t value);
/* Several GXFIFO words in a row (a DMA or CPU send to the FIFO). */
void NitroPort_GxFifoWords(const uint32_t *words, size_t count);

/* The completed display scene (published on SWAP_BUFFERS).
 * Legacy single-threaded inspection, for synthetic tests ONLY: never retain
 * this pointer across SWAP. The 3DS worker must acquire/release instead. */
const NitroGx3dScene *NitroPort_Gx3dScene(void);

/* `*serial` is the last scene consumed. Acquire returns NULL if no newer
 * scene is available. Only one scene consumer at a time (GPU on 3DS or PC
 * reference renderer); the pointer remains stable until Release. SWAP
 * never overwrites the acquired scene. No whole-scene copies are made. */
const NitroGx3dScene *NitroPort_Gx3dAcquireScene(uint32_t *serial);
void NitroPort_Gx3dReleaseScene(const NitroGx3dScene *scene);
/* Whether a scene newer than the one last acquired (its serial) is out: a
 * consumer that keeps the acquired scene (to draw it again) can tell when
 * to release it and acquire the next. */
int NitroPort_Gx3dNewerScene(uint32_t serial);
/* How many newer than that have been made (the newest takes the place of
 * any not yet taken). */
unsigned NitroPort_Gx3dNewerScenes(uint32_t serial);
/* The clock scenes are stamped with (NitroGx3dScene.stamp): weak, 0 unless
 * the platform has one. Called on the game's thread. */
uint32_t NitroPort_Gx3dStamp(void);
/* (the game's thread) How many SWAP_BUFFERS the game has made: a frame's
 * display state handed over with this many made goes with the scene whose
 * NitroGx3dScene.swap_seq it is. */
uint32_t NitroPort_Gx3dSwapsMade(void);

/* Every 2D BG0 drawer uses this RGB555|coverage interface. The PC fills it
 * via the software rasterizer; the 3DS GPU worker publishes its latest
 * completed RGBA8 transfer, converted to this 16-bit representation.
 * Acquire must be paired with Release after drawing the full frame. */
/* (the display thread, before acquiring the frame's image) The display
 * capture done by the next conversion of a scene's image, as it goes: A the
 * image over picture (port_render2d.c's capture, the 2D+3D source), blended
 * with srcB into dest by eva and evb (NitroPort_CaptureBlendPlan's).
 * NitroPort_Gx3dCaptureBlendDone, after acquiring: whether it was (a new
 * image was converted), and the request is dropped either way. */
void NitroPort_Gx3dSetCaptureBlend(uint16_t *dest, const uint16_t *srcB, const uint16_t *picture, uint32_t eva,
                                   uint32_t evb);
int NitroPort_Gx3dCaptureBlendDone(void);
/* A scene image's conversion (on acquiring it) shared with another thread:
 * start wakes that thread, which calls NitroPort_Gx3dConvertSplitRun (its
 * part), and wait waits for it to be done. NULL: all on the acquiring one. */
/* The sixteenths of the 3D image's conversion the display's thread keeps
 * when it is split (12: the other thread takes the last quarter). */
extern int NitroPort_Gx3dConvertSplitKeep;
void NitroPort_Gx3dSetConvertSplit(void (*start)(void), void (*wait)(void));
void NitroPort_Gx3dConvertSplitRun(void);
const uint16_t *NitroPort_Gx3dAcquireImage(void);
void NitroPort_Gx3dReleaseImage(const uint16_t *image);
int NitroPort_Gx3dPublishRGBA8(const uint32_t *image, size_t pixels);
/* Convert the 8-bit colour to 5 bits by rounding to the nearest level
 * instead of truncating (the DS truncates). A measurement switch for
 * comparing a capture against a reference, off by default. */
void NitroPort_Gx3dSetRound5(int on);
/* The combiner's product quantised to the DS's 6-bit internal precision
 * before the 5-bit output, instead of the PICA's 8-bit modulate. A
 * measurement switch for where the iso-lines fall, off by default. */
void NitroPort_Gx3dSetProduct6(int on);
/* The 8-bit product taken to 5 bits by round(v*31/255) rather than v>>3,
 * which recovers the DS's 5-bit modulate() (see port_gx3d_image.c). On by
 * default; 0 restores the plain truncation. */
void NitroPort_Gx3dSetScale5(int on);
/* The CPU rasterizer's image, as it is: RGB555 pixels and their 3D alpha
 * (0-31). The geometry thread publishes each scene's (3DS). */
int NitroPort_Gx3dPublishRGB555(const uint16_t *rgb555, const uint8_t *alpha);
/* The same with the right eye's picture after the left's (stereo 3D): the
 * left eye's at the usual place, the right's at +NITRO_GX3D_WIDTH *
 * NITRO_GX3D_HEIGHT. Without one, both eyes are the same. */
int NitroPort_Gx3dPublishRGB555Stereo(const uint16_t *rgb555, const uint8_t *alpha,
                                      const uint16_t *right, const uint8_t *rightAlpha);
/* Acquire must be paired with Release after drawing the full frame. eye 1
 * is the right one (a picture published without it is the same as the
 * left's). */
const uint16_t *NitroPort_Gx3dAcquireImageEye(int eye);
/* The GPU's image as it is (premultiplied RGBA8, the colour buffer's byte
 * order), for screens the GPU composes: NitroPort_Gx3dTakeRaw takes the
 * newest handed over (1), or keeps the one taken before (0); -1 when
 * there's none to take that way (outlined: the CPU converts it). Then
 * NitroPort_Gx3dRawCur gives each eye's; NitroPort_Gx3dConvertRawCur
 * converts it for a frame the CPU composes after all. */
int NitroPort_Gx3dTakeRaw(void);
const uint32_t *NitroPort_Gx3dRawCur(int eye);
/* The GPU's read-back image that NitroPort_Gx3dRawCur's is a copy of
 * (port_gx3d_pica.c finds its image drawn at twice the size by it). */
const uint32_t *NitroPort_Gx3dRawCurSource(int eye);
/* (on by default) An outlined image's outlines drawn on the GPU's image by
 * NitroPort_Gx3dTakeRaw, so the GPU composes it; off: converted and
 * composed by the CPU. */
void NitroPort_Gx3dSetRawEdges(int on);
/* (counts the images NitroPort_Gx3dTakeRaw took: the same number, the same
 * NitroPort_Gx3dRawCur pictures) */
uint32_t NitroPort_Gx3dRawCurGeneration(void);
/* (the GPU's renderer) The next image handed over is unread: its pixels
 * are in the GPU's VRAM alone, read back through readBack (on the GPU's
 * thread) only if the CPU converts it. NitroPort_Gx3dRawCurUnread: the
 * image NitroPort_Gx3dTakeRaw took is one (NitroPort_Gx3dRawCur's pixels
 * aren't it; NitroPort_Gx3dRawCurSource is its tag). */
void NitroPort_Gx3dSetNextUnread(int unread);
void NitroPort_Gx3dSetReadBack(int (*readBack)(const uint32_t *image));
int NitroPort_Gx3dRawCurUnread(void);
/* (the GPU's renderer) The next image handed over is an in-between
 * scene's, kept beside the scene's handed over after it; taken with it
 * (NitroPort_Gx3dRawCurMidSource: its tags, NULL without one;
 * NitroPort_Gx3dRawCurTakeMid: 1 once after a take that had one). */
void NitroPort_Gx3dSetNextMid(int mid);
const uint32_t *NitroPort_Gx3dRawCurMidSource(int eye);
int NitroPort_Gx3dRawCurTakeMid(void);
/* (the GPU's thread) Called between an in-between scene's drawing and its
 * scene's: the presents waiting go on the screens. */
void NitroPort_Gx3dSetBetweenScenes(void (*between)(void));
extern uint32_t NitroPort_Gx3dRawEdgeImages;
int NitroPort_Gx3dRawCurStereo(void);
void NitroPort_Gx3dConvertRawCur(void);

/* The in-between image (60 frames a second): the same interface, a ring of
 * its own, published with the scene's image and drawn on the V-blank
 * between game frames. Acquire must be paired with Release. */
int NitroPort_Gx3dPublishRGB555Mid(const uint16_t *rgb555, const uint8_t *alpha);
int NitroPort_Gx3dPublishRGB555MidStereo(const uint16_t *rgb555, const uint8_t *alpha,
                                         const uint16_t *right, const uint8_t *rightAlpha);
const uint16_t *NitroPort_Gx3dAcquireMidImage(void);
const uint16_t *NitroPort_Gx3dAcquireMidImageEye(int eye);
void NitroPort_Gx3dReleaseMidImage(const uint16_t *image);
const uint8_t *NitroPort_Gx3dMidImageAlpha(const uint16_t *image);
uint32_t NitroPort_Gx3dMidImageCount(void);

/* Edge marking (DISP3DCNT bit 5; see port_gx3d_edge.c): its registers. */
typedef struct NitroGx3dEdgeSetup {
    int enabled;             /* DISP3DCNT bit 5 */
    int antialias;           /* DISP3DCNT bit 4: outlines half blended */
    uint16_t colors[8];      /* EDGE_COLOR, by polygon ID / 8 (RGB555) */
    uint8_t clearId;         /* the rear plane's polygon ID (CLEAR_COLOR) */
    uint16_t clearColor;     /* its colour (RGB555) */
    uint8_t clearAlpha;      /* and alpha, 0-31 */
    uint32_t clearDepth;     /* its depth, 24 bits (CLEAR_DEPTH) */
} NitroGx3dEdgeSetup;
void NitroPort_Gx3dEdgeSetup(NitroGx3dEdgeSetup *setup);
/* The same from a scene's registers (NitroGx3dScene.disp3dcnt, regs3d). */
void NitroPort_Gx3dEdgeSetupFrom(NitroGx3dEdgeSetup *setup, uint32_t disp3dcnt, const uint8_t *regs3d);
/* Outline a finished image: image is RGB555 | 0x8000 (drawn), alpha 0-31
 * per pixel; depthId per pixel: depth (24 bits, smaller is nearer) | the
 * opaque polygon ID there << 24, or 64-127 or 255 for none (64-127: the
 * GPU path's last translucent ID). *translucent (if not NULL) is set if
 * an outline made a pixel partly transparent. Returns how many pixels it
 * outlined. */
unsigned NitroPort_Gx3dMarkEdges(uint16_t *image, uint8_t *alpha, const uint32_t *depthId,
                                 const NitroGx3dEdgeSetup *setup, int *translucent);
/* Images outlined (converted with edge marking on) and the pixels outlined
 * in them, so far (the [perf] line; both wrap round). */
void NitroPort_Gx3dEdgeStats(uint32_t *images, uint32_t *pixels);
/* How many pixels of depthId have an ID byte 128-254: none should (the
 * GPU path's depth/stencil buffer isn't read back as expected otherwise). */
unsigned NitroPort_Gx3dEdgeIdsUnexpected(const uint32_t *depthId);
/* Publish with edge marking: depthId as for NitroPort_Gx3dMarkEdges, in
 * the image's pixel order. */
int NitroPort_Gx3dPublishRGBA8Edges(const uint32_t *image, size_t pixels,
                                    const uint32_t *depthId, const NitroGx3dEdgeSetup *setup);
/* The 3D alpha (0-31) of each pixel of an acquired image, or NULL. On the
 * DS a 3D pixel with alpha 1-30 blends with the 2D layer under BG0. */
const uint8_t *NitroPort_Gx3dImageAlpha(const uint16_t *image);
/* Whether an acquired image has pixels of alpha 1-30 (worked out once,
 * when it's published). */
int NitroPort_Gx3dImageTranslucent(const uint16_t *image);
/* How many 3D images have been published or handed over: a new one when
 * it changes. (On the PC, images are drawn when acquired, so it changes
 * with the scene.) */
uint32_t NitroPort_Gx3dImageCount(void);
/* Hand a finished RGBA8 image (and its depth/IDs for edge marking, or
 * NULL) over without converting it: the next NitroPort_Gx3dAcquireImage
 * does (on the caller's core), as NitroPort_Gx3dPublishRGBA8Edges would.
 * The buffers are the caller's: not to be drawn into again while
 * NitroPort_Gx3dRawInUse says so (waiting, or being converted). A newer
 * image replaces one still waiting. */
int NitroPort_Gx3dSubmitRGBA8(const uint32_t *image, const uint32_t *depthId,
                              const NitroGx3dEdgeSetup *edges);
/* Both eyes' GPU images (the 3D slider up): the right eye's beside the left's. */
int NitroPort_Gx3dSubmitRGBA8Stereo(const uint32_t *image, const uint32_t *depthId,
                                    const NitroGx3dEdgeSetup *edges, const uint32_t *right,
                                    const uint32_t *rightDepth);
/* The convergence distance the stereo follows for a scene (in clip w; the
 * CPU rasterizer's, so the GPU's eyes converge where its would). */
float NitroPort_Gx3dFollowConvergence(const NitroGx3dScene *scene);
/* The GPU's stereo, fitted to the scene: with the slider at `slider` (0 to
 * 1), the eyes' strength that puts the scene's own near and far (the 5th
 * and 95th percentile of its perspective vertices' w) NITRO_GX3D_STEREO_SPAN
 * DS pixels apart at the full slider, converging at their middle
 * (*convergence); followed smoothly from scene to scene. The DS's cameras
 * see most scenes from far off with little depth between their near and
 * far, so a fixed strength left them flat. No vertex moves more than
 * NITRO_GX3D_STEREO_LIMIT of a half screen width (the vertex shader). */
#define NITRO_GX3D_STEREO_SPAN 8.0f
/* (the strength main_3ds.c sets at the full slider: the CPU rasterizer's
 * fixed one; the GPU's divides by it for the slider's position) */
#define NITRO_GX3D_STEREO_SLIDER_FULL 0.05f
#define NITRO_GX3D_STEREO_LIMIT (6.0f / 128.0f)
float NitroPort_Gx3dStereoFit(const NitroGx3dScene *scene, float slider, float *convergence);

int NitroPort_Gx3dRawInUse(const uint32_t *image);
/* Convert the image handed over, if there's one, now rather than when the
 * 3D is next drawn: for a drawer with a core of its own, between frames.
 * Returns 1 if it converted one. (By one thread at a time, as
 * NitroPort_Gx3dAcquireImage: the 3D screen's drawer.) */
int NitroPort_Gx3dConvertPending(void);

/* Debug-only PNG output for the newest finished RGB555|coverage image.
 * Pixel order is always DS screen order (top-to-bottom, left-to-right).
 * DumpLatest acquires/releases the shared image, so it is concurrency-safe.
 * Returns 1 for success, 0 for missing image or an I/O failure. */
int NitroPort_Gx3dWritePng(const char *path, const uint16_t *image);
int NitroPort_Gx3dDumpLatest(const char *path);

/* Update read-only GXSTAT, matrix and test registers. The FIFO executes
 * synchronously for now, so the FIFO-empty/under-half IRQ stays level-based. */
/* Brings the clip and vector matrix result registers (0x640, 0x680) up to
 * date; the SDK's G3X_GetClipMtx/G3X_GetVectorMtx call it first. */
void NitroPort_Gx3dSyncResults(void);
void NitroPort_Gx3dRefreshStatus(void);

/* A thread of its own for the geometry engine. The game's thread then
 * only decodes the commands and keeps a copy of the matrices (all the
 * game reads back); the thread does the vertices, lighting, clipping and
 * scenes. The platform starts the thread, which runs
 * NitroPort_Gx3dThreadMain until *running is 0 (then wake it), after
 * NitroPort_Gx3dStartThread and before any geometry command. */
typedef struct NitroGx3dThreadOps {
    void *context;
    void (*wait_worker)(void *context);   /* the thread sleeps until woken */
    void (*wake_worker)(void *context);
    void (*wait_producer)(void *context); /* the game's thread, the same */
    void (*wake_producer)(void *context);
    uint64_t (*ticks)(void *context);     /* a clock (optional): busy time */
    /* Never leave out a scene the thread is behind on: the game waits
     * instead (the same scenes as without the thread, for comparing). */
    int keep_every_scene;
} NitroGx3dThreadOps;
/* Who draws each published scene (the image ring, port_gx3d_image.c): with
 * no hook (the default), the thread that published it, at once; with one,
 * the hook is called instead (it wakes the drawing thread) and that thread
 * calls NitroPort_Gx3dDrawPublished, which draws the newest scene. */
void NitroPort_Gx3dSetSceneHook(void (*hook)(void));
void NitroPort_Gx3dDrawPublished(void);
void NitroPort_Gx3dStartThread(const NitroGx3dThreadOps *ops);
/* (with the geometry thread) A second stage for it on another thread: the
 * staging of each polygon (clipping, screen positions, culling, the
 * triangles stored), behind the vertices. wait sleeps the second stage's
 * thread until wake; that thread runs NitroPort_Gx3dStageBMain(running).
 * Without wait and wake (NULL), the geometry thread does the second stage's
 * jobs itself whenever it would wait (the replay's way). */
void NitroPort_Gx3dStartStageB(void (*wait)(void), void (*wake)(void));
void NitroPort_Gx3dStageBMain(const volatile int *running);
/* Where each thread last was (a freeze's report: which wait it's in):
 * 0 game, 1 geometry, 2 second stage, 3 the 3D's drawing, 4 display,
 * 5 engine B's helper, 6 conversion. */
extern const char *volatile NitroPort_Where[8];
#define NITRO_WHERE(i, s) (NitroPort_Where[(i)] = (s))
/* (the freeze's report) The 3D pipeline's counters. */
void NitroPort_Gx3dStateDump(void);
void NitroPort_Gx3dThreadMain(const volatile int *running);
/* Back to the caller's thread, once the thread has done what it was given
 * (then stop the thread). For a thread that couldn't be started, too. */
void NitroPort_Gx3dStopThread(void);
/* Hand the thread what has been written so far (once a frame). */
void NitroPort_Gx3dFlush(void);
/* The thread's busy time (in ticks), scenes finished, and scenes left out
 * because it was behind (the game never waits for it). */
void NitroPort_Gx3dThreadStats(uint64_t *busy, uint32_t *scenes, uint32_t *skipped);
/* The engine's time on the game thread per SWAP_BUFFERS (the scene's
 * build: its mid scene, publish and draw), in ms, cumulative: the [perf]
 * line's scene split. */
double NitroPort_Gx3dSwapMs(void);
/* The game's thread's time waiting for the geometry thread (its ring full,
 * or results it needs), in microseconds since the start. */
uint64_t NitroPort_Gx3dProducerWaitMicros(void);
/* How many times the thread has woken up to work (it sleeps whenever it has
 * done all it was handed), and its longest stretch of work, in ticks (both
 * for the [perf] line; the longest is reset when read). */
void NitroPort_Gx3dThreadWakeups(uint32_t *wakeups, uint64_t *longest);
/* Scenes left out as the same as the one before, word for word, while a
 * battle's start plays in the field (NitroPort_FieldEffect): counted on the
 * game's thread. */
uint32_t NitroPort_Gx3dSameScenesLeftOut(void);
/* The scene of mailbox serial `serial` (on the screen) stands for a later
 * frame too: the newest scene left out as the same as it (with the
 * geometry thread). Then 1, that scene's time (NitroGx3dScene.stamp) and
 * SWAP_BUFFERS count (swap_seq): the 2D the DS shows with that frame goes
 * with it, and that frame's brightness and scrolls. 0: none. */
int NitroPort_Gx3dSameAs(uint32_t serial, uint32_t *stamp, uint32_t *swapSeq);
/* A model's shape's display list (src, bytes) with only the polygons that
 * reach into a slab of its coordinates, lo <= x (axis 0), y (1) or z (2)
 * <= hi, into dst (dstBytes of room); the polygons kept are drawn the same,
 * bit for bit (what those left out leave behind is sent in their place).
 * Made once, not every scene (a map drawn again mirrored past the
 * scenery: the strip of it that can be seen). Its size in bytes; 0 if the
 * list can't be cut (or doesn't fit): draw the whole of it. */
uint32_t NitroPort_Gx3dTrimList(const void *src, uint32_t bytes, void *dst, uint32_t dstBytes,
                                int axis, int32_t lo, int32_t hi);
/* The same, with only the polygons that reach into xlo <= x <= xhi and
 * start (their lowest z) in zlo <= z < zhi (inside), or anywhere but
 * there (!inside): the two lists share no polygon, and have them all
 * between them (rows of a map drawn again two ways). 0 if it can't be cut
 * (or doesn't fit). */
uint32_t NitroPort_Gx3dTrimListRows(const void *src, uint32_t bytes, void *dst, uint32_t dstBytes,
                                    int32_t xlo, int32_t xhi, int32_t zlo, int32_t zhi, int inside);
/* A shape's display list read once (NULL if it can't be), for: */
typedef struct NitroGx3dListSurvey NitroGx3dListSurvey;
NitroGx3dListSurvey *NitroPort_Gx3dSurveyList(const void *src, uint32_t bytes);
void NitroPort_Gx3dFreeSurvey(NitroGx3dListSurvey *survey);
/* its polygons (a strip of them whole: a group), in the list's order: each
 * one's lowest and highest coordinates (x, y, z, then x, y, z) into box, up
 * to max of them; the count. With slopes, each one's way up too: bit 0 if
 * it slopes along x (its vertices at its lowest x all at one height, those
 * at its highest x all at another), bit 1 along z. */
uint32_t NitroPort_Gx3dSurveyGroups(const NitroGx3dListSurvey *survey, int32_t (*box)[6], uint8_t *slopes, uint32_t max);
/* Whether every vertex in it is in one of those groups (a list that isn't
 * read as such, its first vertex relative to one before it, isn't). */
int NitroPort_Gx3dSurveyAllGrouped(const NitroGx3dListSurvey *survey);
/* The list with only the groups keep[] says, by that numbering (those past
 * nkeep left out), drawn the same: a BEGIN_VTXS whose groups are all left
 * out goes with them, and the coordinates left-out ones leave owed are
 * sent only for a vertex relative to them, as its own. 0 if it doesn't fit
 * (nothing kept: one word of NOPs). With repeatable, whether the cut list
 * sent twice in a row draws the same twice (TEXCOORD, NORMAL and COLOR
 * each either not in it or set before its first vertex). */
uint32_t NitroPort_Gx3dSurveyTrim(const NitroGx3dListSurvey *survey, void *dst, uint32_t dstBytes,
                                  const uint8_t *keep, uint32_t nkeep, int *repeatable);
/* The list cut into runs, all of them in one pass: a run each stretch of
 * its groups one after another whose mark[] is the same (with the commands
 * between them), its own list drawing those groups as the whole list does
 * whichever of the runs before it were sent before it: its BEGIN_VTXS
 * (again, if it starts inside one), the COLOR, NORMAL and TEXCOORD set
 * before it (in the order they were last set: after the BEGIN_VTXS, a
 * NORMAL lit with the polygon's own lights), its first vertex as its own
 * coordinates if it's relative to one before, an END_VTXS after it. Then,
 * if the list sets any, a last run marked 0xFF, to be sent after whichever
 * were: the COLOR, NORMAL and TEXCOORD the whole list leaves set, in a
 * BEGIN_VTXS and END_VTXS of their own without a vertex (what's
 * sent after it takes them: a shape's list without its own colour takes
 * the one before's last). The runs' lists one after another in dst, each
 * one's bytes in sizes[] and its mark in runMark[]; the number of runs, 0
 * if they don't fit (dst, or more than maxRuns) or the list has commands
 * besides its lists of vertices, COLOR, NORMAL and TEXCOORD, or a vertex
 * in no group. */
uint32_t NitroPort_Gx3dSurveyRuns(const NitroGx3dListSurvey *survey, const uint8_t *mark, uint32_t nmark,
                                  void *dst, uint32_t dstBytes, uint32_t *sizes, uint8_t *runMark, uint32_t maxRuns);
/* The list with only the groups keep[] says (as NitroPort_Gx3dSurveyTrim
 * has them), each vertex sent as its own coordinates (VTX_16) moved: x
 * scaled by num/den about originX, then all moved by dx, dy, dz (the
 * list's units); the COLOR, NORMAL and TEXCOORD a trim sends before a
 * BEGIN_VTXS sent after it instead (a NORMAL lit with the polygon's own
 * lights). Its bytes; 0 if it doesn't fit, nothing is kept, or a vertex
 * lands outside 16 bits. (A piece of a map drawn elsewhere, or squeezed.) */
uint32_t NitroPort_Gx3dSurveyMoved(const NitroGx3dListSurvey *survey, void *dst, uint32_t dstBytes, const uint8_t *keep, uint32_t nkeep,
                                   int32_t originX, int32_t num, int32_t den, int32_t dx, int32_t dy, int32_t dz);
/* As NitroPort_Gx3dSurveyMoved, the kept groups turned instead: x and z a
 * quarter clockwise (seen from above, north up: east to south) turn times
 * about pivotX, pivotZ (their NORMALs with them), then moved dx, dy, dz. A
 * piece of a map placed where its own kind faces another way (a bank's
 * corner turned to meet another bank; never mirrored). Its bytes; 0 as
 * there. */
uint32_t NitroPort_Gx3dSurveyTurned(const NitroGx3dListSurvey *survey, void *dst, uint32_t dstBytes, const uint8_t *keep, uint32_t nkeep,
                                    unsigned turn, int32_t pivotX, int32_t pivotZ, int32_t dx, int32_t dy, int32_t dz);
/* An MTX_TRANS (x, y, z: as its parameters, fx32) packed for a display
 * list, into dst: its bytes (16), 0 if it doesn't fit. */
uint32_t NitroPort_Gx3dTranslateCommand(void *dst, uint32_t dstBytes, int32_t x, int32_t y, int32_t z);
/* (for the [perf] geometry's work line) The time the thread has spent
 * making in-between scenes (NitroPort_Gx3dSetInterpolation), in the ticks
 * of NitroGx3dThreadOps.ticks, of it matching their polygons with the
 * scene before's, and how many it left out, behind (ending a scene a
 * V-blank or more after the game did: rather than a scene left out
 * later), so far. */
void NitroPort_Gx3dMidWork(uint64_t *ticks, uint64_t *matchTicks, uint32_t *leftOut);
/* (the [perf] in-between matching line) The matching's time so far, in
 * its four parts (the order's pairs, the scene's motion, each polygon
 * again by where it is, one each), in NitroGx3dThreadOps.ticks; the
 * polygons matched, those searched for in the window, and the window's
 * places looked at. */
void NitroPort_Gx3dMatchWork(uint64_t part[4], uint32_t *polygons, uint32_t *searched, uint32_t *scanned);
/* Where the thread's time goes (for the [perf] geometry line): the time
 * spent ending scenes (the clock of NitroGx3dThreadOps.ticks), the
 * vertices and polygons sent, and of the vertices those in lists wholly out
 * of the view (not worked out). Counts as they are: for a log. */
void NitroPort_Gx3dThreadWork(uint64_t *swapTicks, uint32_t *vertices, uint32_t *polygons, uint32_t *skipped);
/* Whether a scene the game ended before its newest SWAP_BUFFERS may still
 * be read (the 3DS's GPU thread reads the texture VRAM as it draws one):
 * the geometry thread hasn't finished it, or the consumer is reading it or
 * hasn't taken it yet. Texture VRAM changed now would show in it. Never
 * without the geometry thread. */
int NitroPort_Gx3dEarlierSceneUnread(void);

/* Debugging (the PC runner's --gx-record): every call into the engine,
 * to replay it (tests/gx3d_replay.c). Types: 1 GXFIFO words, 3 a direct
 * command (opcode, value), 4 ClearStackError,
 * 5 SyncResults, 6 RefreshStatus, 7 Reset. */
typedef void (*NitroGx3dRecorder)(int type, const uint32_t *words, size_t count);
void NitroPort_Gx3dSetRecorder(NitroGx3dRecorder recorder);

/* A wider view, for a screen screenWidth DS pixels wide (the 3DS's upper
 * screen: 320, its 400 pixels at the size the 256 take up on it): the clip
 * x of every vertex is scaled by 256 / screenWidth before clipping, so the
 * picture shows more of the world at the sides, and the game's own box
 * tests pass what that shows. What was on screen stays where it was: the
 * display stretches the picture back by the same amount. 256 (the DS's
 * width) turns it off. Not in a viewport narrower than the screen. Takes
 * effect from the next command (with the geometry thread, at that point of
 * its stream); each scene says what it was made for (screen_width). */
void NitroPort_Gx3dSetWideView(int screenWidth);
/* (the game's thread) The polygons begun from now on drawn at the screen's
 * depth with the 3D slider up (on), as the 2D is, or shifted for the eyes
 * by their depth as usual (off). For 3D the game draws as part of its 2D:
 * the field's speech balloon's tail (src/ov036/talkmsgwin.c), polygons at
 * the camera's near plane, which stood far out of the screen, apart from
 * the balloon. In the command stream's order. */
void NitroPort_Gx3dStereoFlat(int on);
/* (any thread) The width wanted from the next scene on: the game's thread
 * applies it as a SWAP_BUFFERS is handed on, so a scene is all one view.
 * NitroPort_Gx3dWideViewWanted: the last asked for. */
void NitroPort_Gx3dRequestWideView(int screenWidth);
int NitroPort_Gx3dWideViewWanted(void);
/* (any thread) The width wanted from the next scene on: the game's thread
 * applies it as a SWAP_BUFFERS is handed on, so a scene is all one view.
 * NitroPort_Gx3dWideViewWanted: the last asked for. */
void NitroPort_Gx3dRequestWideView(int screenWidth);
int NitroPort_Gx3dWideViewWanted(void);
/* The same, and taller: y scaled by 192 / screenHeight (with the DS's
 * full-size viewport), the picture showing more of the world above and
 * below (the field at the DS's pixel size on the 3DS's whole 400 x 240
 * screen). 192 (the DS's height) turns that off. */
void NitroPort_Gx3dSetView(int screenWidth, int screenHeight);
/* (the display's thread) A display capture of a whole screen (256 x 192,
 * source A alone) made into dest, its VRAM: after NitroPort_PicaCaptureSnap,
 * the GPU's renderer draws a direct-colour 256 x 256 texture read from dest
 * from its own picture of the screen as it was shown, while dest's bytes
 * stay the capture's. Weak in port_render2d.c: nothing. */
void NitroPort_Gx3dNoteCapture(const void *dest);

/* GXSTAT's bit 15 is write-one-to-clear on the DS, and resetting it
 * also clears the single-entry projection stack pointer. */
void NitroPort_Gx3dClearStackError(void);

/* A command trace for chasing matrix drift ([gx3d] stack errors, w<=0
 * vertices): the next N matrix, begin/end, swap and vertex commands are
 * logged to log.txt as [gxtr] lines, with the stack levels and the
 * vertices' source and clip coordinates. 0 stops the trace. */
void NitroPort_Gx3dTrace(unsigned n);

/* PC reference output. Samples from virtual DS texture/palette VRAM banks.
 * Each pixel is RGB555|0x8000 when a 3D polygon covers it, otherwise zero.
 * The 2D BG0 compositor decides whether/how to display it. */
void NitroPort_Gx3dRasterize(uint16_t *rgba555, uint32_t *depth_out);
/* Internal PC handoff: rasterize the scene while the consumer owns its slot. */
void NitroPort_Gx3dRasterizeScene(const NitroGx3dScene *scene,
                                  uint16_t *rgba555, uint32_t *depth_out);
/* The same, also giving each pixel's 3D alpha (0-31) when alpha_out isn't NULL. */
void NitroPort_Gx3dRasterizeSceneAlpha(const NitroGx3dScene *scene, uint16_t *rgba555,
                                       uint8_t *alpha_out, uint32_t *depth_out);
/* The scene drawn for both eyes of a stereo screen: the left eye's picture
 * into left, the right's into right, shifted apart by strength (the 3D
 * slider's, around the scene's followed convergence distance). */
void NitroPort_Gx3dRasterizeSceneStereo(const NitroGx3dScene *scene, float strength,
                                        uint16_t *left, uint8_t *leftAlpha,
                                        uint16_t *right, uint8_t *rightAlpha);
/* The 3D slider's stereo strength (0: off), read by the geometry thread
 * when it draws each scene: the shift's coefficient, about 0.01 at the
 * slider's top (a pixel or so apart at the screen's middle). */
void NitroPort_Gx3dSetStereoStrength(float strength);

/* Use the PICA200 renderer for the scenes (the default; set 0 to keep the
 * CPU rasterizer, for comparing). */
void NitroPort_Gx3dSetGpu(int on);
/* The first scene held while on is drawn again and again, by both the GPU
 * and the CPU rasterizer, instead of the newest scenes (PORT_GPU_FREEZE:
 * the A/B harness, so a scene holds still while its textures animate). */
void NitroPort_Gx3dFreezeScene(int on);
/* Why the last scene's pixels were not drawn (since the last call): the
 * counts of pixels skipped as outside the triangle, behind the depth
 * buffer, of zero alpha, over a same-ID translucent pixel, and drawn. */
void NitroPort_Gx3dSkipStats(uint32_t *outside, uint32_t *depth, uint32_t *alpha,
                             uint32_t *transparent, uint32_t *drawn);
/* PORT_GPU_AB's pixel probe: the next rasterize records the last triangle
 * drawn at (x, y), and what it drew there (NitroPort_Gx3dRasterProbeRead:
 * the triangle's index in the scene, the pixel's RGB555, the interpolated
 * vertex colour, the sampled texel, the pixel's depth, and its alpha; the
 * triangle index is 0xFFFF when nothing drew there). */
void NitroPort_Gx3dRasterProbe(int x, int y);
void NitroPort_Gx3dRasterProbeRead(unsigned *tri, uint16_t *rgb, uint16_t *vcol,
                                   uint16_t *texel, uint32_t *depth, unsigned *alpha);
/* The texture and palette base of the triangle RasterProbeRead reports, so
 * a probed pixel can be traced to the texels it came from. */
void NitroPort_Gx3dRasterProbeTexture(uint32_t *texture_param, uint32_t *palette_base);

#ifdef __cplusplus
}
#endif
#endif
