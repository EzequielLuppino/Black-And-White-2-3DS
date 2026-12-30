/*
 * One image interface for DS BG0 on both machines. Two RGB555|coverage
 * images are published by the GPU worker (3DS) or the reference renderer
 * (PC). A short atomic lock manages readers and index publication; drawing
 * never waits for the GPU, and no published image is overwritten in use.
 *
 * On the 3DS the GPU thread hands its finished RGBA8 image over as it is
 * (NitroPort_Gx3dSubmitRGBA8), and whoever draws the 3D next converts it,
 * when it acquires the image: the 3D's screen drawer, on a core of its
 * own, rather than the GPU thread on the game's busy core. That drawer is
 * woken to convert it as soon as it's handed over, if it's free
 * (NitroPort_Gx3dConvertPending): not while the game waits for it to read
 * the display.
 */
#include <nitro_port_gx3d.h>
#include <string.h>
#include <nitro_port.h>
#include <nitro_port_gx3d_texture.h>
#include "port_platform.h"
#include <stdint.h>
#include <stddef.h>
#define PIXELS (NITRO_GX3D_WIDTH*NITRO_GX3D_HEIGHT)
/* Two pixels of an image, or of its alphas, written at once. */
typedef uint32_t PairWord __attribute__((may_alias,aligned(4)));
typedef uint16_t PairHalf __attribute__((may_alias,aligned(2)));
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the two-pixel stores below assume a little-endian machine"
#endif
static uint16_t sImages[2][2*PIXELS] __attribute__((aligned(4)));   /* (left eye, then right) */
static uint8_t sAlphas[2][2*PIXELS] __attribute__((aligned(4)));   /* 3D alpha 0-31 per pixel */
static uint8_t sTranslucent[2];      /* the image has pixels of alpha 1-30 */
/* The in-between image (60 frames a second): the same, its own ring of two,
 * published by the CPU rasterizer with the scene's and drawn on the V-blank
 * between game frames. */
static uint16_t sMidImages[2][2*PIXELS] __attribute__((aligned(4)));
static uint8_t sMidAlphas[2][2*PIXELS] __attribute__((aligned(4)));
static uint8_t sMidTranslucent[2];
static unsigned char sGate;
static int sPublished=-1,sReserved=-1,sReaders[2];
static int sMidPublished=-1,sMidReserved=-1,sMidReaders[2];
static uint32_t sPublishCount;   /* images published or handed over so far */
static uint32_t sMidCount;
/* A GPU image handed over, still to be converted, and the one being
 * converted (its buffers mustn't be drawn into meanwhile). */
static const uint32_t *sPending,*sPendingDepth,*sConverting;
/* (a stereo image from the GPU: the right eye's, beside the left's) */
static const uint32_t *sPendingRight,*sPendingRightDepth,*sConvertingRight;
/* (publish: the eye being converted, the right one into each image's
 * second half; and the right eye's own image and depth, NULL for one) */
static int sConvEye;
static const uint32_t *sPublishRight,*sPublishRightDepth;
static NitroGx3dEdgeSetup sPendingEdges;
static int sPendingHasEdges;
/* Images outlined, and pixels outlined (by whoever converts: one at a time). */
static uint32_t sEdgeImages;
static uint32_t sEdgePixels;   /* (wraps round: [perf] takes differences) */
/* A lower-priority GPU or same-priority drawer can own this gate.
 * Never busy-loop indefinitely on core 0: yield after a short spin. */
static void lock(void) {
    unsigned spins = 0;
    while (__atomic_test_and_set(&sGate, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&sGate, __ATOMIC_RELAXED)) {
            if (++spins >= 64u) {
                NitroPortPlatform_Sleep(50);
                spins = 0;
            }
        }
    }
}
static void unlock(void){__atomic_clear(&sGate,__ATOMIC_RELEASE);}
static int reserve(void) {
    int i,result=-1;
    lock();
    for(i=0;i<2;i++)if(i!=sPublished && i!=sReserved && !sReaders[i]){
        sReserved=result=i;break;
    }
    unlock();
    return result;
}
/* count: a new image (not one handed over before and counted then). */
static void finish(int index,int count) {
    lock();
    if(sReserved==index){
        sPublished=index;
        sReserved=-1;
        if(count)sPublishCount++;
    }
    unlock();
}
/* min(255, v * 255 / a) for every alpha a and colour value v: the 3DS's
 * CPU has no divide instruction, and a screen of translucent sparkles
 * took tens of milliseconds to convert with three divisions a pixel. */
static uint8_t sUnpremultiply[256][256];
/* round(v * 31 / 255), clamped: rgb555_of's scale5 conversion, likewise
 * tabled (three divides a pixel was most of the title's frame). */
static uint8_t sScale5Tbl[256];
static int sUnpremultiplyReady;
static void make_unpremultiply(void)
{
    unsigned a,v;
    for(a=1;a<256;a++)for(v=0;v<256;v++){
        unsigned x=v*255u/a;
        sUnpremultiply[a][v]=(uint8_t)(x>255u?255u:x);
    }
    for(v=0;v<256;v++){
        unsigned x=(v*31u+127u)/255u;
        sScale5Tbl[v]=(uint8_t)(x>31u?31u:x);
    }
    sUnpremultiplyReady=1;
}
/* PICA RGBA8 as the display transfer hands it back is a 32-bit pixel whose
 * little-endian bytes are alpha, blue, green, red: the colour buffer is
 * ABGR while a texture is RGBA. The title's Kyurem body, whose texel is DS
 * RGB555 7f77, comes back as the word BDDEFFFF -- alpha ff, blue ff, green
 * de, red bd -- and reads back as the DS's colour only in this order.
 * Reading the bytes as alpha, red, green, blue instead turned that navy
 * body brown while the textures themselves were right. */
#define RGB555(c) ((((c)>>27)&0x1Fu)|(((c)>>14)&0x3E0u)|(((c)>>1)&0x7C00u))
/* The 8-bit colour to 5, rounded to the nearest level instead of truncated
 * (NitroPort_Gx3dSetRound5): the DS's own conversion truncates, so this is a
 * measurement switch for comparing against a reference capture, not the
 * default. */
static int sRound5;
void NitroPort_Gx3dSetRound5(int on)
{
    sRound5 = on != 0;
}
/* The combiner's product quantised to the DS's internal 6-bit precision
 * before the 5-bit output (NitroPort_Gx3dSetProduct6): the DS's TEV works
 * in six bits (port_gx3d_raster.c's toon_entry6), the PICA in eight, so
 * this is a measurement switch for where the iso-lines fall. */
static int sProduct6;
void NitroPort_Gx3dSetProduct6(int on)
{
    sProduct6 = on != 0;
}
/* The 8-bit product taken to 5 bits by round(v*31/255) instead of v>>3
 * (NitroPort_Gx3dSetScale5): the DS's modulate() rounds a 5-bit product
 * ((t*v+15)/31), and the bit-replicated expansion the combiner multiplies
 * runs about 3% high (level 29 is 239, not 232), so dividing by 31 with
 * rounding recovers the DS's value; v>>3 divides by 32 and comes out a
 * level high. On by default. */
static int sScale5 = 1;
void NitroPort_Gx3dSetScale5(int on)
{
    sScale5 = on != 0;
}
static uint32_t rgb555_of(uint32_t c)
{
    unsigned r = (c >> 8) & 255u, g = (c >> 16) & 255u, b = (c >> 24) & 255u;
    unsigned r5, g5, b5;
    if (sScale5) {
        return (uint32_t)sScale5Tbl[b] | ((uint32_t)sScale5Tbl[g] << 5) | ((uint32_t)sScale5Tbl[r] << 10);
    }
    if (sProduct6) {
        /* the product at 6 bits, then to the 5-bit output */
        r = (r * 63u + 127u) / 255u;
        g = (g * 63u + 127u) / 255u;
        b = (b * 63u + 127u) / 255u;
        r5 = (r * 31u + 31u) / 63u;
        g5 = (g * 31u + 31u) / 63u;
        b5 = (b * 31u + 31u) / 63u;
        return b5 | (g5 << 5) | (r5 << 10);
    }
    if (sRound5) {
        r5 = (r + 4u) >> 3; if (r5 > 31u) r5 = 31u;
        g5 = (g + 4u) >> 3; if (g5 > 31u) g5 = 31u;
        b5 = (b + 4u) >> 3; if (b5 > 31u) b5 = 31u;
    } else {
        r5 = r >> 3; g5 = g >> 3; b5 = b >> 3;
    }
    return b5 | (g5 << 5) | (r5 << 10);
}
static int publish(const uint32_t *src,size_t pixels,const uint32_t *depthId,
                   const NitroGx3dEdgeSetup *edges,int count);
int NitroPort_Gx3dPublishRGBA8(const uint32_t *src,size_t pixels)
{
    return publish(src,pixels,NULL,NULL,1);
}
int NitroPort_Gx3dPublishRGBA8Edges(const uint32_t *src,size_t pixels,
                                    const uint32_t *depthId,const NitroGx3dEdgeSetup *edges)
{
    return publish(src,pixels,depthId,edges,1);
}
/* Images handed over without their pixels read back (the GPU composes
 * from its own copy in VRAM): the picture is asked for (the GPU's thread
 * reads it back, NitroPort_Gx3dSetReadBack's hook) only if the CPU has to
 * convert it after all. */
static int sNextUnread,sPendingUnread,sRawCurUnread;
static int (*sReadBack)(const uint32_t *image);
void NitroPort_Gx3dSetNextUnread(int unread)
{
    sNextUnread=unread;
}
void NitroPort_Gx3dSetReadBack(int (*readBack)(const uint32_t *image))
{
    sReadBack=readBack;
}
int NitroPort_Gx3dRawCurUnread(void)
{
    return sRawCurUnread;
}
/* (an unread image's pixels, now: 0 if they're gone) */
static int read_back(const uint32_t *image)
{
    return image && sReadBack && sReadBack(image);
}
/* In-between scenes on the GPU (60 frames a second): the halfway scene's
 * images, handed over just before their scene's (NitroPort_Gx3dSetNextMid),
 * kept beside it, and taken with it by NitroPort_Gx3dTakeRaw; shown the
 * V-blank before it. Always unread (composed from VRAM alone). */
static int sNextMid,sLastWasMid;
static const uint32_t *sPendingMid[2];
static const uint32_t *sRawCurMid[2];
static int sRawCurMidNew;
static void (*sBetweenScenes)(void);
void NitroPort_Gx3dSetBetweenScenes(void (*between)(void))
{
    sBetweenScenes=between;
}
void NitroPort_Gx3dSetNextMid(int mid)
{
    sNextMid=mid;
}
const uint32_t *NitroPort_Gx3dRawCurMidSource(int eye)
{
    return sRawCurMid[eye?1:0];
}
int NitroPort_Gx3dRawCurTakeMid(void)
{
    int r=sRawCurMidNew;
    sRawCurMidNew=0;
    return r;
}
int NitroPort_Gx3dSubmitRGBA8(const uint32_t *image,const uint32_t *depthId,
                              const NitroGx3dEdgeSetup *edges)
{
    if(!image)return 0;
    lock();
    sLastWasMid=sNextMid;
    if(sNextMid){
        sNextMid=0;
        sNextUnread=0;
        sPendingMid[0]=image;
        sPendingMid[1]=NULL;
        unlock();
        return 1;
    }
    sPendingUnread=sNextUnread;
    sNextUnread=0;
    /* A newer one replaces one still waiting: only the newest is shown. */
    sPending=image;
    sPendingDepth=depthId;
    sPendingRight=NULL;
    sPendingRightDepth=NULL;
    sPendingHasEdges=depthId && edges && edges->enabled;
    if(sPendingHasEdges)sPendingEdges=*edges;
    sPublishCount++;
    unlock();
    return 1;
}
/* Both eyes' images from the GPU (the slider up): converted together, the
 * right one into the image's second half. */
int NitroPort_Gx3dSubmitRGBA8Stereo(const uint32_t *image,const uint32_t *depthId,
                                    const NitroGx3dEdgeSetup *edges,
                                    const uint32_t *right,const uint32_t *rightDepth)
{
    if(!NitroPort_Gx3dSubmitRGBA8(image,depthId,edges))return 0;
    lock();
    if(sLastWasMid){
        sPendingMid[1]=right;
    }else{
        sPendingRight=right;
        sPendingRightDepth=sPendingHasEdges?rightDepth:NULL;
    }
    unlock();
    return 1;
}
/* The 3D slider's stereo strength, as the 3DS program sets it each frame
 * (in ten-thousandths: the ARM11's atomic loads and stores don't take
 * floats). */
static int sStereoStrength;
void NitroPort_Gx3dSetStereoStrength(float strength)
{
    __atomic_store_n(&sStereoStrength,(int)(strength*10000.0f),__ATOMIC_RELEASE);
}
static float stereo_strength(void)
{
    return (float)__atomic_load_n(&sStereoStrength,__ATOMIC_ACQUIRE)/10000.0f;
}
#ifdef __3DS__
/* Whether the PICA200 renderer is up (main_3ds.c initializes it; the
 * reference port's classic path, port_gx3d_pica.c). Weak: the program
 * without it compiles alone. */
__attribute__((weak)) void NitroPort_PicaSetStereo(float strength, float convergence)
{
    (void)strength;
    (void)convergence;
}
__attribute__((weak)) int NitroPort_PicaRender(const void *scene, unsigned *dropped)
{
    (void)scene;
    (void)dropped;
    return -1;
}
/* (a scene's vertices and batches made ahead of its NitroPort_PicaRender) */
__attribute__((weak)) void NitroPort_PicaPrepare(const void *scene)
{
    (void)scene;
}
__attribute__((weak)) void NitroPort_PicaPrepareAfter(const void *scene)
{
    (void)scene;
}

/* The GPU scene just drawn (main_3ds.c's PORT_GPU_AB compares it against
 * the CPU rasterizer's same scene; weak: nothing otherwise). */
__attribute__((weak)) void NitroPort_Gx3dGpuSceneAft(const void *scene, const uint32_t *image)
{
    (void)scene;
    (void)image;
}

extern const uint32_t *NitroPort_PicaLastImage(void);

/* Whether to use it (main_3ds.c sets it; PORT_GPU=0 keeps the CPU
 * rasterizer, for comparing). */
static int sGpuOn;

void NitroPort_Gx3dSetGpu(int on)
{
    __atomic_store_n(&sGpuOn, on != 0, __ATOMIC_RELAXED);
}

/* PORT_GPU_FREEZE=1 (main_3ds.c, the A/B harness): the first scene held
 * here is drawn again and again by both renderers, instead of the newest.
 * The game keeps running (its scenes are released as they come), so an
 * animated scene stays put while its textures keep changing: the GPU and
 * the CPU rasterizer then always draw the same polygons at the same time,
 * and their pictures can be compared without the animation's own motion. */
static NitroGx3dScene sFrozenScene;
static int sFrozenOn, sFrozenCopied;

void NitroPort_Gx3dFreezeScene(int on)
{
    __atomic_store_n(&sFrozenOn, on != 0, __ATOMIC_RELAXED);
}

/* The geometry thread rasterizes each scene as it publishes it (the weak
 * NitroPort_Gx3dScenePublished's strong override): the game thread then
 * never pays for the 3D, only for the conversion of a pending GPU image.
 * The rasterizer's textures are read as they are (the game writes them in
 * its V-blank work, as on the DS).
 *
 * With the PICA200 renderer up (and the 3D slider down: the GPU path
 * doesn't draw the two eyes yet), the scene goes to the GPU instead, and
 * the CPU rasterizer keeps the stereo and in-between scenes. */
/* (NitroPort_Gx3dSetSceneHook) Who draws a published scene: the
 * publishing thread itself (NULL), or another, woken by the hook. */
static void (*sSceneHook)(void);

void NitroPort_Gx3dSetSceneHook(void (*hook)(void))
{
    sSceneHook = hook;
}

/* (the [gpuflow] line) each step of a scene's way to the drawing */
unsigned NitroPort_Gx3dFlow[8];

void NitroPort_Gx3dScenePublished(void)
{
    NitroPort_Gx3dFlow[0]++;
    if (sSceneHook != NULL) {
        sSceneHook();
        return;
    }
    NitroPort_Gx3dDrawPublished();
}

void NitroPort_Gx3dDrawPublished(void)
{
    static uint16_t sRgb[NITRO_GX3D_WIDTH * NITRO_GX3D_HEIGHT];
    static uint8_t sAlpha[NITRO_GX3D_WIDTH * NITRO_GX3D_HEIGHT];
    static uint16_t sRightRgb[NITRO_GX3D_WIDTH * NITRO_GX3D_HEIGHT];
    static uint8_t sRightAlpha[NITRO_GX3D_WIDTH * NITRO_GX3D_HEIGHT];
    static uint16_t sMidRgb[NITRO_GX3D_WIDTH * NITRO_GX3D_HEIGHT];
    static uint8_t sMidAlpha[NITRO_GX3D_WIDTH * NITRO_GX3D_HEIGHT];
    static uint16_t sMidRightRgb[NITRO_GX3D_WIDTH * NITRO_GX3D_HEIGHT];
    static uint8_t sMidRightAlpha[NITRO_GX3D_WIDTH * NITRO_GX3D_HEIGHT];
    /* (the GPU's: the scene it drew last and with what slider, not drawn
     * again for the same picture. The 3D's drawing thread is woken for
     * each present as well as each scene; from 0 every call, the newest
     * scene was drawn again at every wake.) */
    static uint32_t sGpuDrawnSerial;
    static float sGpuDrawnStrength;
    float strength = stereo_strength();
    uint32_t serial = __atomic_load_n(&sGpuOn, __ATOMIC_RELAXED) && strength == sGpuDrawnStrength ? sGpuDrawnSerial : 0;
    const NitroGx3dScene *scene = NitroPort_Gx3dAcquireScene(&serial);

    NitroPort_Gx3dFlow[1]++;
    if (!scene) {
        NitroPort_Gx3dFlow[2]++;
        return;
    }
    if (strength != 0.0f) {
        NitroPort_Gx3dFlow[3]++;
    }
    if (!__atomic_load_n(&sGpuOn, __ATOMIC_RELAXED)) {
        NitroPort_Gx3dFlow[4]++;
    }
    if (__atomic_load_n(&sGpuOn, __ATOMIC_RELAXED)) {
        unsigned dropped = 0;
        const NitroGx3dScene *toDraw = scene;

        if (__atomic_load_n(&sFrozenOn, __ATOMIC_RELAXED)) {
            /* The first scene with real 3D (the boot's first scenes are
             * empty): the title's, once the game has got there. */
            if (!sFrozenCopied && scene->count > 2150u && scene->count < 2250u) {
                sFrozenScene = *scene;
                sFrozenCopied = 1;
                NitroPort_Log("[freeze] scene %lu copied (%u tris) and frozen (PORT_GPU_FREEZE)",
                              (unsigned long)scene->serial, scene->count);
            }
            toDraw = sFrozenCopied ? &sFrozenScene : scene;
        }
        NitroPort_Gx3dFlow[5]++;
        /* (the slider up: both eyes on the GPU too, converging where the
         * CPU rasterizer's would) */
        if (strength != 0.0f) {
            float convergence;
            float eyes = NitroPort_Gx3dStereoFit(toDraw, strength / NITRO_GX3D_STEREO_SLIDER_FULL, &convergence);

            NitroPort_PicaSetStereo(eyes, convergence);
        } else {
            NitroPort_PicaSetStereo(0.0f, 1.0f);
        }
        if (NitroPort_Gx3dInterpolation() && toDraw == scene) {
            /* The in-between scene first (shown the V-blank before the
             * scene), handed over beside it; the same eyes. */
            const NitroGx3dScene *mid = NitroPort_Gx3dMidOf(scene);
            unsigned midDropped = 0;

            if (mid != NULL) {
                /* (the scene prepared meanwhile, on another core where the
                 * program has one: NitroPort_PicaPrepare) */
                NitroPort_PicaPrepare(toDraw);
                NitroPort_Gx3dSetNextMid(1);
                if (NitroPort_PicaRender(mid, &midDropped) < 0) {
                    NitroPort_Gx3dSetNextMid(0);
                }
                /* (a present waiting, put on the screens before the scene
                 * itself is drawn: back to back, the two scenes kept this
                 * thread long enough for presents to be replaced) */
                if (sBetweenScenes != NULL) {
                    /* (the scene's vertices made here, while the GPU draws
                     * the in-between scene: the present then waits less) */
                    NitroPort_PicaPrepareAfter(toDraw);
                    sBetweenScenes();
                }
            }
        }
        if (NitroPort_PicaRender(toDraw, &dropped) >= 0) {
            NitroPort_Gx3dFlow[6]++;
            sGpuDrawnSerial = serial;
            sGpuDrawnStrength = strength;
            NitroPort_Gx3dGpuSceneAft(toDraw, NitroPort_PicaLastImage());
            NitroPort_Gx3dReleaseScene(scene);
            return;
        }
    }
    {
        /* (diagnostic) the CPU rasterizer's time and the pixels' fates,
         * averaged over each 64 scenes, logged every 256 */
        static unsigned sTimed;
        static uint64_t sTicks;

        if (sTimed % 64 == 0) {
            sTicks = NitroPortPlatform_Nanoseconds();
        }
        if (strength != 0.0f) {
            NitroPort_Gx3dRasterizeSceneStereo(scene, strength, sRgb, sAlpha, sRightRgb, sRightAlpha);
            NitroPort_Gx3dPublishRGB555Stereo(sRgb, sAlpha, sRightRgb, sRightAlpha);
        } else {
            NitroPort_Gx3dRasterizeSceneAlpha(scene, sRgb, sAlpha, NULL);
            NitroPort_Gx3dPublishRGB555(sRgb, sAlpha);
        }
        /* (60 frames a second: the scene halfway back to the one before,
         * drawn on the V-blank between game frames; none for the first
         * scene, a cut, or with the interpolation off) */
        {
            const NitroGx3dScene *mid = NitroPort_Gx3dMidOf(scene);

            if (mid != NULL && mid != scene) {
                if (strength != 0.0f) {
                    NitroPort_Gx3dRasterizeSceneStereo(mid, strength, sMidRgb, sMidAlpha, sMidRightRgb,
                                                       sMidRightAlpha);
                    NitroPort_Gx3dPublishRGB555MidStereo(sMidRgb, sMidAlpha, sMidRightRgb, sMidRightAlpha);
                } else {
                    NitroPort_Gx3dRasterizeSceneAlpha(mid, sMidRgb, sMidAlpha, NULL);
                    NitroPort_Gx3dPublishRGB555Mid(sMidRgb, sMidAlpha);
                }
            }
        }
        NitroPort_Gx3dReleaseScene(scene);
        if (sTimed % 64 == 63) {
            extern unsigned char NitroPort_IoReg[];
            uint32_t outside, depth, alpha, transparent, drawn;

            NitroPort_Gx3dSkipStats(&outside, &depth, &alpha, &transparent, &drawn);
            NitroPort_Log("[swrast] %u tris, %.0f ms avg over 64; pixels: %u drawn, %u outside, %u depth, "
                          "%u alpha0, %u transl",
                          scene->count, (double)(NitroPortPlatform_Nanoseconds() - sTicks) / 64e6, drawn, outside,
                          depth, alpha, transparent);
            if ((sTimed / 64) % 4 == 3) {
                NitroPort_Log("[swdbg] swap %08lx clear %08lx clearD %04x fog %04x disp3d %04x",
                              (unsigned long)scene->swap_param,
                              (unsigned long)(NitroPort_IoReg[0x350] | (NitroPort_IoReg[0x351] << 8) |
                                              (NitroPort_IoReg[0x352] << 16) | (NitroPort_IoReg[0x353] << 24)),
                              NitroPort_IoReg[0x354] | (NitroPort_IoReg[0x355] << 8),
                              NitroPort_IoReg[0x358] | (NitroPort_IoReg[0x359] << 8),
                              NitroPort_IoReg[0x60] | (NitroPort_IoReg[0x61] << 8));
                if (scene->count != 0) {
                    const NitroGx3dTriangle *t = &scene->triangles[0];

                    NitroPort_Log("[swdbg] t0 attr %08lx tex %08lx pltt %08lx "
                                  "v %d,%d d%u c%04x | %d,%d d%u c%04x | %d,%d d%u c%04x",
                                  (unsigned long)t->polygon_attr, (unsigned long)t->texture_param,
                                  (unsigned long)t->palette_base,
                                  t->v[0].x, t->v[0].y, t->v[0].depth, t->v[0].color,
                                  t->v[1].x, t->v[1].y, t->v[1].depth, t->v[1].color,
                                  t->v[2].x, t->v[2].y, t->v[2].depth, t->v[2].color);
                }
            }
        }
        sTimed++;
    }
    {
        /* (diagnostic) which texture formats the scene's polygons use */
        static unsigned sScenes;
        static unsigned sFmts[8];
        static unsigned s3dLits;
        unsigned i;

        for (i = 0; i < scene->count; i++) {
            sFmts[NitroPort_Gx3dTexFormat(scene->triangles[i].texture_param) & 7u]++;
        }
        for (i = 0; i < NITRO_GX3D_WIDTH * NITRO_GX3D_HEIGHT; i++) {
            s3dLits += sRgb[i] != 0;
        }
        if ((sScenes++ & 63u) == 0) {
            extern unsigned char NitroPort_IoReg[];
            extern unsigned char NitroPort_LcdcVram[];

            NitroPort_Log("[sw3d] lit %u clear %08lx", s3dLits,
                          (unsigned long)(NitroPort_IoReg[0x350] | (NitroPort_IoReg[0x351] << 8) |
                                          (NitroPort_IoReg[0x352] << 16) | (NitroPort_IoReg[0x353] << 24)));
            NitroPort_Log("[swtex] fmts %u %u %u %u %u %u %u %u (of %u tris)",
                          sFmts[0], sFmts[1], sFmts[2], sFmts[3],
                          sFmts[4], sFmts[5], sFmts[6], sFmts[7], scene->count);
            if (scene->count != 0) {
                const NitroGx3dTriangle *tri = &scene->triangles[0];

                NitroPort_Log("[swtex] t0 texparam %08lx pltt %08lx",
                              (unsigned long)tri->texture_param, (unsigned long)tri->palette_base);
                {
                    unsigned vramcnt = NitroPort_IoReg[0x240] | (NitroPort_IoReg[0x241] << 8) |
                                       (NitroPort_IoReg[0x242] << 16) | (NitroPort_IoReg[0x243] << 24);
                    unsigned vramcntE = NitroPort_IoReg[0x244] | (NitroPort_IoReg[0x245] << 8) |
                                        (NitroPort_IoReg[0x246] << 16);
                    const unsigned char *tex = NitroPort_LcdcVram + ((tri->texture_param & 0xffffu) << 3);
                    const u16 *pal = (const u16 *)(NitroPort_LcdcVram + 0x80000 +
                                                   (tri->palette_base & 0x1fffu) * 16u);

                    NitroPort_Log("[swtex] vramcnt %08x EFG %06x tex %02x %02x %02x %02x %02x %02x %02x %02x "
                                  "pal %04x %04x %04x %04x %04x %04x %04x %04x",
                                  vramcnt, vramcntE, tex[0], tex[1], tex[2], tex[3],
                                  tex[4], tex[5], tex[6], tex[7],
                                  pal[0], pal[1], pal[2], pal[3], pal[4], pal[5], pal[6], pal[7]);
                }
            }
        }
    }
}
#endif
int NitroPort_Gx3dRawInUse(const uint32_t *image)
{
    int used;
    lock();
    used=image==sPending || image==sConverting || image==sPendingRight || image==sConvertingRight;
    unlock();
    return used;
}
/* The GPU's image as it is, for the screens composed by the GPU
 * (NitroPort_Gx3dTakeRaw): the newest handed over, copied here, so the
 * GPU's slot is free again at once; and whether it's been converted too
 * (for a frame composed by the CPU after all, NitroPort_Gx3dConvertRawCur). */
static uint32_t sRawCur[2][PIXELS] __attribute__((aligned(8)));
static int sRawCurValid,sRawCurStereo,sRawCurConverted,sRawCurOutlined;
static uint32_t sRawCurGen;   /* (a new image taken: what the presents' copies of it are tagged with) */
uint32_t NitroPort_Gx3dRawCurGeneration(void)
{
    return sRawCurGen;
}
/* (PORT_RAW_EDGES=0, debug builds, or "rawedges 0": an outlined image
 * converted by the CPU, as before, and the screen composed by it) */
static int sRawEdges=1;
void NitroPort_Gx3dSetRawEdges(int on)
{
    __atomic_store_n(&sRawEdges,on!=0,__ATOMIC_RELAXED);
}
uint32_t NitroPort_Gx3dRawEdgeImages;

/* A pixel of the GPU's image (premultiplied ABGR, the DS's low colour bits
 * in the top byte) as the conversion takes it: the DS's colour (with
 * 0x8000 where something's drawn) and alpha 0-31. */
static void raw_to_ds(uint32_t c,uint16_t *rgb,unsigned *a5)
{
    unsigned a=c&255u;
    uint32_t v=rgb555_of(c);
    if(a-1u<254u){
        const uint8_t *undo=sUnpremultiply[a];
        unsigned r=undo[(c>>8)&255u],g=undo[(c>>16)&255u],b=undo[c>>24];
        /* (the DS's low bits from the top byte, as rgb555_of) */
        v=(b>>3)|((g>>3)<<5)|((r>>3)<<10);
    }
    *rgb=(uint16_t)(v|(a?0x8000u:0u));
    *a5=a>>3;
}

/* And back: the DS's colour and alpha as the GPU would have drawn them
 * (each level to 8 bits, rounded, then times the alpha; tabled: seven
 * divisions a pixel, which the ARM11 does in software, were most of the
 * outlines' time). */
static uint8_t sDsToRaw[32][32];   /* [alpha][level] */
static void make_ds_to_raw(void)
{
    unsigned a5,v;
    for(a5=0;a5<32u;a5++){
        unsigned a8=(a5*255u+15u)/31u;
        for(v=0;v<32u;v++){
            unsigned x=(v*255u+15u)/31u;
            sDsToRaw[a5][v]=(uint8_t)(a5<31u?x*a8/255u:x);
        }
    }
}
static uint32_t ds_to_raw(uint16_t rgb,unsigned a5)
{
    const uint8_t *t=sDsToRaw[a5];
    unsigned a8=sDsToRaw[31][a5];   /* (the alpha to 8 bits: a level, unscaled) */
    return ((uint32_t)t[rgb&31u]<<24)|((uint32_t)t[(rgb>>5)&31u]<<16)|((uint32_t)t[(rgb>>10)&31u]<<8)|a8;
}

/* The DS's edge marking (port_gx3d_edge.c's, the same decisions) on the
 * GPU's image itself, src into dst (a copy of it): what the screens
 * composed by the GPU need of an outlined scene, without converting the
 * whole image for the CPU's compose. */
/* (mark_edges_raw: each pixel's ID byte, four to a word, so most of a
 * row (inside a polygon, or nothing) is passed over four at a time, as
 * port_gx3d_edge.c does) */
typedef uint32_t RawIdWord __attribute__((may_alias, aligned(4)));
static uint8_t sRawIds[NITRO_GX3D_HEIGHT][NITRO_GX3D_WIDTH] __attribute__((aligned(4)));

static void mark_edges_raw(uint32_t *dst,const uint32_t *src,const uint32_t *depthId,const NitroGx3dEdgeSetup *setup)
{
    const int W=NITRO_GX3D_WIDTH,H=NITRO_GX3D_HEIGHT;
    int x,y,k,i;
    {
        RawIdWord *ids=(RawIdWord *)sRawIds;
        const uint32_t *d=depthId;
        for(i=0;i<W*H/4;i++,d+=4)
            ids[i]=(d[0]>>24)|((d[1]>>16)&0xFF00u)|((d[2]>>8)&0xFF0000u)|(d[3]&0xFF000000u);
    }
    for(y=0;y<H;y++){
        const uint32_t *row=depthId+y*W;
        const RawIdWord *up=(const RawIdWord *)sRawIds[y>0?y-1:y],*here=(const RawIdWord *)sRawIds[y];
        const RawIdWord *down=(const RawIdWord *)sRawIds[y<H-1?y+1:y];
        for(x=0;x<W;x++){
            uint32_t word=row[x];
            unsigned id=word>>24;
            uint32_t z=word&0xffffffu;
            int inside[4];
            uint32_t n[4];
            uint16_t behind=0,here16,edge;
            unsigned behindAlpha=0,a;
            if(!(x&3) && y>0 && y<H-1){
                /* (four the same, as those above, below and either side:
                 * none on an edge; the screen's columns 0 and W - 1 are
                 * always looked at) */
                uint32_t w4=here[x>>2];
                if(w4==up[x>>2] && w4==down[x>>2] && w4==(w4&0xFFu)*0x01010101u && x>0 && x+4<W &&
                   sRawIds[y][x-1]==(uint8_t)w4 && sRawIds[y][x+4]==(uint8_t)w4){
                    x+=3;
                    continue;
                }
            }
            if(id>63)continue;
            /* (inside a polygon: the same ID all round) */
            if(x>0 && x<W-1 && y>0 && y<H-1 && (row[x-1]>>24)==id && (row[x+1]>>24)==id &&
               (row[x-W]>>24)==id && (row[x+W]>>24)==id)continue;
            inside[0]=x>0;inside[1]=x<W-1;inside[2]=y>0;inside[3]=y<H-1;
            n[0]=inside[0]?row[x-1]:0;
            n[1]=inside[1]?row[x+1]:0;
            n[2]=inside[2]?row[x-W]:0;
            n[3]=inside[3]?row[x+W]:0;
            for(k=0;k<4;k++){
                unsigned nid=setup->clearId;
                uint32_t nz=setup->clearDepth;
                if(inside[k]){
                    if((n[k]>>24)<=63)nid=n[k]>>24;
                    nz=n[k]&0xffffffu;
                }
                if(nid==id || z>=nz)continue;
                if(!inside[k]){
                    behind=(uint16_t)(setup->clearColor|(setup->clearAlpha?0x8000u:0u));
                    behindAlpha=setup->clearAlpha;
                }else{
                    static const int off[4]={-1,1,-NITRO_GX3D_WIDTH,NITRO_GX3D_WIDTH};
                    raw_to_ds(src[y*W+x+off[k]],&behind,&behindAlpha);
                }
                if(!(behind&0x8000))behindAlpha=0;
                break;
            }
            if(k==4)continue;
            raw_to_ds(src[y*W+x],&here16,&a);
            edge=setup->colors[id>>3];
            if(setup->antialias){
                if(behindAlpha>0){
                    unsigned r=((edge&31u)*17u+(behind&31u)*15u)>>5;
                    unsigned g=(((edge>>5)&31u)*17u+((behind>>5)&31u)*15u)>>5;
                    unsigned b=(((edge>>10)&31u)*17u+((behind>>10)&31u)*15u)>>5;
                    edge=(uint16_t)(r|(g<<5)|(b<<10));
                }
                a=(a*17u+behindAlpha*15u)>>5;
            }
            dst[y*W+x]=a?ds_to_raw(edge,a):0u;
        }
    }
}
static const uint32_t *sRawCurSource[2];   /* (the images copied: the GPU's read-back buffers) */
static int convert_pending(void);
extern volatile uint32_t NitroPort_VBlankSerial;
/* (the screen's own V-blanks, main_3ds.c's: the game's, NitroPort_VBlankSerial,
 * are its frames, often slower; without it those) */
uint32_t (*NitroPort_ScreenVBlanks)(void);
uint32_t NitroPort_Gx3dScreenVBlank(void)
{
    return NitroPort_ScreenVBlanks?NitroPort_ScreenVBlanks():NitroPort_VBlankSerial;
}
static uint32_t sTakeVBlank;
/* (the 3D pictures taken for the screens by the screen's V-blanks apart,
 * 0-11 and 12+: what is shown, not when each is drawn (main_3ds.c's
 * [frametime] counts those); the [shown] line, 2026-12-29) */
volatile uint32_t NitroPort_Gx3dShownGaps[13];
int NitroPort_Gx3dTakeRaw(void)
{
    const uint32_t *image,*right;
    lock();
    if(sConverting){
        unlock();
        return -1;
    }
    if(!sPending){
        unlock();
        return sRawCurValid?0:-1;
    }
    {
        uint32_t vb=NitroPort_Gx3dScreenVBlank(),gap=vb-sTakeVBlank;
        if(sRawCurValid)__atomic_fetch_add(&NitroPort_Gx3dShownGaps[gap>12u?12u:gap],1u,__ATOMIC_RELAXED);
        sTakeVBlank=vb;
    }
    if(sPendingHasEdges && !__atomic_load_n(&sRawEdges,__ATOMIC_RELAXED)){
        /* (outlined: the CPU's conversion draws them) */
        unlock();
        return -1;
    }
    {
    const uint32_t *depth=NULL,*rightDepth=NULL;
    NitroGx3dEdgeSetup edges;
    int hasEdges=sPendingHasEdges,unread=sPendingUnread;
    if(hasEdges){
        edges=sPendingEdges;
        depth=sPendingDepth;
        rightDepth=sPendingRightDepth;
    }
    image=sConverting=sPending;
    right=sConvertingRight=sPendingRight;
    sPending=NULL;
    sPendingRight=NULL;
    sRawCurMid[0]=sPendingMid[0];
    sRawCurMid[1]=sPendingMid[1];
    sRawCurMidNew=sPendingMid[0]!=NULL;
    sPendingMid[0]=sPendingMid[1]=NULL;
    unlock();
    if(!sUnpremultiplyReady)make_unpremultiply();
    if(!sDsToRaw[31][31])make_ds_to_raw();
    sRawCurUnread=unread;
    if(!unread){
        memcpy(sRawCur[0],image,sizeof(sRawCur[0]));
        if(right)memcpy(sRawCur[1],right,sizeof(sRawCur[1]));
    }
    sRawCurOutlined=hasEdges;
    if(hasEdges){
        /* (outlined here: the GPU's copy in its ring has none) */
        mark_edges_raw(sRawCur[0],image,depth,&edges);
        if(right && rightDepth)mark_edges_raw(sRawCur[1],right,rightDepth,&edges);
        NitroPort_Gx3dRawEdgeImages++;
    }
    }
    sRawCurSource[0]=image;
    sRawCurSource[1]=right;
    sRawCurValid=1;
    sRawCurGen++;
    sRawCurStereo=right!=NULL;
    sRawCurConverted=0;
    lock();
    sConverting=NULL;
    sConvertingRight=NULL;
    unlock();
    return 1;
}
const uint32_t *NitroPort_Gx3dRawCur(int eye)
{
    if(!sRawCurValid)return NULL;
    return sRawCur[eye && sRawCurStereo?1:0];
}
const uint32_t *NitroPort_Gx3dRawCurSource(int eye)
{
    /* (outlined by the CPU: not the GPU's own copy, which has none) */
    if(!sRawCurValid || sRawCurOutlined)return NULL;
    return sRawCurSource[eye && sRawCurStereo?1:0];
}
int NitroPort_Gx3dRawCurStereo(void)
{
    return sRawCurValid && sRawCurStereo;
}
void NitroPort_Gx3dConvertRawCur(void)
{
    if(!sRawCurValid || sRawCurConverted)return;
    if(sRawCurUnread){
        /* (its pixels asked for now; gone, the picture before stays) */
        if(!read_back(sRawCurSource[0]) || (sRawCurStereo && !read_back(sRawCurSource[1])))return;
        memcpy(sRawCur[0],sRawCurSource[0],sizeof(sRawCur[0]));
        if(sRawCurStereo)memcpy(sRawCur[1],sRawCurSource[1],sizeof(sRawCur[1]));
        sRawCurUnread=0;
    }
    sRawCurConverted=1;
    sPublishRight=sRawCurStereo?sRawCur[1]:NULL;
    sPublishRightDepth=NULL;
    (void)publish(sRawCur[0],PIXELS,NULL,NULL,0);
    sPublishRight=NULL;
}

/* The image handed over, converted (by one caller at a time). */
static int convert_pending(void)
{
    const uint32_t *image,*depthId;
    NitroGx3dEdgeSetup edges;
    int hasEdges,unread;
    lock();
    if(!sPending || sConverting){
        unlock();
        return 0;
    }
    image=sConverting=sPending;
    depthId=sPendingDepth;
    sConvertingRight=sPendingRight;
    sRawCurValid=0;   /* (the screens composed from this one, by the CPU) */
    sPublishRight=sPendingRight;
    sPublishRightDepth=sPendingRightDepth;
    sPendingRight=NULL;
    hasEdges=sPendingHasEdges;
    if(hasEdges)edges=sPendingEdges;
    sPending=NULL;
    unread=sPendingUnread;
    unlock();
    if(unread && (!read_back(image) || (sPublishRight && !read_back(sPublishRight)))){
        /* (its pixels gone: the picture before stays) */
        sPublishRight=NULL;
        sPublishRightDepth=NULL;
        lock();
        sConverting=NULL;
        sConvertingRight=NULL;
        unlock();
        return 1;
    }
    (void)publish(image,PIXELS,hasEdges?depthId:NULL,hasEdges?&edges:NULL,0);
    sPublishRight=NULL;
    sPublishRightDepth=NULL;
    lock();
    sConverting=NULL;
    sConvertingRight=NULL;
    unlock();
    return 1;
}
int NitroPort_Gx3dConvertPending(void)
{
    return convert_pending();
}
/* The CPU rasterizer's image, published as it is (RGB555 and the 3D's
 * alpha): what the geometry thread hands over after each scene. The stereo
 * one has the right eye's after the left's; without one, both are the same
 * (the 2D-only scenes the DSPORT's slider out). */
int NitroPort_Gx3dPublishRGB555(const uint16_t *rgb555,const uint8_t *alpha)
{
    return NitroPort_Gx3dPublishRGB555Stereo(rgb555,alpha,NULL,NULL);
}
int NitroPort_Gx3dPublishRGB555Stereo(const uint16_t *rgb555,const uint8_t *alpha,
                                      const uint16_t *right,const uint8_t *rightAlpha)
{
    int index;
    unsigned partly=0;
    size_t i;
    if(!rgb555||!alpha)return 0;
    index=reserve();
    if(index<0)return 0;
    for(i=0;i<PIXELS;i++){
        sImages[index][i]=rgb555[i];
        sAlphas[index][i]=alpha[i];
        partly|=(rgb555[i]&0x8000u)&&alpha[i]<31u;
    }
    if(right&&rightAlpha){
        for(i=0;i<PIXELS;i++){
            sImages[index][PIXELS+i]=right[i];
            sAlphas[index][PIXELS+i]=rightAlpha[i];
            partly|=(right[i]&0x8000u)&&rightAlpha[i]<31u;
        }
    }else{
        for(i=0;i<PIXELS;i++){
            sImages[index][PIXELS+i]=sImages[index][i];
            sAlphas[index][PIXELS+i]=sAlphas[index][i];
        }
    }
    sTranslucent[index]=(uint8_t)(partly!=0);
    finish(index,1);
    return 1;
}
/* The in-between image's ring: as the scene image's, its own two slots
 * (only the CPU rasterizer publishes them, with the scene's). */
static int mid_reserve(void)
{
    int i,result=-1;
    lock();
    for(i=0;i<2;i++)if(i!=sMidPublished && i!=sMidReserved && !sMidReaders[i]){
        sMidReserved=result=i;break;
    }
    unlock();
    return result;
}
static void mid_finish(int index)
{
    lock();
    if(sMidReserved==index){
        sMidPublished=index;
        sMidReserved=-1;
        sMidCount++;
    }
    unlock();
}
int NitroPort_Gx3dPublishRGB555Mid(const uint16_t *rgb555,const uint8_t *alpha)
{
    return NitroPort_Gx3dPublishRGB555MidStereo(rgb555,alpha,NULL,NULL);
}
int NitroPort_Gx3dPublishRGB555MidStereo(const uint16_t *rgb555,const uint8_t *alpha,
                                         const uint16_t *right,const uint8_t *rightAlpha)
{
    int index;
    unsigned partly=0;
    size_t i;
    if(!rgb555||!alpha)return 0;
    index=mid_reserve();
    if(index<0)return 0;
    for(i=0;i<PIXELS;i++){
        sMidImages[index][i]=rgb555[i];
        sMidAlphas[index][i]=alpha[i];
        partly|=(rgb555[i]&0x8000u)&&alpha[i]<31u;
    }
    if(right&&rightAlpha){
        for(i=0;i<PIXELS;i++){
            sMidImages[index][PIXELS+i]=right[i];
            sMidAlphas[index][PIXELS+i]=rightAlpha[i];
            partly|=(right[i]&0x8000u)&&rightAlpha[i]<31u;
        }
    }else{
        for(i=0;i<PIXELS;i++){
            sMidImages[index][PIXELS+i]=sMidImages[index][i];
            sMidAlphas[index][PIXELS+i]=sMidAlphas[index][i];
        }
    }
    sMidTranslucent[index]=(uint8_t)(partly!=0);
    mid_finish(index);
    return 1;
}
const uint16_t *NitroPort_Gx3dAcquireMidImage(void)
{
    return NitroPort_Gx3dAcquireMidImageEye(0);
}
const uint16_t *NitroPort_Gx3dAcquireMidImageEye(int eye)
{
    int index;
    lock();
    index=sMidPublished;
    if(index>=0)sMidReaders[index]++;
    unlock();
    return index>=0?sMidImages[index]+(eye?PIXELS:0):NULL;
}
void NitroPort_Gx3dReleaseMidImage(const uint16_t *ptr)
{
    int i;
    if(!ptr)return;
    lock();
    for(i=0;i<2;i++)if(ptr==sMidImages[i]||ptr==sMidImages[i]+PIXELS){
        if(sMidReaders[i]>0)sMidReaders[i]--;
        break;
    }
    unlock();
}
const uint8_t *NitroPort_Gx3dMidImageAlpha(const uint16_t *image)
{
    int i;
    for(i=0;i<2;i++){
        if(image==sMidImages[i])return sMidAlphas[i];
        if(image==sMidImages[i]+PIXELS)return sMidAlphas[i]+PIXELS;
    }
    return NULL;
}
uint32_t NitroPort_Gx3dMidImageCount(void)
{
    return __atomic_load_n(&sMidCount,__ATOMIC_ACQUIRE);
}
/* (NitroPort_Gx3dSetCaptureBlend) The display capture done as the image
 * is converted: where to, B, the picture under the 3D (A where the 3D
 * isn't), the weights; and whether the last conversion did it. */
static uint16_t *sCapDest;
static const uint16_t *sCapB, *sCapPic;
static uint32_t sCapEva, sCapEvb;
static int sCapDone;
void NitroPort_Gx3dSetCaptureBlend(uint16_t *dest,const uint16_t *srcB,const uint16_t *picture,uint32_t eva,uint32_t evb)
{
    sCapDest=dest;sCapB=srcB;sCapPic=picture;sCapEva=eva;sCapEvb=evb;sCapDone=0;
}
int NitroPort_Gx3dCaptureBlendDone(void)
{
    int done=sCapDone;
    sCapDest=NULL;sCapDone=0;
    return done;
}
/* port_render2d.c's BlendIn16 (a and b by eva and evb sixteenths). */
static inline uint32_t cap_blend16(uint32_t a,uint32_t b,uint32_t eva,uint32_t evb)
{
    uint32_t pa=(a&0x7C1Fu)|((a&0x03E0u)<<16),pb=(b&0x7C1Fu)|((b&0x03E0u)<<16);
    uint32_t sum=(pa*eva+pb*evb)>>4;
    return (sum&0x7C1Fu)|((sum>>16)&0x03E0u);
}
/* One capture pixel, as port_render2d.c's CapBlendRowPacked makes it: A
 * the 3D pixel im (alpha a3, 0-31) over the picture's pic, blended with
 * B's v (eva + evb <= 16). */
static inline __attribute__((always_inline)) uint16_t cap_pixel(uint32_t im,uint32_t a3,uint32_t pic,uint32_t v,
                                                                uint32_t eva,uint32_t evb)
{
    const uint32_t round=8u|(8u<<10)|(8u<<21);
    uint32_t aPix=pic,flag,pa,pb,sum;
    if(a3==31u)aPix=im|0x8000u;
    else if(a3!=0u)aPix=cap_blend16(im&0x7FFFu,pic&0x7FFFu,a3>>1,16u-(a3>>1))|0x8000u;
    flag=(aPix|v)&0x8000u;   /* (both weights above 0: NitroPort_CaptureBlendPlan) */
    aPix&=0u-(aPix>>15);
    v&=0u-(v>>15);
    /* (a pixel's channels apart, red 0-4, blue 10-14, green 21-25: the
     * same as (p & 0x7C1F) | ((p & 0x3E0) << 16), in two steps) */
    pa=(aPix|(aPix<<16))&0x03E07C1Fu;
    pb=(v|(v<<16))&0x03E07C1Fu;
    sum=(pa*eva+pb*evb+round)>>4;
    return (uint16_t)((sum&0x7C1Fu)|((sum>>16)&0x3E0u)|flag);
}
/* cap_pixel for an opaque 3D pixel (a3 31: A is it, its flag set): rgb its
 * colour, v B's pixel. */
static inline __attribute__((always_inline)) uint16_t cap_opaque(uint32_t rgb,uint32_t v,uint32_t eva,uint32_t evb)
{
    const uint32_t round=8u|(8u<<10)|(8u<<21);
    uint32_t pa=(rgb|(rgb<<16))&0x03E07C1Fu,pb,sum;
    v&=0u-(v>>15);
    pb=(v|(v<<16))&0x03E07C1Fu;
    sum=(pa*eva+pb*evb+round)>>4;
    return (uint16_t)((sum&0x7C1Fu)|((sum>>16)&0x3E0u)|0x8000u);
}
/* publish's conversion of the pairs i0 to i1 - 1 of src into image index
 * (and the capture's pixels with them, fuse: capDest... as publish holds
 * them); whether a pixel was partly transparent. Two threads can take a
 * part each (NitroPort_Gx3dSetConvertSplit). */
/* (the conversion split: the sixteenths of the pairs kept on the display's
 * thread, the rest on the other) */
int NitroPort_Gx3dConvertSplitKeep=12;
static unsigned convert_pairs(const uint32_t *src,int index,size_t i0,size_t i1,int fuse,uint16_t *capDest,
                              const uint16_t *capB,const uint16_t *capPic,uint32_t capEva,uint32_t capEvb)
{
    unsigned partly=0;
    {
        PairWord *out=(PairWord*)(sImages[index]+(sConvEye?PIXELS:0));
        PairHalf *alphas=(PairHalf*)(sAlphas[index]+(sConvEye?PIXELS:0));
        const int scale5=sScale5!=0;
        size_t i;
        for(i=i0;i<i1;i++){
            uint32_t c0=src[2*i],c1=src[2*i+1];
            uint16_t pair[2];
            uint8_t pairAlpha[2];
            uint32_t w;
            uint16_t al;
            int k;
            if((c0|c1)==0){
                w=0;al=0;
                if(fuse){
                    capDest[2*i]=cap_pixel(0,0,capPic[2*i],capB[2*i],capEva,capEvb);
                    capDest[2*i+1]=cap_pixel(0,0,capPic[2*i+1],capB[2*i+1],capEva,capEvb);
                }
                out[i]=w;alphas[i]=al;
                continue;
            }
            if((c0&c1&255u)==255u){
                /* (both opaque, the usual: the default scale inlined,
                 * rgb555_of's tests of its modes left out) */
                uint32_t p0,p1;
                if(scale5){
                    const uint8_t *t=sScale5Tbl;
                    p0=(uint32_t)t[c0>>24]|((uint32_t)t[(c0>>16)&255u]<<5)|((uint32_t)t[(c0>>8)&255u]<<10);
                    p1=(uint32_t)t[c1>>24]|((uint32_t)t[(c1>>16)&255u]<<5)|((uint32_t)t[(c1>>8)&255u]<<10);
                }else{
                    p0=rgb555_of(c0);p1=rgb555_of(c1);
                }
                out[i]=0x80008000u|p0|(p1<<16);
                alphas[i]=31u|(31u<<8);
                if(fuse){
                    capDest[2*i]=cap_opaque(p0,capB[2*i],capEva,capEvb);
                    capDest[2*i+1]=cap_opaque(p1,capB[2*i+1],capEva,capEvb);
                }
                continue;
            }
            for(k=0;k<2;k++){
                uint32_t c=k?c1:c0;
                unsigned a=c&255u;
                uint32_t rgb=rgb555_of(c);
                if(a-1u<254u){
                    /* Partly transparent (rare): the GPU path blends
                     * translucent polygons into a cleared alpha-0
                     * background as premultiplied colour
                     * (port_gx3d_pica.c); undo it. On the DS such a pixel
                     * just takes the polygon's colour. */
                    const uint8_t *undo=sUnpremultiply[a];
                    unsigned r=undo[(c>>8)&255u],g=undo[(c>>16)&255u],b=undo[c>>24];
                    /* (the DS's low 5 bits, its red, from the top byte,
                     * as rgb555_of and RGB555 take them: this had them
                     * the other way round, a translucent pixel's red and
                     * blue swapped) */
                    rgb=(b>>3)|((g>>3)<<5)|((r>>3)<<10);
                    partly|=(a>>3)<31u;
                }
                pair[k]=(uint16_t)(rgb|(a?0x8000u:0u));
                pairAlpha[k]=(uint8_t)(a>>3);
            }
            out[i]=pair[0]|((uint32_t)pair[1]<<16);
            alphas[i]=(uint16_t)(pairAlpha[0]|(pairAlpha[1]<<8));
            if(fuse){
                capDest[2*i]=cap_pixel(pair[0],pairAlpha[0],capPic[2*i],capB[2*i],capEva,capEvb);
                capDest[2*i+1]=cap_pixel(pair[1],pairAlpha[1],capPic[2*i+1],capB[2*i+1],capEva,capEvb);
            }
        }
    }
    return partly;
}
/* (NitroPort_Gx3dSetConvertSplit) The other thread's part of a conversion,
 * and how it's started and waited for. */
static struct {
    const uint32_t *src;
    int index, fuse;
    size_t i0, i1;
    uint16_t *capDest;
    const uint16_t *capB, *capPic;
    uint32_t capEva, capEvb;
    unsigned partly;
} sSplitJob;
static void (*sSplitStart)(void), (*sSplitWait)(void);
void NitroPort_Gx3dSetConvertSplit(void (*start)(void),void (*wait)(void))
{
    sSplitStart=start;sSplitWait=wait;
}
void NitroPort_Gx3dConvertSplitRun(void)
{
    sSplitJob.partly=convert_pairs(sSplitJob.src,sSplitJob.index,sSplitJob.i0,sSplitJob.i1,sSplitJob.fuse,
                                   sSplitJob.capDest,sSplitJob.capB,sSplitJob.capPic,sSplitJob.capEva,sSplitJob.capEvb);
}
static int publish(const uint32_t *src,size_t pixels,const uint32_t *depthId,
                   const NitroGx3dEdgeSetup *edges,int count)
{
    int index;
    unsigned partly=0;
    /* (the capture as it goes: not with the outlines, drawn after) */
    const int fuse=sCapDest!=NULL && !(depthId && edges && edges->enabled);
    /* (held here: stores through capDest would make the compiler read the
     * statics again for every pixel) */
    uint16_t *const capDest=sCapDest;
    const uint16_t *const capB=sCapB,*const capPic=sCapPic;
    const uint32_t capEva=sCapEva,capEvb=sCapEvb;
    if(!src || pixels<PIXELS)return 0;
    if(!sUnpremultiplyReady)make_unpremultiply();
    index=reserve();
    if(index<0)return 0;
    /* Two pixels at a time, stored as one word (and the alphas as one
     * halfword; both machines are little-endian): most pairs are nothing
     * at all (around a battle's Pokemon) or opaque (the field). */
    if(sSplitStart!=NULL && sSplitWait!=NULL){
        /* (the last quarter of the pairs on the other thread: it shares
         * its core with the sound and the display's helper, which the
         * display waits for too) */
        const size_t mid=PIXELS/2*(size_t)NitroPort_Gx3dConvertSplitKeep/16u;
        sSplitJob.src=src;sSplitJob.index=index;sSplitJob.fuse=fuse;
        sSplitJob.i0=mid;sSplitJob.i1=PIXELS/2;
        sSplitJob.capDest=capDest;sSplitJob.capB=capB;sSplitJob.capPic=capPic;
        sSplitJob.capEva=capEva;sSplitJob.capEvb=capEvb;
        sSplitStart();
        partly|=convert_pairs(src,index,0,mid,fuse,capDest,capB,capPic,capEva,capEvb);
        sSplitWait();
        partly|=sSplitJob.partly;
    }else{
        partly|=convert_pairs(src,index,0,PIXELS/2,fuse,capDest,capB,capPic,capEva,capEvb);
    }
    sCapDone=fuse;
    if(depthId && edges && edges->enabled){
        int outlinesPartly=0;
        unsigned outlined=NitroPort_Gx3dMarkEdges(sImages[index],sAlphas[index],depthId,edges,
                                                  &outlinesPartly);
        partly|=(unsigned)outlinesPartly;
        __atomic_store_n(&sEdgeImages,sEdgeImages+1u,__ATOMIC_RELAXED);
        __atomic_store_n(&sEdgePixels,sEdgePixels+outlined,__ATOMIC_RELAXED);
    }
    if(sPublishRight){
        /* The right eye's (the GPU's stereo), into the second half, split
         * the same way; the capture is the left eye's alone. */
        sConvEye=1;
        if(sSplitStart!=NULL && sSplitWait!=NULL){
            const size_t mid=PIXELS/2*(size_t)NitroPort_Gx3dConvertSplitKeep/16u;
            sSplitJob.src=sPublishRight;sSplitJob.index=index;sSplitJob.fuse=0;
            sSplitJob.i0=mid;sSplitJob.i1=PIXELS/2;
            sSplitStart();
            partly|=convert_pairs(sPublishRight,index,0,mid,0,NULL,NULL,NULL,0,0);
            sSplitWait();
            partly|=sSplitJob.partly;
        }else{
            partly|=convert_pairs(sPublishRight,index,0,PIXELS/2,0,NULL,NULL,NULL,0,0);
        }
        sConvEye=0;
        if(sPublishRightDepth && edges && edges->enabled){
            int outlinesPartly=0;
            (void)NitroPort_Gx3dMarkEdges(sImages[index]+PIXELS,sAlphas[index]+PIXELS,sPublishRightDepth,edges,
                                          &outlinesPartly);
            partly|=(unsigned)outlinesPartly;
        }
    }else if(stereo_strength()!=0.0f){
        /* (one eye's image with the slider up: both eyes the same) */
        memcpy(sImages[index]+PIXELS,sImages[index],PIXELS*sizeof(sImages[index][0]));
        memcpy(sAlphas[index]+PIXELS,sAlphas[index],PIXELS*sizeof(sAlphas[index][0]));
    }
    sTranslucent[index]=(uint8_t)(partly!=0);
    finish(index,count);
    return 1;
}
/* The software renderer (the port's reference rasterizer) behind the image
 * API. On the 3DS this is the temporary CPU backend: the PICA GPU renderer
 * will take its place. Draw only on demand, after SWAP, and hold the
 * immutable scene while the software rasterizer reads its textures and
 * triangles. */
static uint16_t sScratch[PIXELS];
static void render_host(void)
{
    /* Render on every BG0 draw as Stage 1 did. The game's VRAM texture
     * banks can change without SWAP, and tests reset scene serials. */
    uint32_t lastSerial=0;
    const NitroGx3dScene *scene=NitroPort_Gx3dAcquireScene(&lastSerial);
    int index;
    static unsigned sCalls;
    uint64_t start=NitroPortPlatform_Nanoseconds();
    if(!scene)return;
    index=reserve();
    if(index>=0){
        unsigned partly=0;
        unsigned lit=0;
        size_t i;
        NitroPort_Gx3dRasterizeSceneAlpha(scene,sScratch,sAlphas[index],NULL);
        for(i=0;i<PIXELS;i++){
            sImages[index][i]=sScratch[i];
            if(sScratch[i])lit++;
            partly|=(sScratch[i]&0x8000u) && sAlphas[index][i]<31u;
        }
        sTranslucent[index]=(uint8_t)(partly!=0);
        finish(index,1);
        if((sCalls++&0x3Fu)==0){
            NitroPort_Log("[swrast] scene %u tris, %u lit pixels, %.0f ms", 
                          scene->count, lit,
                          (double)(NitroPortPlatform_Nanoseconds()-start)/1e6);
        }
    }
    NitroPort_Gx3dReleaseScene(scene);
}
const uint16_t *NitroPort_Gx3dAcquireImage(void)
{
    return NitroPort_Gx3dAcquireImageEye(0);
}
const uint16_t *NitroPort_Gx3dAcquireImageEye(int eye)
{
    int index;
    static unsigned sAcquires;
    if((sAcquires++&0xFFu)==0)
        NitroPort_Log("[swimg] acquire %u", sAcquires);
    convert_pending();
#ifndef __3DS__
    render_host();
#endif
    lock();
    index=sPublished;
    if(index>=0)sReaders[index]++;
    unlock();
    return index>=0?sImages[index]+(eye?PIXELS:0):NULL;
}
void NitroPort_Gx3dReleaseImage(const uint16_t *ptr)
{
    int i;
    if(!ptr)return;
    lock();
    for(i=0;i<2;i++)if(ptr==sImages[i]||ptr==sImages[i]+PIXELS){
        if(sReaders[i]>0)sReaders[i]--;
        break;
    }
    unlock();
}

void NitroPort_Gx3dEdgeStats(uint32_t *images,uint32_t *pixels)
{
    *images=__atomic_load_n(&sEdgeImages,__ATOMIC_RELAXED);
    *pixels=__atomic_load_n(&sEdgePixels,__ATOMIC_RELAXED);
}

uint32_t NitroPort_Gx3dImageCount(void)
{
    return __atomic_load_n(&sPublishCount,__ATOMIC_ACQUIRE);
}

int NitroPort_Gx3dImageTranslucent(const uint16_t *image)
{
    int i;
    for(i=0;i<2;i++)if(image==sImages[i]||image==sImages[i]+PIXELS)return sTranslucent[i];
    return 0;
}

const uint8_t *NitroPort_Gx3dImageAlpha(const uint16_t *image)
{
    int i;
    for(i=0;i<2;i++){
        if(image==sImages[i])return sAlphas[i];
        if(image==sImages[i]+PIXELS)return sAlphas[i]+PIXELS;
    }
    return NULL;
}
