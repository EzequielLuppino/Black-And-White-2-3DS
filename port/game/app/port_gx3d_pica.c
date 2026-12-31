/*
 * Stage 2: the PICA200 backend. Only the dedicated 3D thread calls
 * functions in this file: no GPU commands run in the game or 2D threads.
 *
 * Two ways of drawing a scene:
 *  - the classic one (NitroPort_PicaRender): a 256x192 off-screen RGBA8
 *    target with a 24-bit depth buffer. GX_DisplayTransfer untile-copies
 *    into one of three linear RGBA8 buffers; after completion it's handed
 *    over to the shared image API as it is, and the 3D screen's drawer
 *    converts it to RGB555 when it draws.
 *  - the compose one (NitroPort_PicaPrepareScene, NitroPort_PicaDrawScene;
 *    port_compose_pica.c): the polygons drawn straight into the screen's
 *    own render target, at the screen's resolution, between the 2D layers
 *    the compositor draws; with edge marking done by the GPU (below), and
 *    the stereoscopic shift and the view (where the DS's screen goes on
 *    the 3DS's) in the vertex program.
 *
 * PR2: textures. Each DS texture is decoded with the PC reference's own
 * decoder (port_gx3d_texture.c), tiled for the PICA and kept in a cache.
 * Triangles are drawn in batches that share a texture and polygon mode,
 * opaque ones first and translucent ones after, in the DS's order
 * (NitroPort_Gx3dDrawOrder), as the reference does.
 * Edge marking: the opaque pixels' polygon IDs go to the stencil buffer
 * in a second pass, and the depth/stencil buffer is read back with the
 * image; port_gx3d_edge.c outlines it as it's published.
 * Toon/highlight, shadow polygons and fog are later PRs.
 */
#ifdef __3DS__
#include "port_pica.h"
#include "port_gsp_guard.h"
#include "port_osd.h"
#include "port_lowermenu.h"
#include <nitro_port_gx3d_texture.h>
#include <nitro_port_options.h>
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* (main_3ds.c: running as an Old 3DS, a real one or PORT_O3DS=1) */
extern int NitroPort_O3dsMode(void);

extern unsigned char NitroPort_IoReg[];
void NitroPort_Log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define GX3D_W NITRO_GX3D_WIDTH
#define GX3D_H NITRO_GX3D_HEIGHT
#define IMAGE_BYTES ((size_t)GX3D_W*GX3D_H*4u)
/* The CPU cache flushed and invalidated by the kernel itself: through
 * the GPU's service (GSPGPU_FlushDataCache, a request to a system module)
 * a 128 KB flush took 1.8 ms on the New 3DS, the kernel's 0.35 ms. */
/* (the kernel faults on a range not wholly mapped, and that crashes the
 * console, 2026-12-05: each range is asked of the kernel first, and one
 * that isn't mapped is reported with who asked and left alone) */
static int range_mapped(const void *p,u32 n,const void *caller)
{
    u32 at=(u32)p,end=(u32)p+n;
    while(at<end){
        MemInfo info;
        PageInfo page;
        if(R_FAILED(svcQueryMemory(&info,&page,at))||info.state==MEMSTATE_FREE||info.perm==0){
            static int sReported;
            if(sReported++<16)NitroPort_Log("[pica] a flush of %08lx+%lx skipped: %08lx isn't mapped (asked from %p)",
                (unsigned long)(u32)p,(unsigned long)n,(unsigned long)at,caller);
            return 0;
        }
        at=info.base_addr+info.size;
    }
    return 1;
}
static __attribute__((noinline)) void pica_flush(const void *p,u32 n)
{
    if(range_mapped(p,n,__builtin_return_address(0)))svcFlushProcessDataCache(CUR_PROCESS_HANDLE,(u32)p,n);
}
static __attribute__((noinline)) void pica_invalidate(const void *p,u32 n)
{
    if(range_mapped(p,n,__builtin_return_address(0)))svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE,(u32)p,n);
}
/* Tiled PICA RGBA8 -> CPU-linear RGBA8, same orientation and dimensions.
 * Out-of-band readback uses no screen render target or framebuffers. */
#define GX3D_TRANSFER_FLAGS (GX_TRANSFER_FLIP_VERT(0) | \
     GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | \
     GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

#define CMDBUF_BYTES (1024u*1024u)
/* Words a batch's draw can take at most (texture, combiner, tests, fog,
 * the draw): drawing stops before the command list could run out. */
#define DRAW_WORDS 256u
extern u32 gpuCmdBufSize,gpuCmdBufOffset;
static unsigned sDrawsCut;   /* draws left out for want of room ([perf]) */
static int sDepthMapExact;
/* (the [gpuprep] line's depths by part: the GPU path's vertices, the taller
 * view's fog cap, the spread, the flush; sRowsTicks: the fog cap's, this scene) */
static u64 sPrepDepthPart[4], sRowsTicks;
/* (and its setup's: the edges and the frame's preparing, the textures, the
 * frame's begin, its building to the vertices' flush; sSetupMark: this
 * scene's marks between them) */
static u64 sPrepSetupPart[4], sSetupMark[3];
static unsigned sPrepSetupN;
static u32 sTexHashN,sTexHashBytes,sTexHashAgain,sTexHashSeenN;   /* (get_texture's hashes, the [gpuprep] line) */
static u64 sTexHashTicks;
/* (the first eye's batches and edges by part: the GPU path's draws, the
 * batches, the ID pass, the outlines; and the ID pass's batches) */
static u64 sBatchPart[4];
static u32 sBatchPartIds;
/* (the batches' loop: the recorded commands' copy into the frame once it
 * begins, and each batch's time after its state (the stencil, tests, draws)
 * to the next's start) */
static u64 sBatchPreCopy,sBatchPreWords,sBatchRest;
static u64 sBatchTail[5];   /* (a batch's stencil part; an opaque one's to its draw, its draw; a translucent one's all, its draws) */
static u32 sBatchTrN;
static u32 sBatchRestN;
static u64 sPrepBatchTicks;   /* (the first eye's batches and edges: sPrT2 to sPrT3) */
static unsigned sPrepBatchN;
extern uint32_t NitroPort_PicaGpvStats[4];   /* (the GPU path's vertices' chunks: gpu_path_prepare) */
static u64 sBatchTex, sBatchState, sBatchDraw;   /* ([pprep2]: the batch loop's texture and state times, this scene) */   /* the scene's depth is the exact-iz affine */
/* Where the drawing is, for the log when it hangs (NitroPort_PicaStageNow:
 * the stage, and the last draw): the GPU doesn't come back from a draw of
 * no vertices, and may not from other faults. */
static const char *sStage="idle";
static u32 sLastDrawFirst,sLastDrawCount,sDraws;
static void stage(const char *s){__atomic_store_n(&sStage,s,__ATOMIC_RELAXED);}
/* (the draws made so far; and what drawing the sun shadows takes the
 * thread that draws, for the [shadow] lines: microseconds, frames, draws) */
static u32 sDrawsMade;
static u32 sShadowDrawUs,sShadowDrawFrames,sShadowDraws;
/* (the profile's counts: draws and texture binds; "gpunotex 1": the scene
 * drawn without its textures, what they cost measured) */
static u32 sProfDraws,sProfBinds;
static volatile int sNoTex;
void NitroPort_PicaNoTex(int on)
{
    __atomic_store_n(&sNoTex,on!=0,__ATOMIC_RELAXED);
}
static volatile int sGpuExp;
/* ("presexp N", a debug command: what a present's GPU time is made of.
 * 1: the upper screen's quads left out; 2: the eyes' composes left out) */
static volatile int sPresExp;
void NitroPort_PicaSetPresExp(int n)
{
    sPresExp=n;
}
/* ("gpuexp N", a debug command: what the scene's GPU time is made of.
 * 1: each draw a triangle; 2: the scene's vertices in one draw, the first
 * batch's state; 3: one texture; 4: one combiner and fragment state) */
void NitroPort_PicaSetGpuExp(int n)
{
    sGpuExp=n;
}
extern u8 __C3D_Context[];   /* (its first member: citro3d's gxCmdQueue_s; its flags at 32) */
static int sRawDrawOk;               /* (the scene's batch loop) */
static volatile int sRawDrawOn=1;
static u32 sRawDraws;
/* (the [gpuprep] draws line: every draw, those the raw path refused for
 * sRawDrawOk (the last batch, a recording) and for citro3d's dirty flags,
 * and each flag's count among those) */
static u32 sDrawsAll,sRawRefused[2],sRawDirtyBit[32];
static s8 sUnifMtx=-1,sUnifStereo=-1;   /* the vertex program's uniforms */
static s8 sUnifTcShift=-1;
/* (a uniform the port sets between draws changed and not uploaded yet:
 * citro3d's draw then, its update uploads it. The raw draw skipped that: a
 * batch drawn flat at the screen's depth (batch_stereo) after one shifted, or
 * the other way, took the stereo uniform of the one before, with the 3D
 * slider up, 2026-12-29) */
static int unif_dirty(void)
{
    const bool *d=C3D_FVUnifDirty[GPU_VERTEX_SHADER];
    return (sUnifStereo>=0 && d[sUnifStereo]) || (sUnifTcShift>=0 && d[sUnifTcShift]) ||
           (sUnifMtx>=0 && (d[sUnifMtx] || d[sUnifMtx+1] || d[sUnifMtx+2] || d[sUnifMtx+3]));
}
/* (and their times: citro3d's draws, the raw ones; the batch loop's
 * textures and states) */
static u64 sDrawT[2],sLoopTexT,sLoopStateT;
/* (the batch loops' fragment state and texture unit 0, written here
 * rather than by citro3d: its setters still called, so its context stays
 * what it would be, then only the registers changed put out and its dirty
 * bit cleared, so the draw after can take the raw path. Each such bit sent
 * citro3d's whole update with the draw, ~22 us a draw against ~5 raw,
 * 2026-12-29. Its context's offsets are the SDK's libcitro3d's, checked
 * once at the first use; PORT_DIRECT_STATE=0 (debug builds): citro3d's.) */
extern void C3Di_SetTex(int unit,C3D_Tex *tex);
#define C3DCTX_U32(off) (*(u32*)(void*)(__C3D_Context+(off)))
enum{CTX_FLAGS=0x20,CTX_FRAGOP=0xd8,CTX_ALPHATEST=0xf0,CTX_DEPTHTEST=0xfc,CTX_ALPHABLEND=0x104,
     CTX_TEXCONFIG=0x110,CTX_TEXSHADOW=0x114,CTX_TEX0=0x118};
#define C3DIF_EFFECT (1u<<4)
#define C3DIF_TEXSTATUS (1u<<14)
#define C3DIF_TEXALL (7u<<23)
static int sDirStateOn=-1;
static u32 sDirectFx,sDirectTex;
/* (set through the GPU path's draws: their state through citro3d's own
 * update. Written directly, the right eye lost some of their polygons now
 * and then with the slider up, the left eye's never: a cliff's foot gone
 * for a frame, 2026-12-31) */
static int sDirectHeld;
static int direct_on(void)
{
    if(sDirectHeld)return 0;
    if(sDirStateOn<0){
        const char *v=getenv("PORT_DIRECT_STATE");
        int ok;
        u32 keep=C3DCTX_U32(CTX_ALPHATEST),flags=C3DCTX_U32(CTX_FLAGS);
        /* (the alpha test's word where it's expected) */
        C3D_AlphaTest(true,GPU_GREATER,0x5A);
        ok=C3DCTX_U32(CTX_ALPHATEST)==(1u|((u32)GPU_GREATER<<4)|(0x5Au<<8)) &&
           C3DCTX_U32(CTX_FLAGS)==(flags|C3DIF_EFFECT);
        C3DCTX_U32(CTX_ALPHATEST)=keep;
        C3DCTX_U32(CTX_FLAGS)=flags|C3DIF_EFFECT;   /* (all of it put out again, to be safe) */
        sDirStateOn=ok && !(v!=NULL && atoi(v)==0);
        NitroPort_Log("[gpuprep] the batches' state written directly: %s%s",sDirStateOn?"yes":"no",
                      !ok?" (citro3d's context isn't as expected)":v!=NULL && atoi(v)==0?" (PORT_DIRECT_STATE=0)":"");
    }
    return sDirStateOn;
}
/* (after a citro3d effect setter, ok: its bit was clear before it) The
 * tests' four words (alpha, stencil, stencil op, depth and masks), with the
 * depth's copy for the gas mode, or the blend and the colour operation. */
static void direct_fx(int ok,int blend)
{
    if(!ok)return;
    C3DCTX_U32(CTX_FLAGS)&=~C3DIF_EFFECT;
    if(blend){
        GPUCMD_AddWrite(GPUREG_BLEND_FUNC,C3DCTX_U32(CTX_ALPHABLEND));
        GPUCMD_AddMaskedWrite(GPUREG_COLOR_OPERATION,7,C3DCTX_U32(CTX_FRAGOP));
    }else{
        u32 dt=C3DCTX_U32(CTX_DEPTHTEST);
        GPUCMD_AddIncrementalWrites(GPUREG_FRAGOP_ALPHA_TEST,(u32*)(void*)(__C3D_Context+CTX_ALPHATEST),4);
        GPUCMD_AddMaskedWrite(GPUREG_GAS_DELTAZ_DEPTH,0x8,((0xAF02u>>((dt>>3)&14u))<<24)&0x3000000u);
    }
    sDirectFx++;
}
static int direct_fx_ok(void)
{
    return direct_on() && !(C3DCTX_U32(CTX_FLAGS)&C3DIF_EFFECT);
}
/* (C3D_TexBind(0,tex) and what citro3d's update does for it) */
static void direct_tex_bind(C3D_Tex *tex)
{
    int ok=direct_on() && !(C3DCTX_U32(CTX_FLAGS)&(C3DIF_TEXALL|C3DIF_TEXSTATUS));
    C3D_TexBind(0,tex);
    if(ok && (C3DCTX_U32(CTX_FLAGS)&C3DIF_TEXALL)==(1u<<23) && C3DCTX_U32(CTX_TEX0)==(u32)tex){
        u32 units=0,cfg;
        int i;
        C3Di_SetTex(0,tex);
        for(i=0;i<3;i++)if(C3DCTX_U32(CTX_TEX0+4*i))units|=1u<<i;
        cfg=(C3DCTX_U32(CTX_TEXCONFIG)&~7u)|units|0x10000u;
        GPUCMD_AddMaskedWrite(GPUREG_TEXUNIT_CONFIG,0xB,cfg);
        GPUCMD_AddMaskedWrite(GPUREG_TEXUNIT_CONFIG,0x4,0x10000u);   /* (the texture cache cleared) */
        C3DCTX_U32(CTX_TEXCONFIG)=cfg&~0x10000u;
        GPUCMD_AddWrite(GPUREG_TEXUNIT0_SHADOW,C3DCTX_U32(CTX_TEXSHADOW));
        C3DCTX_U32(CTX_FLAGS)&=~C3DIF_TEXALL;
        sDirectTex++;
    }
}
void NitroPort_PicaSetRawDraw(int on)
{
    __atomic_store_n(&sRawDrawOn,on!=0,__ATOMIC_RELAXED);
}
static void draw_arrays(int first,int count)
{
    static int told;
    if(count<=0 || count%3){
        if(!told){told=1;NitroPort_Log("[gx3d] a draw of %d vertices at %d in %s: left out",count,first,__atomic_load_n(&sStage,__ATOMIC_RELAXED));}
        return;
    }
    sDrawsMade++;
    sProfDraws++;
    __atomic_store_n(&sLastDrawFirst,(u32)first,__ATOMIC_RELAXED);
    __atomic_store_n(&sLastDrawCount,(u32)count,__ATOMIC_RELAXED);
    __atomic_fetch_add(&sDraws,1,__ATOMIC_RELAXED);
    if(sGpuExp==1)count=3;   /* ("gpuexp 1": a triangle a draw, what the draws cost without their vertices) */
    {
        u64 t0=svcGetSystemTick();
        /* In the scene's batches, with nothing of citro3d's state to put out
         * (its context's flags but Active and DrawUsed; no uniform changes
         * there): C3D_DrawArrays's own commands, without C3Di_UpdateContext,
         * which goes over every uniform each time (~7 us a draw, a millisecond
         * a scene, 2026-11-28). "rawdraw 0", a debug command: citro3d's. */
        u32 *flags=(u32*)(void*)(__C3D_Context+32);
        sDrawsAll++;
        if(!sRawDrawOk)sRawRefused[0]++;
        else if(*flags&~3u){
            /* (which of citro3d's dirty flags kept it off the raw path) */
            u32 f=*flags&~3u;
            int k;
            sRawRefused[1]++;
            for(k=2;k<32;k++)if(f&(1u<<k))sRawDirtyBit[k]++;
        }
        if(sRawDrawOk && __atomic_load_n(&sRawDrawOn,__ATOMIC_RELAXED) && !(*flags&~3u) && !unif_dirty() &&
           gpuCmdBufSize-gpuCmdBufOffset>32u && !(gpuCmdBufOffset&1u)){
            u32 w[22]={GPU_TRIANGLES,0x0002025eu,1u,0x000f025fu,0x80000000u,0x000f0227u,(u32)count,0x000f0228u,
                       (u32)first,0x000f022au,1u,0x00010253u,0u,0x00010245u,1u,0x000f022eu,1u,0x00010245u,
                       0u,0x00010253u,1u,0x000f0231u};
            GPUCMD_AddRawCommands(w,22u);
            *flags|=2u;
            sRawDraws++;
            sDrawT[1]+=svcGetSystemTick()-t0;
        }else{
            C3D_DrawArrays(GPU_TRIANGLES,first,count);
            sDrawT[0]+=svcGetSystemTick()-t0;
        }
        sBatchDraw+=svcGetSystemTick()-t0;
    }
}
/* (the GPU path's draws) C3D_DrawElements(GPU_TRIANGLES, count,
 * C3D_UNSIGNED_SHORT, indices): its own commands, as the SDK's libcitro3d
 * writes them, without C3Di_UpdateContext, when nothing of citro3d's state
 * nor the port's uniforms is waiting (as draw_arrays's raw draws): each of a
 * field scene's ~19 such draws cost ~40 us through citro3d, 2026-12-29 */
static u32 sRawElements,sElementsAll;
static void draw_elements(int count,const u16 *indices)
{
    u32 *flags=(u32*)(void*)(__C3D_Context+32);
    sElementsAll++;
    if(__atomic_load_n(&sRawDrawOn,__ATOMIC_RELAXED) && !(*flags&~3u) && !unif_dirty() &&
       gpuCmdBufSize-gpuCmdBufOffset>40u && !(gpuCmdBufOffset&1u)){
        u32 pa=osConvertVirtToPhys(indices),base=*(u32*)(void*)(__C3D_Context+0x40);
        if(pa>=base){
            u32 w[30]={0x300u,0x0002025eu, 1u,0x000f025fu, (pa-base)|(1u<<31),0x000f0227u, (u32)count,0x000f0228u,
                       0u,0x000f022au, 0x100u,0x00020229u, 0x100u,0x00020253u, 0u,0x00010245u, 1u,0x000f022fu,
                       1u,0x00010245u, 0u,0x00020229u, 0u,0x00020253u, 1u,0x000f0231u, 0u,0x0008025eu,
                       0u,0x0008025eu};
            GPUCMD_AddRawCommands(w,30u);
            *flags|=2u;
            sRawElements++;
            return;
        }
    }
    C3D_DrawElements(GPU_TRIANGLES,count,C3D_UNSIGNED_SHORT,indices);
}
void NitroPort_PicaStage(const char *s){stage(s);}
/* The 3D slider's stereo for the next scene (port_gx3d_image.c, before
 * NitroPort_PicaRender): 0 draws one eye; otherwise both, the left eye's
 * shift -strength and the right's +strength, nothing at the convergence
 * distance (the vertex shader's stereo uniform). */
static float sEyeStrength,sEyeConvergence=1.0f;
void NitroPort_PicaSetStereo(float strength,float convergence)
{
    sEyeStrength=strength;
    sEyeConvergence=convergence>0.0f?convergence:1.0f;
}
/* (the [gpuhang] line) What the frame last given to the GPU had. */
static char sHangNote[512];
const char *NitroPort_PicaHangNote(void){return sHangNote;}
const char *NitroPort_PicaStageNow(unsigned *first,unsigned *count,unsigned *draws)
{
    if(first)*first=__atomic_load_n(&sLastDrawFirst,__ATOMIC_RELAXED);
    if(count)*count=__atomic_load_n(&sLastDrawCount,__ATOMIC_RELAXED);
    if(draws)*draws=__atomic_load_n(&sDraws,__ATOMIC_RELAXED);
    return __atomic_load_n(&sStage,__ATOMIC_RELAXED);
}
static int room_for_draw(void)
{
    if(gpuCmdBufSize-gpuCmdBufOffset>DRAW_WORDS*4u)return 1;
    sDrawsCut++;
    return 0;
}
/* The command list's peak use and the draws left out since last asked. */
static float sCmdPeak;
static int sFramesOwn;   /* (the remaster's frames: NitroPort_PicaFrameOpen) */
void NitroPort_PicaCmdStats(float *peak,unsigned *cut)
{
    float now=sFramesOwn?0.0f:C3D_GetCmdBufUsage();
    if(now>sCmdPeak)sCmdPeak=now;
    if(peak)*peak=sCmdPeak;
    if(cut)*cut=sDrawsCut;
    sCmdPeak=0.0f;sDrawsCut=0;
}
void NitroPort_PicaNoteCmdUse(void)
{
    float now=C3D_GetCmdBufUsage();
    if(now>sCmdPeak)sCmdPeak=now;
}

/* ------------------------------------------------ the remaster's frames
 * The display (port_compose_pica.c) builds a frame's commands while the
 * GPU draws the frame before: two command lists, used in turn, and the
 * frame's GPU operations recorded in a queue of the display's own, run
 * once the frame before is done. citro3d's frames don't allow it
 * (C3D_FrameBegin waits for the GPU before a frame's commands may start,
 * into its one command list): they aren't used there. A list is cut by
 * citro3d's own C3Di_SplitFrame (with the framebuffer cache's flush, as
 * C3D_FrameSplit does). */
extern bool C3Di_SplitFrame(u32 **buf,u32 *size);

/* ------------------------------------------------ frames in flight
 * ("flight 1", PORT_FLIGHT) The 3D's thread builds a frame's commands while
 * the GPU still draws the frames before, instead of waiting for the GPU at
 * each C3D_FrameBegin (~230 ms a second of this thread's time with the
 * slider up and the in-between scenes on, 2026-11-28). citro3d's frames
 * can't: C3D_FrameBegin waits for its queue, stops and clears it, and
 * reuses its one command list. So, in this mode:
 *  - the commands go into two lists of our own, in turn (sFList); a list is
 *    written again only once the GPU has done with the frame in it;
 *  - each frame's lists, fills and transfers go onto citro3d's own GX queue
 *    (bound as ever), which is never stopped or cleared while it runs: a
 *    frame's operations are added after the frames before them and the
 *    queue run if it was idle (its entries made room for 1024, not 32,
 *    while it's ours); it's cleared only when it's idle;
 *  - its finish callback is ours (citro3d's stops and clears it whenever
 *    it runs dry outside a citro3d frame, which ours never are: entries
 *    added just then would be lost);
 *  - each command list split is handed over FLUSHED from the CPU's cache
 *    (C3Di_SplitFrame + GX_CMDLIST_FLUSH);
 *  - a target is drawn on without C3D_FrameDrawOn (which wants citro3d's
 *    frame): flight_draw_on;
 *  - the presents copy their screens' targets into the LCD framebuffers
 *    themselves, and the screens are swapped by the swap thread once the
 *    GPU has done that (citro3d's linked outputs are unlinked);
 *  - everything else (read-backs, the benchmark, the debug paths) still
 *    uses citro3d's frames and C3D_Sync*: C3D_FrameBegin waits for the
 *    GPU's whole queue first, so they're barriers, and their clears of the
 *    queue are noticed (flight_sync).
 * Where things stand on the queue: entry indices made absolute (sFBase +
 * the queue's own), sFEnd[k] the end of the frame last built in list k. */
static uint32_t sFrame;
static u32 sFlightFrame,sSafeFrame;
static void (*sGpuWait)(void);
#define FLISTS 3
#define FB_SETS 4
static u8 *sFbTop[FB_SETS][2],*sFbBottom[FB_SETS];
static volatile s32 sFbShown[2],sFbPresented[2];  /* (the newest set seq shown, presented: upper, lower) */
static s32 sFbSeq[2];                             /* (the 3D's thread's: the newest set seq written) */
static u32 sFListFrame[FLISTS];
static u32 sSwapLateTicks;   /* (sFrame at the end of the frame last built in each list) */
#define FLIST_WORDS (128u*1024u)
#define FQ_ENTRIES 1024u
extern u8 __C3D_Context[];   /* (its first member: citro3d's gxCmdQueue_s) */
static gxCmdQueue_s *fq(void){ return (gxCmdQueue_s*)(void*)__C3D_Context; }
static int sFlight;                         /* (this thread's: the mode now) */
static volatile int sFlightWanted=-1;       /* (-1: PORT_FLIGHT decides) */
static u32 *sFList[FLISTS];
static int sFCur;
static u64 sFEnd[FLISTS],sFBase,sFSubmitted;
static u16 sFSeen;
static gxCmdEntry_s *sFEntries,*sFOldEntries;
static u16 sFOldMax;
static void (*sFOldCallback)(gxCmdQueue_s*);
static void *sFOldUser;
static volatile u32 sFDrains;
static u32 sFFrames,sFWaits,sFWaitTicksLo,sFStalls,sFResyncs;
static u64 sFWaitTicks,sFWaitAll,sSwapLateAll;   /* (the All ones never reset: [gputhread]) */
static void flight_finish(gxCmdQueue_s *q)
{
    (void)q;
    __atomic_fetch_add(&sFDrains,1u,__ATOMIC_RELAXED);
}
/* (the queue cleared by someone else, citro3d's frames and C3D_Sync*,
 * which wait for it all first: everything before is done) */
static void flight_sync(void)
{
    gxCmdQueue_s *q=fq();
    if(q->numEntries<sFSeen){
        __atomic_store_n(&sFBase,sFSubmitted,__ATOMIC_RELEASE);
        sFResyncs++;
    }
    sFSeen=q->numEntries;
}
static u64 flight_done(void)
{
    return __atomic_load_n(&sFBase,__ATOMIC_ACQUIRE)+fq()->lastEntry;
}
/* Until the GPU has done everything up to the absolute entry `end'. */
static void flight_wait(u64 end)
{
    u64 t0=0;
    int n=0;
    for(;;){
        gxCmdQueue_s *q=fq();
        flight_sync();
        if(flight_done()>=end)break;
        if(gxCmdQueueWait(q,0)){
            /* (nothing running: what's left to do started, or, all done,
             * the count fixed) */
            if(q->lastEntry<q->numEntries){
                gxCmdQueueRun(q);
                if(n>2000)sFStalls++;
            }else{
                __atomic_store_n(&sFBase,end>q->lastEntry?end-q->lastEntry:sFBase,__ATOMIC_RELEASE);
                sFResyncs++;
                break;
            }
        }
        if(!t0)t0=svcGetSystemTick();
        svcSleepThread(100000);
        n++;
    }
    if(t0){
        sFWaits++;
        sFWaitTicks+=svcGetSystemTick()-t0;
        sFWaitAll+=svcGetSystemTick()-t0;
    }
}
static void flight_drain(void)
{
    if(sFlight)flight_wait(sFSubmitted);
}
static int sTexHalf;   /* (the staging area's half the frame being built uses: its list's) */
static void tex_staging_reset(void);
/* A frame's commands begun in the list after the last. */
static void flight_begin(void)
{
    gxCmdQueue_s *q=fq();
    int k=(sFCur+1)%FLISTS;
    flight_wait(sFEnd[k]);
    sSafeFrame=sFListFrame[k];
    flight_sync();
    if(q->numEntries>FQ_ENTRIES-96u)flight_wait(sFSubmitted);
    if(q->numEntries && q->lastEntry>=q->numEntries && gxCmdQueueWait(q,0)){
        /* (idle: emptied, its count carried) */
        __atomic_store_n(&sFBase,sFBase+q->numEntries,__ATOMIC_RELEASE);
        gxCmdQueueStop(q);
        gxCmdQueueClear(q);
        sFSeen=0;
    }
    sFCur=k;
    sTexHalf=k;
    tex_staging_reset();
    GPUCMD_SetBuffer(sFList[k],FLIST_WORDS,0);
}
/* The commands so far handed to the GPU (flushed), and the GPU started on
 * them if it was idle. */
static void flight_split(void)
{
    gxCmdQueue_s *q=fq();
    u32 *buf,size;
    if(C3Di_SplitFrame(&buf,&size))GX_ProcessCommandList(buf,size*4u,GX_CMDLIST_FLUSH);
    sFSubmitted=sFBase+q->numEntries;
    sFSeen=q->numEntries;
    gxCmdQueueRun(q);
}
static void flight_end(void)
{
    flight_split();
    sFEnd[sFCur]=sFSubmitted;
    sFListFrame[sFCur]=sFrame;
    sFlightFrame=sFrame;
    if(++sFFrames%600u==0u){
        NitroPort_Log("[flight] %lu frames: waited for the GPU %lu times, %lu ms in all; for a swap %lu ms; "
                      "restarted %lu, recounted %lu; queue drained %lu times; screens' sets written %ld %ld, "
                      "presented %ld %ld, shown %ld %ld",
                      (unsigned long)sFFrames,(unsigned long)sFWaits,
                      (unsigned long)(sFWaitTicks/(SYSCLOCK_ARM11/1000u)),
                      (unsigned long)(sSwapLateTicks/(SYSCLOCK_ARM11/1000u)),(unsigned long)sFStalls,
                      (unsigned long)sFResyncs,(unsigned long)__atomic_load_n(&sFDrains,__ATOMIC_RELAXED),
                      (long)sFbSeq[0],(long)sFbSeq[1],(long)sFbPresented[0],(long)sFbPresented[1],(long)sFbShown[0],
                      (long)sFbShown[1]);
        if(sFbTop[0][0]){
            /* (the upper screen's set shown: how many of its pixels aren't black) */
            int set;
            for(set=0;set<FB_SETS;set++){
                const u16 *px=(const u16*)(const void*)sFbTop[set][0];
                u32 i,lit=0;
                pica_invalidate(px,240u*400u*2u);
                for(i=0;i<240u*400u;i+=7u)lit+=px[i]!=0;
                NitroPort_Log("[flight] upper set %d: %lu of %lu sampled pixels not black%s",set,(unsigned long)lit,
                              (unsigned long)(240u*400u/7u+1u),set==(int)(sFbShown[0]%FB_SETS)?" (shown)":"");
            }
        }
        sFWaits=0;sFWaitTicks=0;sSwapLateTicks=0;
    }
}
static void flight_settle(void)
{
    flight_drain();
    sSafeFrame=sFlightFrame;
}
static void swap_main(void *arg);
static void swap_wait(void);
static int fb_alloc(void);

static Thread sSwapThread;
static LightEvent sSwapGo;
/* The mode switched (between frames, the 3D's thread): the queue drained
 * first. "flight 0/1", a debug command; PORT_FLIGHT at the start. */
static int sPresentAsync,sPresentVramOn;
static void flight_apply(void)
{
    gxCmdQueue_s *q=fq();
    int want=__atomic_load_n(&sFlightWanted,__ATOMIC_RELAXED);
    if(want<0){
        const char *v=getenv("PORT_FLIGHT");
        want=v==NULL || atoi(v)!=0;   /* (on unless PORT_FLIGHT=0) */
        __atomic_store_n(&sFlightWanted,want,__ATOMIC_RELAXED);
        NitroPort_Log("[flight] frames in flight %s (PORT_FLIGHT=0: off)",want?"on":"off");
    }
    if(want && (!sPresentAsync || sPresentVramOn))want=0;
    if(want==sFlight)return;
    if(want){
        int k;
        for(k=0;k<FLISTS;k++)if(!sFList[k])sFList[k]=linearAlloc(FLIST_WORDS*4u);
        if(!sFEntries)sFEntries=malloc(FQ_ENTRIES*sizeof(gxCmdEntry_s));
        if(!sSwapThread){
            s32 prio=0x30;
            svcGetThreadPriority(&prio,CUR_THREAD_HANDLE);
            LightEvent_Init(&sSwapGo,RESET_ONESHOT);
            sSwapThread=threadCreate(swap_main,NULL,8*1024,prio>0x19?prio-2:0x18,-2,false);
        }
        if(!sFList[0] || !sFList[1] || !sFList[FLISTS-1] || !sFEntries || !sSwapThread || !fb_alloc()){
            static int told;
            if(!told){told=1;NitroPort_Log("[flight] no memory for frames in flight: off");}
            __atomic_store_n(&sFlightWanted,0,__ATOMIC_RELAXED);
            return;
        }
        gxCmdQueueWait(q,-1);
        gxCmdQueueStop(q);
        gxCmdQueueClear(q);
        sFOldEntries=q->entries;
        sFOldMax=q->maxEntries;
        sFOldCallback=q->callback;
        sFOldUser=q->user;
        q->entries=sFEntries;
        q->maxEntries=FQ_ENTRIES;
        gxCmdQueueSetCallback(q,flight_finish,NULL);
        sFBase=sFSubmitted=0;
        sFSeen=0;
        for(k=0;k<FLISTS;k++){
            sFEnd[k]=0;
            sFListFrame[k]=sFrame;
        }
        sFlightFrame=sSafeFrame=sFrame;
        sGpuWait=flight_settle;
        sFramesOwn=1;
        for(k=0;k<2;k++){
            sFbSeq[k]=0;
            sFbShown[k]=sFbPresented[k]=0;
        }
        sFlight=1;
        NitroPort_Log("[flight] on: %u command lists of %u KB, the GX queue %u entries",(unsigned)FLISTS,
                      (unsigned)(FLIST_WORDS*4u/1024u),(unsigned)FQ_ENTRIES);
    }else{
        flight_drain();
        swap_wait();
        gxCmdQueueWait(q,-1);
        /* (gfx's framebuffers on the screens again, with what's on them now:
         * a screen is drawn again only when it changes) */
        {
            u16 w,h;
            u8 *fb;
            int t=(int)(sFbShown[0]%FB_SETS),b=(int)(sFbShown[1]%FB_SETS),e;
            int pass;
            /* (into both of each screen's: the one shown after the swap and
             * the one after it) */
            for(pass=0;pass<2;pass++){
                if(sFbShown[0]>0){
                    for(e=0;e<2;e++){
                        fb=gfxGetFramebuffer(GFX_TOP,e?GFX_RIGHT:GFX_LEFT,&w,&h);
                        if(fb && (u32)w*h==240u*400u){
                            pica_invalidate(sFbTop[t][e],240u*400u*2u);
                            memcpy(fb,sFbTop[t][e],240u*400u*2u);
                            pica_flush(fb,240u*400u*2u);
                        }
                    }
                    if(pass==0)gfxScreenSwapBuffers(GFX_TOP,true);
                }
                if(sFbShown[1]>0){
                    fb=gfxGetFramebuffer(GFX_BOTTOM,GFX_LEFT,&w,&h);
                    if(fb && (u32)w*h==240u*320u){
                        pica_invalidate(sFbBottom[b],240u*320u*2u);
                        memcpy(fb,sFbBottom[b],240u*320u*2u);
                        pica_flush(fb,240u*320u*2u);
                    }
                    if(pass==0)gfxScreenSwapBuffers(GFX_BOTTOM,false);
                }
            }
        }
        gxCmdQueueStop(q);
        gxCmdQueueClear(q);
        q->entries=sFOldEntries;
        q->maxEntries=sFOldMax;
        gxCmdQueueSetCallback(q,sFOldCallback,sFOldUser);
        sGpuWait=NULL;
        sFramesOwn=0;
        sFlightFrame=sSafeFrame=sFrame;
        sFlight=0;
        NitroPort_Log("[flight] off");
    }
}
static int sFlightNow(void)
{
    return sFlight;
}
void NitroPort_PicaSetFlight(int on)
{
    __atomic_store_n(&sFlightWanted,on!=0,__ATOMIC_RELAXED);
}
/* C3D_FrameDrawOn without citro3d's frame. */
static void flight_draw_on(C3D_RenderTarget *t)
{
    C3D_SetFrameBuf(&t->frameBuf);
    C3D_SetViewport(0,0,t->frameBuf.width,t->frameBuf.height);
}
static int frame_draw_on(C3D_RenderTarget *t)
{
    if(sFlight){
        flight_draw_on(t);
        return 1;
    }
    return C3D_FrameDrawOn(t);
}

/* The screens' own framebuffers (frames in flight): four sets a screen,
 * used in turn, in linear memory, RGB565 as gfx's, put on the LCDs with
 * gspPresentBuffer as gfx does (gfxPresentFramebuffer: the format, 32 for
 * the upper screen's 3D mode, 0x100 for linear memory; the right eye's
 * only with stereo). A present's targets are copied into a set once the
 * set's last picture can't be shown any more: the present three before
 * has been shown (with three sets, two before: presents waited ~8% of the
 * time for it, 53.3 against 55.3 frames a second with four, 2026-11-28) (applied at a V-blank: gspIsPresentPending). The swap thread
 * presents each present's sets once the GPU has copied into them (it looks
 * every 0.25 ms while there's any), and notes when they've been shown.
 * gfx's own two framebuffers are left as they are, and shown again when
 * the mode goes off. */
#define SWAP_RING 8
typedef struct SwapRec { u64 end; s32 top,bottom; int stereo; } SwapRec;
static SwapRec sSwapRing[SWAP_RING];
static volatile u32 sSwapHead,sSwapTail;          /* (records added by the 3D's thread, taken by the swap thread) */
static u32 sFbFlip[2];
static int sFbCleared;
/* The upper screen's rows the present's picture covers (the framebuffer's
 * rows are the screen's columns): 40 to 360 for the DS's picture at 320 x
 * 240 in the middle, its sides black, never drawn on (the targets cleared
 * at first, the framebuffers when made). Only those rows are copied: the
 * copies into the LCD framebuffers were ~1.3 ms of the GPU's an eye
 * (2026-11-28). 0, 400 when the picture isn't that. */
static int sFbBandLo,sFbBandHi=400;
/* The upper screen at 800 x 240 (libctru's "wide" mode) while the slider
 * is down: the present drawn in two halves into the eyes' two targets,
 * copied into one framebuffer of 800 rows (fb_alloc), presented without the
 * mode bits (swap_present). The 3D's 512 columns then show at 800, not
 * squeezed into 400; no slower in the field, walking or not (2026-12-09).
 * Not with the 3D effect (the modes exclude each other): the slider up, the
 * 3D mode at once; down, the 800 px mode after WIDE800_SETTLE presents of
 * it down (a slider resting at its bottom edge flickered between them
 * otherwise). Not on the original 2DS, whose screen hasn't the mode.
 * settings.txt's screen_800px (the C-Gear's cheat menu too) turns it off;
 * so do PORT_WIDE800=0, debug builds, and "wide800 0", a debug command. */
#define WIDE800_SETTLE 15
static int sWide800=-1;      /* (the mode wanted and possible: -1 not decided yet) */
static int sWide800Can=-1;   /* (the screen has it: not the original 2DS) */
static int sFlatPresents;
static int wide800_init(void);
void NitroPort_PicaSetWide800(int on)
{
    if(sWide800Can<0)(void)wide800_init();
    sWide800=on!=0 && sWide800Can;
}
static int wide800_init(void)
{
    const char *v=getenv("PORT_WIDE800");
    u8 model=0xFF;
    if(R_SUCCEEDED(cfguInit())){
        if(R_FAILED(CFGU_GetSystemModel(&model)))model=0xFF;
        cfguExit();
    }
    sWide800Can=model!=CFG_MODEL_2DS;
    if(!sWide800Can){
        NitroPort_Log("[present] the upper screen at 400 x 240: the original 2DS hasn't the 800 px mode");
        return 0;
    }
    if(!NitroPort_Option(NITRO_OPT_SCREEN_800PX)){
        NitroPort_Log("[present] the upper screen at 400 x 240 (settings.txt's screen_800px 0)");
        return 0;
    }
    if(v!=NULL && atoi(v)==0){
        NitroPort_Log("[present] the upper screen at 400 x 240 (PORT_WIDE800=0)");
        return 0;
    }
    /* (as an Old 3DS, at 400 unless PORT_WIDE800=1: its CPU is the limit) */
    if(v==NULL && NitroPort_O3dsMode()){
        NitroPort_Log("[present] the upper screen at 400 x 240 (an Old 3DS)");
        return 0;
    }
    NitroPort_Log("[present] the upper screen at 800 x 240 with the slider down (model %u)",(unsigned)model);
    return 1;
}
static volatile int sFbBandOn=1;
void NitroPort_PicaSetFbBand(int on)
{
    __atomic_store_n(&sFbBandOn,on!=0,__ATOMIC_RELAXED);
}
static volatile int sSwapQuit;
static int fb_alloc(void)
{
    int i;
    for(i=0;i<FB_SETS;i++){
        /* (the eyes' two in one block: in the 800 px mode one picture of
         * 800 rows, the left eye's target into its first 400, the right
         * eye's into the rest, sWide800) */
        if(!sFbTop[i][0]){
            sFbTop[i][0]=linearAlloc(240u*800u*2u);
            if(sFbTop[i][0])sFbTop[i][1]=sFbTop[i][0]+240u*400u*2u;
        }
        if(!sFbBottom[i])sFbBottom[i]=linearAlloc(240u*320u*2u);
        if(!sFbTop[i][0] || !sFbTop[i][1] || !sFbBottom[i])return 0;
    }
    if(!sFbCleared){
        /* (black: the upper screen's sides are never copied into again,
         * fb_band) */
        for(i=0;i<FB_SETS;i++){
            memset(sFbTop[i][0],0,240u*400u*2u);
            memset(sFbTop[i][1],0,240u*400u*2u);
            memset(sFbBottom[i],0,240u*320u*2u);
            pica_flush(sFbTop[i][0],240u*400u*2u);
            pica_flush(sFbTop[i][1],240u*400u*2u);
            pica_flush(sFbBottom[i],240u*320u*2u);
        }
        sFbCleared=1;
    }
    return 1;
}
/* The port's pictures over the upper screen (port_osd.c: the FPS counter)
 * drawn into its framebuffer once the GPU's copy is in: the cache's lines
 * there let go first (none of them written back over the copy), written
 * back after. */
static void osd_top(u8 *fb)
{
    int x0,x1;
    /* (the counter turned off while the game runs, the C-Gear's cheat menu:
     * its card cleared from the screen's left edge, which the GPU doesn't
     * draw over, in every framebuffer, for a few presents) */
    static int shown,clear;
    if(fb && PortOsd_Fps()<0){
        if(shown){shown=0;clear=16;}
        if(clear>0){
            clear--;
            /* (the card's corner only: the columns' ends, whichever way
             * up the screen's rotation keeps them) */
            int cx;
            pica_invalidate(fb,40u*240u*2u);
            for(cx=0;cx<40;cx++){
                memset(fb+(u32)cx*240u*2u,0,18u*2u);
                memset(fb+((u32)cx*240u+222u)*2u,0,18u*2u);
            }
            pica_flush(fb,40u*240u*2u);
        }
        return;
    }
    if(!fb)return;
    shown=1;
    pica_invalidate(fb,40u*240u*2u);
    if(PortOsd_DrawTop((uint16_t*)fb,&x0,&x1))pica_flush(fb+(u32)x0*240u*2u,(u32)(x1-x0)*240u*2u);
}
/* (stereo: 0 the left eye's picture alone, 1 both eyes', 2 one picture of
 * 800 x 240, sWide800: libctru's gfxPresentFramebuffer's mode bits, 32 the
 * 3D mode, none the 800 px mode) */
static void swap_present(int screen,s32 seq,int stereo)
{
    int set=(int)(seq%FB_SETS);
    if(screen==0){
        u8 *l=sFbTop[set][0],*r=stereo==1?sFbTop[set][1]:l;
        osd_top(l);
        if(r!=l)osd_top(r);
        gspPresentBuffer(GFX_TOP,sFbFlip[0]^=1u,l,r,240u*2u,GSP_RGB565_OES|(stereo==2?0u:32u)|0x100u);
    }else{
        gspPresentBuffer(GFX_BOTTOM,sFbFlip[1]^=1u,sFbBottom[set],sFbBottom[set],240u*2u,GSP_RGB565_OES|0x100u);
    }
    __atomic_store_n(&sFbPresented[screen],seq,__ATOMIC_RELEASE);
}
/* (frames in flight, main_3ds.c's pacer) One present a V-blank: a record's
 * sets go to the screens once the one before has been applied
 * (gspIsPresentPending), not over it; sSwapApplied counts those applied,
 * sSwapAwait the one submitted and not yet applied. */
static volatile int sSwapPaced;
static volatile u32 sSwapApplied;
static volatile int sSwapAwait,sSwapAwaitScreens;
void NitroPort_PicaSetSwapPaced(int on)
{
    __atomic_store_n(&sSwapPaced,on!=0,__ATOMIC_RELEASE);
}
static int swap_await_pending(void)
{
    return ((sSwapAwaitScreens&1) && gspIsPresentPending(GFX_TOP)) ||
           ((sSwapAwaitScreens&2) && gspIsPresentPending(GFX_BOTTOM));
}
/* The presents rendered by the GPU's thread and not yet on the screens
 * (records not yet submitted, and the one submitted and not applied), or
 * -1 outside frames in flight. */
int NitroPort_PicaPresentsAhead(void)
{
    if(!sFlight)return -1;
    return (int)(__atomic_load_n(&sSwapHead,__ATOMIC_ACQUIRE)-__atomic_load_n(&sSwapTail,__ATOMIC_ACQUIRE))+
           (__atomic_load_n(&sSwapAwait,__ATOMIC_ACQUIRE)?1:0);
}
u32 NitroPort_PicaSwapApplied(void)
{
    return __atomic_load_n(&sSwapApplied,__ATOMIC_ACQUIRE);
}
static void swap_main(void *arg)
{
    (void)arg;
    while(!sSwapQuit){
        LightEvent_Wait(&sSwapGo);
        for(;;){
            int busy=0,i;
            u32 tail=__atomic_load_n(&sSwapTail,__ATOMIC_ACQUIRE);
            if(sSwapQuit)break;
            if(tail!=__atomic_load_n(&sSwapHead,__ATOMIC_ACQUIRE)){
                const SwapRec *r=&sSwapRing[tail%SWAP_RING];
                busy=1;
                if(flight_done()>=r->end || (gxCmdQueueWait(fq(),0) && fq()->lastEntry>=fq()->numEntries)){
                    int paced=__atomic_load_n(&sSwapPaced,__ATOMIC_ACQUIRE);
                    if(!(paced && sSwapAwait && swap_await_pending())){
                        if(sSwapAwait){
                            __atomic_store_n(&sSwapApplied,sSwapApplied+1u,__ATOMIC_RELEASE);
                            __atomic_store_n(&sSwapAwait,0,__ATOMIC_RELEASE);
                        }
                        if(r->top>=0)swap_present(0,r->top,r->stereo);
                        if(r->bottom>=0)swap_present(1,r->bottom,0);
                        sSwapAwaitScreens=(r->top>=0?1:0)|(r->bottom>=0?2:0);
                        __atomic_store_n(&sSwapAwait,paced && sSwapAwaitScreens,__ATOMIC_RELEASE);
                        if(!paced)__atomic_store_n(&sSwapApplied,sSwapApplied+1u,__ATOMIC_RELEASE);
                        __atomic_store_n(&sSwapTail,tail+1u,__ATOMIC_RELEASE);
                        continue;
                    }
                }
            }
            if(sSwapAwait){
                /* (the one submitted: applied yet?) */
                if(!swap_await_pending()){
                    __atomic_store_n(&sSwapApplied,sSwapApplied+1u,__ATOMIC_RELEASE);
                    __atomic_store_n(&sSwapAwait,0,__ATOMIC_RELEASE);
                }else busy=1;
            }
            for(i=0;i<2;i++){
                s32 p=__atomic_load_n(&sFbPresented[i],__ATOMIC_ACQUIRE);
                if(p!=__atomic_load_n(&sFbShown[i],__ATOMIC_ACQUIRE)){
                    if(!gspIsPresentPending(i?GFX_BOTTOM:GFX_TOP))__atomic_store_n(&sFbShown[i],p,__ATOMIC_RELEASE);
                    else busy=1;
                }
            }
            if(!busy)break;
            svcSleepThread(250000);
        }
    }
}
/* (the 3D's thread) Until set seq `seq' of the screen may be written: the
 * present FB_SETS - 1 before shown (a second at most). */
static void fb_wait(int screen,s32 seq)
{
    u64 t0=0;
    while(seq>FB_SETS-1 && __atomic_load_n(&sFbShown[screen],__ATOMIC_ACQUIRE)<seq-(FB_SETS-1)){
        if(!t0)t0=svcGetSystemTick();
        LightEvent_Signal(&sSwapGo);
        svcSleepThread(100000);
        if(svcGetSystemTick()-t0>SYSCLOCK_ARM11)break;
    }
    if(t0){
        sSwapLateTicks+=(u32)(svcGetSystemTick()-t0);
        sSwapLateAll+=svcGetSystemTick()-t0;
    }
}
static void swap_wait(void)
{
    u64 t0=svcGetSystemTick();
    while(__atomic_load_n(&sSwapTail,__ATOMIC_ACQUIRE)!=__atomic_load_n(&sSwapHead,__ATOMIC_ACQUIRE) &&
          svcGetSystemTick()-t0<SYSCLOCK_ARM11){
        LightEvent_Signal(&sSwapGo);
        svcSleepThread(100000);
    }
}

extern void C3Di_RenderQueueWaitDone(void);
static uint32_t sFrame;   /* (DrawScene's count, below) */
static u32 *sFrameCmd[2];
static int sFrameCmdNow;
/* Textures and memory the GPU may still read: sFrame at the end of the
 * frame it was given last (sFlightFrame), at the end of the last it
 * finished (sSafeFrame); sGpuWait waits for it (NitroPort_PicaGpuWait). */
static u32 sFlightFrame,sSafeFrame;
static void (*sGpuWait)(void);

int NitroPort_PicaFramesInit(void)
{
    int i;
    for(i=0;i<2;i++){
        if(!sFrameCmd[i])sFrameCmd[i]=linearAlloc(CMDBUF_BYTES);
        if(!sFrameCmd[i])return 0;
    }
    sFramesOwn=1;
    return 1;
}

void NitroPort_PicaFrameOpen(void)
{
    sFrameCmdNow^=1;
    GPUCMD_SetBuffer(sFrameCmd[sFrameCmdNow],CMDBUF_BYTES/4u,0);
}

void NitroPort_PicaFrameSplit(void)
{
    u32 *buf,size;
    float use=1.0f-(float)(gpuCmdBufSize-gpuCmdBufOffset)/(float)(CMDBUF_BYTES/4u);   /* (of the whole list) */
    if(use>sCmdPeak)sCmdPeak=use;
    if(C3Di_SplitFrame(&buf,&size))GX_ProcessCommandList(buf,size*4u,GX_CMDLIST_FLUSH);
}

u32 NitroPort_PicaFrameClose(void)
{
    NitroPort_PicaFrameSplit();
    GPUCMD_SetBuffer(NULL,0,0);
    return sFrame;
}

void NitroPort_PicaFrameRunning(u32 mark)
{
    sFlightFrame=mark;
}

void NitroPort_PicaFrameDone(u32 mark)
{
    sSafeFrame=mark;
}

void NitroPort_PicaGpuWait(void (*wait)(void))
{
    sGpuWait=wait;
}

/* Before what the GPU may be reading is changed: a texture drawn in a
 * frame not known to be finished (but the one being built). */
static int in_flight(u32 frame)
{
    return (int32_t)(frame-sSafeFrame)>0 && (int32_t)(frame-sFlightFrame)<=0;
}
static void settle(void)
{
    if(sGpuWait && sFlightFrame!=sSafeFrame)sGpuWait();
}

void NitroPort_PicaFramesFree(void)
{
    int i;
    for(i=0;i<2;i++){
        if(sFrameCmd[i])linearFree(sFrameCmd[i]);
        sFrameCmd[i]=NULL;
    }
    sFramesOwn=0;
    sGpuWait=NULL;
}

/* A scene has at most 4096 triangles; a batch per triangle at worst. */
#define MAX_BATCHES NITRO_GX3D_MAX_TRIANGLES
/* After them, the sun shadows' own (NitroGx3dScene.shadow_triangles): their
 * vertices after the scene's, their batches after its. */
#define SHADOW_VERTICES (3u*NITRO_GX3D_MAX_SHADOW_TRIANGLES+3u*SHADOW_CARD_TRIANGLES)
#define SHADOW_BATCHES (2048u+SHADOW_CARD_BATCHES)
/* and the cards' copies turned to the sun (NitroPort_ShadowCards) */
#define SHADOW_CARD_TRIANGLES 512u
#define SHADOW_CARD_BATCHES 256u

/* The texture cache: converted textures stay while their source bytes hash
 * the same. Least recently used ones go when over budget. */
#define TEX_CACHE_ENTRIES 256
static int sTexVram=-1;
/* The DS's textures in VRAM, where the GPU reads them faster than from
 * FCRAM (the scene's texture changes were half its GPU time in the city,
 * 2026-11-28). The CPU can't write VRAM: a texture is converted into this
 * linear staging area and copied in by the GPU (GX_TextureCopy), queued in
 * the frame after its draws so far (C3D_SyncTextureCopy splits the frame
 * there; outside a frame it waits). The staging area is reused once the
 * GPU has done with the frames that read it: after a C3D_FrameBegin of
 * this thread, which waits for them (tex_staging_reset). A texture that
 * doesn't fit in it, or in VRAM above TEX_VRAM_RESERVE, stays in FCRAM.
 * "texvram 0/1", a debug command (the textures made again). */
#define TEX_STAGING_BYTES (2u*1024u*1024u)
#define TEX_VRAM_RESERVE (256u*1024u)
#define TEX_STAGING_PART ((TEX_STAGING_BYTES/3u)&~127u)   /* (frames in flight: each command list's own) */
static u8 *sTexStaging;
static size_t sTexStagingAt;
static u32 sTexVramMade,sTexVramBytes;
static volatile int sTexVramWanted=1;
/* (copies queued in this frame: two entries of citro3d's queue each, a
 * split of the command list and the copy; the queue has 32, and one more
 * than that stops the program, svcBreak: past TEX_FRAME_COPIES, textures
 * go to FCRAM) */
#define TEX_FRAME_COPIES 6u
static u32 sTexFrameCopies,sTexCopiesQueued,sTexCopiesSync;
static void tex_staging_reset(void)
{
    sTexStagingAt=0;
    sTexFrameCopies=0;
}
/* (frames in flight: each command list's frame its own half of the
 * staging area, free again once the GPU's done with that frame) */
static u8 *tex_staging_base(void)
{
    return sTexStaging+(sFlight?(size_t)sTexHalf*TEX_STAGING_PART:0u);
}
static size_t tex_staging_cap(void)
{
    return sFlight?TEX_STAGING_PART:TEX_STAGING_BYTES;
}
/* (DrawScene: between its C3D_FrameBegin and C3D_FrameEnd) */
static int sSceneFrameOpen;
/* Whether a texture of this many bytes can be copied into VRAM now. */
static int tex_vram_room(size_t bytes)
{
    return sTexStaging && sTexStagingAt+bytes<=tex_staging_cap() &&
           (!sSceneFrameOpen || sTexFrameCopies<(sFlight?48u:TEX_FRAME_COPIES));
}
/* bytes from the staging area into VRAM. In a frame: the command list so
 * far handed to the GPU, FLUSHED from the CPU's cache (citro3d's own
 * C3D_SyncTextureCopy splits a frame without the flush: the GPU could read
 * a stale command list, the likely cause of the console's GPU hangs at
 * transfers queued after a frame's draws, which the emulator, without
 * caches, never showed), then the copy queued after it. */
static void tex_copy_in(const void *from,void *to,u32 bytes)
{
    if(sSceneFrameOpen){
        u32 *buf,size;
        if(C3Di_SplitFrame(&buf,&size))GX_ProcessCommandList(buf,size*4u,GX_CMDLIST_FLUSH);
        if(sFlight)gxCmdQueueRun(fq());
        GX_TextureCopy((u32*)from,GX_BUFFER_DIM(bytes/16u,0),(u32*)to,GX_BUFFER_DIM(bytes/16u,0),bytes,8);
        sTexFrameCopies++;
        sTexCopiesQueued++;
    }else{
        sTexCopiesSync++;
        C3D_SyncTextureCopy((u32*)from,GX_BUFFER_DIM(bytes/16u,0),(u32*)to,GX_BUFFER_DIM(bytes/16u,0),bytes,8);
    }
}
u32 sTexInVram;
#define TEX_CACHE_BYTES   (8u*1024u*1024u)

typedef struct TexEntry {
    int used;
    uint32_t param, palette, hash;
    uint32_t checkedFrame, lastFrame;
    size_t bytes;
    unsigned scale;    /* texels a DS texel: 1, or 2 (sTexMode 2 and 3) */
    int filtered;      /* sampled with the bilinear filter */
    int holes;         /* some texels not fully opaque (its shape needs the alpha test) */
    int packed;        /* RGBA5551 (NitroPort_Gx3dTexIs5551, not filtered), else RGBA8 */
    /* sTexMode 3: XBRZ_WAITING its texels 2x2 for now, its xBRZ to come
     * (from xbrzAfter, a system tick: a texture that keeps changing waits
     * until it stops), XBRZ_DONE */
    int xbrz;
    u64 xbrzAfter,convertedAt;
    u32 conversions;   /* (each conversion's number: an xBRZ begun before is out of date) */
    int vram;          /* in VRAM (tex_to_vram): converted into the staging area, copied in by the GPU */
    C3D_Tex tex;
} TexEntry;
enum { XBRZ_NONE, XBRZ_WAITING, XBRZ_DONE };

/* How the compose path's textures are sampled (NitroPort_PicaTextureFilter,
 * after remaster.txt's filter): 0 as the DS, nearest; 1 smooth, bilinear;
 * 2 sharp: each texel 2x2 and bilinear, the DS's texels sharp with their
 * borders a texel soft, as the 2D is drawn. Drawn 1.25 times the DS's
 * size, a nearest texel is one pixel or two, and which ones changed as the
 * picture moved: the opening's flyover shimmered ("jittery") against its
 * fog, which is 2D (October 2026). 3 xbrz: 2x by xBRZ (edges and curves
 * smooth, port_xbrz.c), nearest, RGBA5551 where the DS's format allows:
 * half sharp's memory and what the GPU reads, and no neighbouring texels
 * filtered in at polygons' edges (sharp's lines). Worked out a little each
 * scene (xbrz_work), the texture's texels 2x2 meanwhile. 4 xbrz smooth: the
 * same, bilinear (no shimmer as the picture moves; sharp's lines may be
 * back). The classic path: nearest. */
static int sTexMode;
static uint32_t *sTexLinear, *sTexTiled;   /* (for converting: heap, grown as needed) */
static size_t sTexLinearWords, sTexTiledWords;
/* filter3d xbrz: the texture being worked on (xbrz_work), where it's got
 * to (pass 0 or 1, row), its texels, the corners' blends, the output. */
static struct {
    TexEntry *e;
    u32 conversions,param,palette;
    unsigned w,h,phase,row;
    int wrapS,wrapT;
    uint32_t *src,*out,*info;   /* (info: a byte a texel) */
    size_t srcWords,outWords,infoWords;
} sXbrz;
static int sXbrzWorked;   /* (once a scene prepared) */
/* The bound texture's cut for opaque pixels: a filtered texture's edges
 * are half see-through; the DS's texel boundary is at alpha one half. */
static int sBoundCut;
/* ... and whether it has see-through texels (TexEntry.holes) */
static int sBoundHoles;

/* The texture on unit 0 as bound here, so it's bound only when it
 * changes: citro3d clears the GPU's texture cache each time a texture is
 * bound, the same one or none (it was, for each batch of each of a
 * frame's nine draws of its polygons). Not known at the start of a
 * scene's draw (the compositor binds its own), nor after a texture is made
 * again (its C3D_Tex may describe other memory now). */
static C3D_Tex *sBoundTex;
static int sBoundTexKnown;
/* PORT_GPU_AB's texture log (NitroPort_PicaTexLog): each new texture, its
 * parameters, size, format, whether any texel isn't fully opaque, and its
 * first eight RGBA8 texels. */
static int sTexLog;

void NitroPort_PicaTexLog(int on)
{
    sTexLog=on;
}

/* PORT_GPU_BATCHLOG (NitroPort_PicaBatchLog): each batch of the next
 * scenes, its screen box, its vertices' W range and their DS depths'
 * range ([pbat] lines). One texture's batches (the given param), or every
 * batch (0xFFFFFFFF). The scenes are logged once each, 24 at most. */
static int sBatchLog;
static uint32_t sBatchLogTex;
static uint32_t sBatchLogSerial;
static unsigned sBatchLogScenes;
/* PORT_GPU_SKIPTEX (NitroPort_PicaSkipTex): this texture's batches are
 * left out of the draw (what a scene looks like without them). */
static uint32_t sSkipTex;
/* PORT_GPU_AB's depth readback (NitroPort_PicaAbDepth): every drawn
 * scene's depth/stencil buffer is copied to sDepthIds even without edge
 * marking, so the A/B harness can read the PICA's stored depths at the
 * probe pixels ([probe] lines, main_3ds.c). */
static int sAbDepthRead;
/* (declared again below, near normalize_depth; the depths
 * NitroPort_Gx3dBuildBatchesDepths left, for batch_box) */
static float sVertexDepth[NITRO_GX3D_PICA_MAX_VERTICES];

void NitroPort_PicaAbDepth(int on)
{
    sAbDepthRead=on!=0;
}

void NitroPort_PicaBatchLog(uint32_t tex)
{
    sBatchLog=tex!=0u;
    sBatchLogTex=tex;
    sBatchLogSerial=0xFFFFFFFFu;
    sBatchLogScenes=0;
}

void NitroPort_PicaSkipTex(uint32_t tex)
{
    sSkipTex=tex;
}

/* One batch's screen box, its vertices' W range and their depths' range.
 * Vertices with w <= 0 (behind the camera) have no screen place; they're
 * left out of the box and counted in *bad. */
static void batch_box(const NitroGx3dGpuVertex *v,const NitroGx3dBatch *batch,
                      int *x0,int *y0,int *x1,int *y1,
                      float *wlo,float *whi,float *dlo,float *dhi,unsigned *bad)
{
    float lo=1.0e30f,hi=-1.0e30f,dl=1.0e30f,dh=-1.0e30f;
    unsigned i;
    *x0=GX3D_W;*y0=GX3D_H;*x1=-1;*y1=-1;*bad=0;
    for(i=0;i<batch->count;i++){
        const float *p=v[batch->first+i].position;
        float w=p[3],d=sVertexDepth[batch->first+i];
        if(d<dl)dl=d;
        if(d>dh)dh=d;
        if(!(w>0.0f)){
            (*bad)++;
            continue;
        }
        {
            float nx=p[0]/w,ny=p[1]/w;
            int x=(int)((nx+1.0f)*0.5f*(float)GX3D_W);
            int y=(int)((1.0f-ny)*0.5f*(float)GX3D_H);
            if(x<0)x=0;
            if(x>GX3D_W)x=GX3D_W;
            if(y<0)y=0;
            if(y>GX3D_H)y=GX3D_H;
            if(x<*x0)*x0=x;
            if(x>*x1)*x1=x;
            if(y<*y0)*y0=y;
            if(y>*y1)*y1=y;
        }
        if(w<lo)lo=w;
        if(w>hi)hi=w;
    }
    if(lo>hi)lo=hi=0.0f;
    if(dl>dh)dl=dh=0.0f;
    *wlo=lo;*whi=hi;*dlo=dl;*dhi=dh;
}

/* The prepared scene's batches logged, for the batch-log switch. */
static void log_batches(uint32_t serial,const NitroGx3dGpuVertex *v,
                        const NitroGx3dBatch *batches,size_t nbatches,
                        uint32_t disp3dcnt)
{
    size_t b;
    NitroPort_Log("[pbat] scene %lu, %u batches, disp3dcnt %08lx (shading %s, bit1 %lu)",
                  (unsigned long)serial,(unsigned)nbatches,(unsigned long)disp3dcnt,
                  (disp3dcnt & 2u) ? "highlight" : "toon",(unsigned long)((disp3dcnt>>1)&1u));
    for(b=0;b<nbatches;b++){
        const NitroGx3dBatch *batch=&batches[b];
        int x0,y0,x1,y1;
        float wlo,whi,dlo,dhi;
        unsigned bad;
        if(sBatchLogTex!=0xFFFFFFFFu && batch->texture_param!=sBatchLogTex)continue;
        batch_box(v,batch,&x0,&y0,&x1,&y1,&wlo,&whi,&dlo,&dhi,&bad);
        NitroPort_Log("[pbat] b%u tex %08lx pltt %08lx attr %08lx transl %u, %u verts, "
                      "box %d,%d..%d,%d, w %g..%g, d %g..%g, w<=0 %u",
                      (unsigned)b,(unsigned long)batch->texture_param,
                      (unsigned long)batch->palette_base,(unsigned long)batch->polygon_attr,
                      (unsigned)batch->translucent,(unsigned)batch->count,
                      x0,y0,x1,y1,(double)wlo,(double)whi,(double)dlo,(double)dhi,bad);
    }
}

static void bind_tex(C3D_Tex *tex)
{
    if(sBoundTexKnown && tex==sBoundTex)return;
    if(sGpuExp==3 && sBoundTexKnown)return;   /* ("gpuexp 3": the first texture for all) */
    sProfBinds++;
    direct_tex_bind(tex);
    sBoundTex=tex;
    sBoundTexKnown=1;
}


/* bin2s emits these from picasso's gx3d_passthrough.shbin. */
extern const u8 gx3d_passthrough_shbin[];
extern const u32 gx3d_passthrough_shbin_size;

/* All of these are worker-owned; neither game nor compositor touches them. */
static C3D_RenderTarget *sTarget;
/* (PORT_3D_SCALE=2, debug builds: the 3D drawn at twice the DS's size each
 * way, 512 x 384, and halved by the colour's read-back transfer: what the
 * GPU's time a scene is then, for the native resolution's plan. The
 * outlines off (their depth and IDs can't be halved).) */
static int sScale3d=1;
/* The 3D's ring for the GPU's compose: drawn into these textures (at the
 * 3DS's resolution 512 x 256, the DS's picture in their first RING_ROWS
 * rows; at the DS's size 256 x 256, in the first 192: scene2x_init), one
 * after another, each with a depth/stencil of its own; each tagged with the
 * read-back image (for the CPU's paths) made from it. The compose finds a
 * picture's by that image; one drawn over since (a newer scene) isn't, and
 * the compose takes the newest scene's instead. */
/* (four: with the slider up a scene takes two, and the present still
 * composing the one before mustn't find its eyes drawn over. With the
 * in-between scenes too a scene takes four, which the 3D drawn into the
 * screens doesn't compose from (the ring is its fallback); six left no
 * VRAM for the upper screen's depth buffers and the canvases) */
#define SCENE2X_MAX 4   /* (6 for the present queue took the VRAM of the sharp scaling and the GPU compose: no wide screen, 2026-12-04) */
static C3D_Tex sScene2x[SCENE2X_MAX];
static C3D_RenderTarget *sScene2xT[SCENE2X_MAX];
static const u32 *volatile sScene2xImage[SCENE2X_MAX];
/* (the slot's scene made for a wider view: its NitroGx3dScene.screen_width,
 * the DS pixels its 512 columns are, the DS's 256 in the middle; 0 for the
 * DS's own) */
static volatile u16 sScene2xWide[SCENE2X_MAX];
static int sScene2xCount,sScene2xNext;
/* (each slot's scene in the order they were made, and its eye: the newest
 * found when a present's own is drawn over, scene2x_newest) */
static u32 sScene2xSeq[SCENE2X_MAX],sScene2xSeqNext;
static u8 sScene2xEye[SCENE2X_MAX];
u32 NitroPort_PicaScene2xUsed,NitroPort_PicaScene2xMissed;
/* (the "scale2x 0|1" debug command: the ring left aside, the DS's size
 * drawn, from the next scene: one moment both ways compared) */
static int sScene2xOn=1;
void NitroPort_PicaSetScene2x(int on)
{
    __atomic_store_n(&sScene2xOn,on!=0,__ATOMIC_RELAXED);
}

static int sRingSize=512;   /* (the ring's textures: 256 x 256 at the DS's size, 512 x 256 at twice) */
/* (the 3D's rows at twice the width: RING_ROWS of the 512 x 256 texture's
 * 256, from its top (the memory's start); the DS's 192 lines over them) */
#define RING_ROWS 216
static int sRingRows=192;
/* (the part of a ring texture's rows the DS's 192 lines take, from its top:
 * 192 of 256 at the DS's size, RING_ROWS of 256 at twice the width) */
static float sRingRowsFrac=0.75f;
/* (the part of a ring slot's render target the DS's clip space takes, from
 * its top: at the DS's size 192 of the 256 rows; at twice the width the
 * target is RING_ROWS rows, all of it) */
static float sRingViewFrac=0.75f;
/* The 3D's ring: each slot a texture and a depth/stencil buffer of its own,
 * in VRAM (citro3d makes render targets only there). At the DS's size 256 x
 * 256, 512 KB a slot. At the 3DS's resolution 512 columns and RING_ROWS
 * rows, 864 KB a slot: four of them. Four, not three of 512 x 256 (1 MB
 * each, what VRAM had room for): with the slider up a scene takes two (its
 * eyes), and three held a scene and a half: four presents in ten found
 * their scene drawn over, the eyes of two moments (the picture flickering
 * left and right) and the DS's narrower picture now and then, 2026-12-09.
 * The texture is 512 x 256 for the GPU, its memory only the rows drawn (the
 * rows after them never sampled: the next allocation's).
 *
 * VRAM is two banks of 3 MB, libctru's allocator a pool each, a plain
 * allocation going to the one with more free: left to it, the free space
 * ended split between them and the lower screen's buffer fit in neither.
 * Placed: the slots' depths and two of the sharp scaling's textures in the
 * first bank; the slots' colours, the third, the effects' snapshot and the
 * screens' buffers in the second (scene2x_init, sharp_prealloc). Each
 * allocation checked against the space left first: libctru's allocator,
 * asked past VRAM's end, gave the first slot's memory again and counted it
 * free, the picture blue and striped (2026-12-08). The depth is set by
 * port_pica_abi.c: citro3d's C3D_FrameBuf has enum fields, laid out
 * otherwise in the port (-fno-short-enums), and its inline setter wrote the
 * depth's format and write mask past libctru's (no 3D on a 3DS, the
 * screen the clear's one colour; Azahar drew it). */
#define RING_VRAM_RESERVE (2048u*1024u)
static void *sScene2xMem[SCENE2X_MAX][2];   /* (at twice the width: the colour's and the depth's VRAM) */
static void *sScene2xDepthPre[SCENE2X_MAX];   /* (the depths, made first: scene2x_init) */
static void scene2x_free(int i)
{
    C3D_RenderTargetDelete(sScene2xT[i]);
    sScene2xT[i]=NULL;
    if(sScene2xMem[i][0]){
        vramFree(sScene2xMem[i][0]);
        vramFree(sScene2xMem[i][1]);
        sScene2xMem[i][0]=sScene2xMem[i][1]=NULL;
    }else{
        C3D_TexDelete(&sScene2x[i]);
    }
}
/* (at twice the width) Slot i's texture and target: the texture's
 * parameters as citro3d makes them (made in linear memory, freed), its data
 * RING_ROWS rows of VRAM in the second bank; the target those rows, the
 * depth made for it (sScene2xDepthPre). */
static int scene2x_make_wide(int i)
{
    u32 bytes=512u*RING_ROWS*4u;
    void *color,*depth=sScene2xDepthPre[i];
    if(!depth)return 0;
    sScene2xDepthPre[i]=NULL;
    color=vramAllocAt(bytes,VRAM_ALLOC_B);
    if(!color){
        vramFree(depth);
        return 0;
    }
    if(!C3D_TexInit(&sScene2x[i],512,256,GPU_RGBA8)){
        vramFree(depth);
        vramFree(color);
        return 0;
    }
    linearFree(sScene2x[i].data);
    sScene2x[i].data=color;
    sScene2xMem[i][0]=color;
    sScene2xMem[i][1]=depth;
    sScene2xT[i]=C3D_RenderTargetCreateFromTex(&sScene2x[i],GPU_TEXFACE_2D,0,(C3D_DEPTHTYPE)-1);
    if(!sScene2xT[i] || !NitroPort_PicaTargetSetDepth(sScene2xT[i],depth,RING_ROWS)){
        if(sScene2xT[i])C3D_RenderTargetDelete(sScene2xT[i]);
        sScene2xT[i]=NULL;
        vramFree(depth);
        vramFree(color);
        sScene2xMem[i][0]=sScene2xMem[i][1]=NULL;
        return 0;
    }
    return 1;
}
static C3D_Tex sPresentSharp[3];
static int capture_alloc(void);
static int sSharpPre;   /* (sPresentSharp made by scene2x_init, VRAM placed) */
/* (the largest block bank pos has free, to 128 bytes) */
static u32 vram_bank_largest(vramAllocPos pos)
{
    u32 lo=0,hi=0x300000u;
    while(hi-lo>128u){
        u32 mid=(lo+hi)/2u&~127u;
        void *p=vramAllocAt(mid,pos);
        if(p){
            vramFree(p);
            lo=mid;
        }else{
            hi=mid;
        }
    }
    return lo;
}
/* (at twice the width) The sharp scaling's three 512 x 512 textures, made
 * with the ring, the first firstInA in the first bank (the second held
 * meanwhile: a plain allocation goes to the bank with more free); made
 * later (present_init) the screens' buffers had broken the room up. */
static void sharp_prealloc(int firstInA)
{
    int k;
    void *pin=NULL;
    if(firstInA>0){
        u32 b=vram_bank_largest(VRAM_ALLOC_B);
        if(b)pin=vramAllocAt(b,VRAM_ALLOC_B);
    }
    for(k=0;k<3;k++){
        if(k==firstInA && pin){
            vramFree(pin);
            pin=NULL;
        }
        if(!C3D_TexInitVRAM(&sPresentSharp[k],512,512,GPU_RGB565)){
            if(pin)vramFree(pin);
            while(--k>=0)C3D_TexDelete(&sPresentSharp[k]);
            return;
        }
    }
    if(pin)vramFree(pin);
    sSharpPre=1;
}
static void scene2x_init(int size)
{
    int i;
    sRingSize=size;
    sRingRows=size==512?RING_ROWS:192;
    sRingRowsFrac=size==512?(float)RING_ROWS/256.0f:0.75f;
    sRingViewFrac=size==512?1.0f:0.75f;
    {
        /* (libctru makes its VRAM pool at the first allocation: before it
         * vramSpaceFree says 0) */
        void *first=vramAlloc(16);
        if(first)vramFree(first);
    }
    if(size==512){
        /* (the depths first, in the first bank, as many slots as leave
         * RING_VRAM_RESERVE; two of the sharp textures the rest of it) */
        u32 slot=2u*512u*RING_ROWS*4u;
        int n=0;
        while(n<SCENE2X_MAX && vramSpaceFree()>=(u32)(n+1)*slot+RING_VRAM_RESERVE)n++;
        for(i=0;i<n;i++)if(!(sScene2xDepthPre[i]=vramAllocAt(slot/2u,VRAM_ALLOC_A)))break;
        sharp_prealloc(2);
    }
    for(i=0;i<SCENE2X_MAX;i++){
        if(size==512){
            if(!scene2x_make_wide(i))break;
        }else{
            if(vramSpaceFree()<256u*256u*8u)break;
            if(!C3D_TexInitVRAM(&sScene2x[i],256,256,GPU_RGBA8))break;
            sScene2xT[i]=C3D_RenderTargetCreateFromTex(&sScene2x[i],GPU_TEXFACE_2D,0,GPU_RB_DEPTH24_STENCIL8);
            if(!sScene2xT[i]){
                C3D_TexDelete(&sScene2x[i]);
                break;
            }
        }
        /* (at the DS's size read as its uploaded copy was) */
        C3D_TexSetFilter(&sScene2x[i],size==512?GPU_LINEAR:GPU_NEAREST,size==512?GPU_LINEAR:GPU_NEAREST);
        C3D_TexSetWrap(&sScene2x[i],GPU_CLAMP_TO_EDGE,GPU_CLAMP_TO_EDGE);
    }
    sScene2xCount=i;
    if(sScene2xCount<2){
        NitroPort_Log("[gx3d] VRAM for only %d of the 3D's %d x %d textures: drawn as before",sScene2xCount,size,
                      size==512?RING_ROWS:size);
        while(i>0)scene2x_free(--i);
        sScene2xCount=0;
        return;
    }
    for(i=0;i<SCENE2X_MAX;i++){
        if(sScene2xDepthPre[i]){
            vramFree(sScene2xDepthPre[i]);
            sScene2xDepthPre[i]=NULL;
        }
    }
    if(size==512){
        if(!sSharpPre)sharp_prealloc(0);
        (void)capture_alloc();   /* (the effects' snapshot: its 256 KB before the game's textures take the rest) */
    }
    NitroPort_Log("[gx3d] the 3D drawn at %d x %d into %d textures for the compose (%lu bytes of VRAM left)",
                  size,size==512?RING_ROWS:192,sScene2xCount,(unsigned long)vramSpaceFree());
}

/* (the compose) The 2x texture made with the read-back image src, or NULL. */
/* (a ring slot's texture has its scene drawn in: with the 3D drawn into
 * the screens a scene is only recorded, and drawn into its slot when
 * something needs the texture: d3d_materialize) */
static int sScene2xDrawn[SCENE2X_MAX];
static int d3d_materialize(const u32 *src);
/* (the slot made last with the image src as its tag, or -1: the image
 * buffers are few (the first free one taken each time), so several slots
 * of the ring can have the same tag, and the first found was often an
 * older scene: the camera jumped back for a frame with the slider up) */
static int scene2x_find(const u32 *src)
{
    int i,best=-1;
    if(!src)return -1;
    for(i=0;i<sScene2xCount;i++)
        if(sScene2xImage[i]==src && (best<0 || (s32)(sScene2xSeq[i]-sScene2xSeq[best])>0))best=i;
    return best;
}
/* (the slot made last with the tag src for that eye, or -1: an image buffer
 * is one eye's tag in one scene and the other's in the next) */
static int scene2x_find_eye(const u32 *src,int eye)
{
    int i,best=-1;
    if(!src)return -1;
    for(i=0;i<sScene2xCount;i++)
        if(sScene2xImage[i]==src && sScene2xEye[i]==eye && (best<0 || (s32)(sScene2xSeq[i]-sScene2xSeq[best])>0))best=i;
    return best;
}
/* (the right eye's slot of the scene whose left eye is slot i: made right
 * after it, or -1) */
static int scene2x_pair(int i)
{
    int j;
    if(i<0)return -1;
    for(j=0;j<sScene2xCount;j++)
        if(sScene2xEye[j]==1 && sScene2xImage[j] && sScene2xSeq[j]==sScene2xSeq[i]+1)return j;
    return -1;
}
/* (slot i's texture, drawn into first if it was only recorded; NULL none) */
static C3D_Tex *scene2x_slot_tex(int i,const u32 *src)
{
    if(i<0)return NULL;
    if(!sScene2xDrawn[i] && !d3d_materialize(src))return NULL;
    return &sScene2x[i];
}
static C3D_Tex *scene2x_of(const u32 *src)
{
    int i=scene2x_find(src);
    if(i<0)return NULL;
    if(!sScene2xDrawn[i] && !d3d_materialize(src))return NULL;
    return &sScene2x[i];
}
/* (the compose) The newest wider view's 2x textures in the ring, drawn:
 * the left eye's, and with stereo the right eye's of the same scene (the
 * slot made after it, the same width). 0 if there's none. */
static int scene2x_pair(int s0);
/* (the 3D at the 3DS's resolution) The newest drawn scene's slots, of any
 * width: *s0 its left eye's (the only with the slider down), *s1 its right
 * eye's (the left's when its own is gone). 0 if none. */
static int scene2x_newest_any(int stereo,int *s0,int *s1)
{
    int i,best=-1;
    for(i=0;i<sScene2xCount;i++){
        if(sScene2xEye[i]!=0 || !sScene2xImage[i] || !sScene2xDrawn[i])continue;
        if(best<0 || (s32)(sScene2xSeq[i]-sScene2xSeq[best])>0)best=i;
    }
    if(best<0)return 0;
    *s0=best;
    *s1=best;
    if(stereo){
        int p=scene2x_pair(best);
        if(p>=0 && sScene2xDrawn[p])*s1=p;
    }
    return 1;
}
static int scene2x_newest(int stereo,C3D_Tex **t0,C3D_Tex **t1)
{
    int i,j,best=-1,bestR=-1;
    for(i=0;i<sScene2xCount;i++){
        if(sScene2xEye[i]!=0 || !sScene2xImage[i] || !sScene2xDrawn[i] || !sScene2xWide[i])continue;
        if(best>=0 && (s32)(sScene2xSeq[i]-sScene2xSeq[best])<0)continue;
        if(stereo){
            int r=-1;
            for(j=0;j<sScene2xCount;j++)
                if(sScene2xEye[j]==1 && sScene2xImage[j] && sScene2xDrawn[j] && sScene2xSeq[j]==sScene2xSeq[i]+1 &&
                   sScene2xWide[j]==sScene2xWide[i])r=j;
            if(r<0)continue;
            bestR=r;
        }
        best=i;
    }
    if(best<0)return 0;
    *t0=&sScene2x[best];
    *t1=stereo?&sScene2x[bestR]:NULL;
    return sScene2xWide[best];
}
/* The ring's next slot for a scene's eye: the next in turn that no present
 * still waiting needs (NitroPort_PresentNeeds3d; with the slider up and
 * in-between scenes the ring went round before the present that chose a
 * scene was drawn, and showed another), or the next in turn if all are. */
extern int NitroPort_PresentNeeds3d(const u32 *image);
u32 NitroPort_PicaRingSkipped;
static int scene2x_next_slot(void)
{
    int tries,cand=sScene2xNext;
    for(tries=0;tries<sScene2xCount;tries++){
        int c=(sScene2xNext+tries)%sScene2xCount;
        int e0=sScene2xImage[c]?scene2x_find_eye(sScene2xImage[c],0):-1;
        /* (kept: the newest left eye with its tag that a present needs, or
         * that one's right eye) */
        int keep=0;
        if(sScene2xImage[c] && NitroPort_PresentNeeds3d(sScene2xImage[c]))
            keep=sScene2xEye[c]==0?e0==c:scene2x_find_eye(sScene2xImage[c],1)==c;
        if(!keep){
            cand=c;
            break;
        }
        NitroPort_PicaRingSkipped++;
    }
    sScene2xNext=(cand+1)%sScene2xCount;
    return cand;
}
static DVLB_s *sDvlb;
static shaderProgram_s sProgram;
static int sProgramReady;
/* (the vertex program's uniforms: declared before draw_arrays) */
/* The view last set (NitroPort_PicaSetView): set again after another
 * program has been bound (the programs' uniforms share the GPU's
 * registers, each at its own place). */
static C3D_Mtx sViewMtx;
static float sViewStereo,sViewConvergence=1.0f;
/* (NITRO_GX3D_ATTR_STEREO_FLAT, NitroPort_Gx3dStereoFlat) The batch drawn
 * at the screen's depth, without the eyes' shift: the stereo uniform's
 * strength 0 for it, the view's again after. sBatchFlat: as set now. */
static int sBatchFlat;
static void batch_stereo(uint32_t attr)
{
    int flat=(attr&NITRO_GX3D_ATTR_STEREO_FLAT)!=0;
    if(flat==sBatchFlat)return;
    sBatchFlat=flat;
    C3D_FVUnifSet(GPU_VERTEX_SHADER,sUnifStereo,flat?0.0f:sViewStereo,sViewConvergence,NITRO_GX3D_STEREO_LIMIT,0.0f);
}
/* Sun shadows (remaster.txt: shadows on; port_shadow.c). Each scene with a
 * ground: the opaque polygons drawn from the sun into a shadow map (the
 * PICA's shadow mode: each texel keeps the nearest distance), then the
 * scene's opaque polygons each pixel times the light there: 1 where the
 * sun reaches it, sShadowColor where something nearer the sun is in the
 * way (the map looked up by the PICA's shadow texture, 2x2 filtered: soft
 * edges a texel wide). The DS's texture goes on unit 1 meanwhile (only
 * unit 0 takes a shadow map). */
#define SHADOW_SIZE 512u
static shaderProgram_s sCastProgram,sRecvProgram;
/* (the sun-shadow state was stripped with the shadow passes) */
/* The compose path: the scene prepared for drawing (its vertices in
 * sVertices[sPrepared], its batches), and its rear plane. */
static int sPrepared=-1;
static unsigned sPreparedSerial;             /* (a new one each prepared scene) */
static size_t sPreparedCount,sPreparedBatches;
static size_t sShadowOnlyBatches;           /* (the shadows' own, at sBatches[MAX_BATCHES]) */
static size_t sShadowRoom;                   /* (vertices after the scene's for them: SHADOW_VERTICES, or 0) */
/* The prepared scene's batches that are the game's own painted shadows
 * (NitroPort_ShadowDecal): left out with the sun shadows on. */
static uint8_t sDecal[MAX_BATCHES];
static uint32_t sDecalTexels[4096];
static uint32_t sPreparedSwap;
static uint16_t sRearColor;
static unsigned sRearAlpha;
/* The prepared scene's depths, as the GPU gets them: d' = (d - sDepthA) *
 * sDepthK, d the DS's depth (0 near .. 1 far, depth / 0xFFFFFF). Linear,
 * so nothing in front of or behind anything else changes, but the scene's
 * own depths spread over the whole 0..1: the fog table (128 steps over
 * 0..1) has its steps where the scene is (normalize_depth). */
static float sDepthA=0.0f,sDepthK=1.0f;
/* The field at the DS's pixel size sees 24 lines more above the DS's top
 * row, further away than the DS ever shows: its fog (made for the DS's
 * view) went on thickening there, the mountains and buildings at the top
 * washed out to the fog's colour as if cut off (Route 206, 2026-11-01). The
 * fog is held there at what the DS's top row has: sFogCap, the farthest d
 * (as normalize_depth has it) within the DS's 192 rows; sFogCapOn when the
 * view is taller and the scene goes further than that. */
static float sFogCap;
static int sFogCapOn;
static unsigned sFogCapScenes;
/* The DS's fog (DISP3DCNT bit 7) for the prepared scene: the PICA's fog
 * table worked out from the DS's (sFogLut), its colour, and whether the
 * rear plane is fogged. */
static int sFogOn,sFogRear;
static u32 sFogColor;
static C3D_FogLut sFogLut;
static uint8_t sFogDensityRear;
/* (four: a scene's are drawn again by the presents after it (the 3D drawn
 * into the screens), the in-between scene's too, while the next two are
 * built) */
#define VERT_BUFS 6   /* (and one prepared on core 1 ahead, NitroPort_PicaPrepare; frames in flight) */
static NitroGx3dGpuVertex *sVertices[VERT_BUFS];

/* Step 3: each scene's vertices built by this thread and a helper on core
 * 2 at once. This thread lays out the scene (NitroPort_Gx3dBuildPlan: the
 * draw order, the batches, where each triangle's vertices go), then both
 * take the triangles 32 at a time (a piece) from a shared counter
 * (NitroPort_Gx3dBuildRange) until none are left: with core 2 busy, this
 * thread builds them all. (Built whole on another thread, the scene was
 * ready too late: this thread asks for it as soon as it's published.)
 * The helper is below the geometry thread, which may stop it in a piece
 * for milliseconds (above it through each piece, it held the geometry up:
 * a third of Kyurem's scenes left out). So it builds a piece into a
 * buffer of its own, and copies it in only if this thread hasn't taken
 * the piece back meanwhile: after its own pieces this thread waits for
 * the helper's up to 0.3 ms, then builds those not done itself. Each
 * piece's state, compared and swapped: the job's number above 8 bits,
 * then 0 not begun, 1 the helper's, 2 the helper copying it in, 3 this
 * thread's. The counter: the job's number in the high 16 bits, the next
 * triangle in the low 16; a job's fields in sJob[number & 1].
 * PORT_GPU_HELP=0, debug builds: this thread alone. */
#define BUILD_PIECE 32u
#define BUILD_PIECES ((NITRO_GX3D_MAX_TRIANGLES+BUILD_PIECE-1u)/BUILD_PIECE)
typedef struct BuildJob {
    const NitroGx3dScene *scene;
    const uint16_t *order;
    const int32_t *at;
    NitroGx3dGpuVertex *out;
    float *depth;
    u32 n;
} BuildJob;
static BuildJob sJob[2];
static u32 sJobNext,sJobDone[2];
static u32 sPieceState[2][BUILD_PIECES],sPieceDone[2][BUILD_PIECES];
static u32 sJobNumber;
static LightEvent sHelpGo,sHelpGo1;
static Thread sHelpThread,sHelpThread1;
static int sHelpOn;
/* (each helper's own: its piece built aside, its wake) A second helper on
 * core 1 (2026-11-28), lowest there: the program has 80% of core 1
 * (APT_SetAppCpuTimeLimit), engine B's 2D a fifth of a frame of it, and
 * core 2's helper got a quarter of the pieces at most with the in-between
 * scenes on. PORT_GPU_HELP1=0, debug builds: none. */
typedef struct HelpCtx {
    NitroGx3dGpuVertex own[3u*BUILD_PIECE];
    float ownDepth[3u*BUILD_PIECE];
    LightEvent *go;
    u32 *pieces;
} HelpCtx;
static HelpCtx sHelpCtx[2];
/* (the program's close: the helpers and the async preparer, on core 1 as an
 * Old 3DS, told to end and counted out, NitroPort_PicaStopHelpers. Left
 * running into exit(), a thread on core 1 may never end, and the process
 * with it: its image stays in memory and the next launch is 39 MB short,
 * the graphics garbled, 2026-12-28) */
static volatile int sHelpQuit,sHelpLive;
static volatile int sHelp1On=1;
static int sHelp1Tried;   /* ("help1 0/1", a debug command) */
static int sHelpO3dsPending;   /* (an Old 3DS: the helper on core 1, made at the first scene) */
static int sHelpCore1;         /* (it is on core 1: the GPU path's vertices' helper beside it, gpv_start) */
/* (its priority there, this thread's: at the lowest a piece it had begun
 * was held up behind engine B's drawing and the sound, this thread waiting
 * 134 ms for it each time, 78 times in a run, 2026-12-10; this one is below
 * the sound and the geometry's second stage, above engine B's drawing) */
static s32 sHelpO3dsPrio=0x3F,sHelpO3dsPrioLow=0x3F;
/* (main_3ds.c: the 3D's drawing thread above the game's, an Old 3DS) */
volatile int NitroPort_PicaGpuFirst;
void NitroPort_PicaSetHelp1(int on)
{
    __atomic_store_n(&sHelp1On,on!=0,__ATOMIC_RELAXED);
}
u32 NitroPort_PicaPieces1;
u32 NitroPort_PicaHereTris;
u64 NitroPort_PicaHereTicks;
/* (the [present] line: pieces built by the helper and here, pieces taken
 * back from it, the waits for its last) */
u32 NitroPort_PicaPieces[2],NitroPort_PicaPiecesTaken;
/* (the [helper] line, debug) ticks: the helper's pieces' work, here's, the
 * helper's waking (a job's start to its first piece of it, and the wakes),
 * the jobs (start to all done, and their count); and the helper's first
 * piece's place among the job's (its piece number, summed) */
volatile u64 NitroPort_PicaHelpStat[10];
static volatile u64 sJobStartTick;
u64 NitroPort_PicaHelpWaitTicks;
u32 NitroPort_PicaHelpWaits;

/* (a piece's vertices: from where in the scene's buffer, how many) */
static int piece_span(const BuildJob *job,u32 first,u32 last,int32_t *lo)
{
    u32 j;
    int32_t hi=-1;
    *lo=-1;
    for(j=first;j<last;j++)if(job->at[j]>=0){
        if(*lo<0)*lo=job->at[j];
        hi=job->at[j]+3;
    }
    return *lo<0?0:hi-*lo;
}

/* Each piece's depths' range, noted as it's built (by whoever builds it),
 * so that normalize_depth needn't read every vertex's again for it. */
static float sPieceLo[2][BUILD_PIECES],sPieceHi[2][BUILD_PIECES];
static float sBuildLo,sBuildHi;
static int sBuildRangeOk;
static volatile int sDepthRangeOn=1;   /* ("drange 0/1", a debug command) */
void NitroPort_PicaSetDepthRange(int on)
{
    __atomic_store_n(&sDepthRangeOn,on!=0,__ATOMIC_RELAXED);
}
static void depth_range(const float *d,int n,float *lo,float *hi)
{
    float a=3.0e38f,b=-3.0e38f;
    int i;
    for(i=0;i<n;i++){
        if(d[i]<a)a=d[i];
        if(d[i]>b)b=d[i];
    }
    *lo=a;*hi=b;
}
static void piece_range(u32 number,u32 piece,const float *d,int n)
{
    if(d)depth_range(d,n,&sPieceLo[number&1u][piece],&sPieceHi[number&1u][piece]);
    else{
        sPieceLo[number&1u][piece]=3.0e38f;
        sPieceHi[number&1u][piece]=-3.0e38f;
    }
}
static void piece_done(u32 number,u32 piece,u32 triangles)
{
    __atomic_store_n(&sPieceDone[number&1u][piece],number,__ATOMIC_SEQ_CST);
    __atomic_fetch_add(&sJobDone[number&1u],triangles,__ATOMIC_SEQ_CST);
}

/* (this thread) Pieces of the job until none are left. */
/* (frames in flight) A present waiting run in the middle of a scene's
 * preparing, between its vertices' pieces and after them, before the
 * scene's own frame is begun: one asked for as a scene began waited for it
 * all (~11 ms with the slider up), and the next took its place. Nothing a
 * present does touches the scene's preparing. main_3ds.c's PresentRun. */
static void (*sPresentPoll)(void);
static volatile int sPresentPollOn=1;
static u32 sPresentPolls;
void NitroPort_PicaSetPresentPoll(void (*poll)(void))
{
    sPresentPoll=poll;
}
void NitroPort_PicaSetPresentPollOn(int on)
{
    __atomic_store_n(&sPresentPollOn,on!=0,__ATOMIC_RELAXED);
}
static int sFlightNow(void);
static void present_poll(void)
{
    if(sPresentPoll && sFlightNow() && !sSceneFrameOpen && __atomic_load_n(&sPresentPollOn,__ATOMIC_RELAXED))
        sPresentPoll();
}
static void build_pieces_here(u32 number)
{
    const BuildJob *job=&sJob[number&1u];
    for(;;){
        u32 v=__atomic_fetch_add(&sJobNext,BUILD_PIECE,__ATOMIC_SEQ_CST);
        u32 first=v&0xFFFFu,last;
        if(first>=job->n)return;
        last=first+BUILD_PIECE<job->n?first+BUILD_PIECE:job->n;
        __atomic_store_n(&sPieceState[number&1u][first/BUILD_PIECE],(number<<8)|3u,__ATOMIC_SEQ_CST);
        {
            u64 t0=svcGetSystemTick();
            NitroPort_Gx3dBuildRange(job->scene,job->order,job->at,first,last,job->out,job->depth,0);
            NitroPort_PicaHelpStat[2]+=svcGetSystemTick()-t0;
            NitroPort_PicaHelpStat[3]++;
        }
        {
            int32_t lo;
            int span=piece_span(job,first,last,&lo);
            piece_range(number,first/BUILD_PIECE,job->depth&&span>0?job->depth+lo:NULL,span);
        }
        NitroPort_PicaPieces[1]++;
        piece_done(number,first/BUILD_PIECE,last-first);
        present_poll();
    }
}

/* (debug: ZR+Y in main_3ds.c) An Old 3DS's vertex helper on core 1 above
 * everything of the program's there (the sound, the geometry's second
 * stage: its place since 2026-12-14), or below them as before: an A/B. */
int NitroPort_PicaHelpBoost(int on)
{
    s32 prio=on?0x18:sHelpO3dsPrioLow;
    if(!sHelpOn || sHelpThread==NULL || !NitroPort_O3dsMode())return -1;
    svcSetThreadPriority(threadGetHandle(sHelpThread),prio);
    return (int)prio;
}

static void help_main(void *arg)
{
    HelpCtx *ctx=(HelpCtx*)arg;
    NitroGx3dGpuVertex *own=ctx->own;
    float *ownDepth=ctx->ownDepth;
    __atomic_fetch_add(&sHelpLive,1,__ATOMIC_SEQ_CST);
    for(;;){
        int firstOfJob=1;
        LightEvent_Wait(ctx->go);
        if(__atomic_load_n(&sHelpQuit,__ATOMIC_SEQ_CST)){
            __atomic_fetch_sub(&sHelpLive,1,__ATOMIC_SEQ_CST);
            return;
        }
        for(;;){
            u32 v=__atomic_fetch_add(&sJobNext,BUILD_PIECE,__ATOMIC_SEQ_CST);
            u32 number=v>>16,first=v&0xFFFFu,last,piece,expect;
            BuildJob mine=sJob[number&1u];
            int32_t lo;
            int span;
            u64 t0=svcGetSystemTick();
            if(firstOfJob && ctx==&sHelpCtx[0]){
                firstOfJob=0;
                NitroPort_PicaHelpStat[4]+=t0-sJobStartTick;
                NitroPort_PicaHelpStat[5]++;
                NitroPort_PicaHelpStat[8]+=first/BUILD_PIECE;
            }
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            /* (a newer job begun since: this one is done, its fields may be
             * the one after's) */
            if((__atomic_load_n(&sJobNext,__ATOMIC_SEQ_CST)>>16)!=number || first>=mine.n)break;
            last=first+BUILD_PIECE<mine.n?first+BUILD_PIECE:mine.n;
            piece=first/BUILD_PIECE;
            expect=number<<8;
            if(!__atomic_compare_exchange_n(&sPieceState[number&1u][piece],&expect,(number<<8)|1u,0,
                                            __ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST))continue;   /* (taken back) */
            span=piece_span(&mine,first,last,&lo);
            if(span>0)NitroPort_Gx3dBuildRange(mine.scene,mine.order,mine.at,first,last,own,mine.depth?ownDepth:NULL,lo);
            expect=(number<<8)|1u;
            if(!__atomic_compare_exchange_n(&sPieceState[number&1u][piece],&expect,(number<<8)|2u,0,
                                            __ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST))continue;   /* (taken back meanwhile) */
            if(span>0){
                memcpy(mine.out+lo,own,(size_t)span*sizeof(*own));
                if(mine.depth)memcpy(mine.depth+lo,ownDepth,(size_t)span*sizeof(*ownDepth));
                /* (flushed from the core that wrote it) */
                pica_flush(mine.out+lo,(u32)((size_t)span*sizeof(*own)));
            }
            piece_range(number,piece,mine.depth&&span>0?ownDepth:NULL,span);
            (*ctx->pieces)++;
            if(ctx==&sHelpCtx[0]){
                NitroPort_PicaHelpStat[0]+=svcGetSystemTick()-t0;
                NitroPort_PicaHelpStat[1]++;
            }
            piece_done(number,piece,last-first);
        }
    }
}

static void help_init(void)
{
    s32 prio=0x30;
    const char *v=getenv("PORT_GPU_HELP");
    LightEvent_Init(&sHelpGo,RESET_ONESHOT);
    LightEvent_Init(&sHelpGo1,RESET_ONESHOT);
    sHelpCtx[0].go=&sHelpGo;
    sHelpCtx[0].pieces=&NitroPort_PicaPieces[0];
    sHelpCtx[1].go=&sHelpGo1;
    sHelpCtx[1].pieces=&NitroPort_PicaPieces1;
    if(v!=NULL && atoi(v)==0){
        NitroPort_Log("[pica] the scenes' vertices built on the 3D's drawing thread alone (PORT_GPU_HELP=0)");
        return;
    }
    /* (not as an Old 3DS: its core 2 isn't there, and moved to core 0 at
     * the lowest priority the helper ran so rarely that the builder waited
     * 10 s a minute for its pieces, 8 fps, 2026-12-09) */
    if(NitroPort_O3dsMode()){
        /* (on core 1 instead, at this thread's priority (sHelpO3dsPrio): a
         * piece it hasn't started is taken back by this thread; core 1 had room once engine B's drawing and the
         * sound were lighter, and a battle's builds kept this thread
         * behind, the game waiting 10 ms a frame, 2026-12-10) */
        /* (made at the first scene, build_scene: core 1 isn't the
         * program's yet here, and the thread wasn't made) */
        svcGetThreadPriority(&prio,CUR_THREAD_HANDLE);
        /* (with this thread above the game's, main_3ds.c's sGpuFirst, three
         * below it: where it was, below the sound and the geometry's
         * second stage on core 1) */
        sHelpO3dsPrio=NitroPort_PicaGpuFirst && prio+3<=0x3F?prio+3:prio;
        sHelpO3dsPrioLow=sHelpO3dsPrio;
        /* (above everything of the program's on core 1, the sound and the
         * geometry's second stage too: a scene's pieces are a burst of ~2
         * ms, the sound has buffers queued ahead. Below them it was
         * interrupted mid-piece, 0.3-4 ms a piece where this thread takes
         * 0.14, woke 0.1-0.9 ms late, and this thread waited for its
         * pieces: a battle's scene built in 2-8 ms; above them 2.2-2.3,
         * the helper's share 30 -> 36%, a battle ~1.5 fps faster, no
         * underrun ([helper], 2026-12-14). PORT_GPU_HELP_HIGH=0: below.) */
        {
            const char *hv=getenv("PORT_GPU_HELP_HIGH");
            if(hv==NULL || atoi(hv)!=0)sHelpO3dsPrio=0x18;
        }
        sHelpO3dsPending=1;
        sHelp1Tried=1;
        return;
    }
    svcGetThreadPriority(&prio,CUR_THREAD_HANDLE);
    /* (core 2, below the geometry thread, one step above this one's: what
     * it leaves) */
    sHelpThread=threadCreate(help_main,&sHelpCtx[0],16*1024,prio+2>0x3F?0x3F:prio+2,2,true);
    if(!sHelpThread){
        NitroPort_Log("[pica] no helper on core 2; the vertices are built on the 3D's drawing thread");
        return;
    }
    sHelpOn=1;
    NitroPort_Log("[pica] the scenes' vertices built with a helper on core 2, priority 0x%lx (PORT_GPU_HELP=0: none)",
                  (unsigned long)(prio+2));

}

/* (this thread) The scene's vertices into out, depths into depth, batches
 * into batches; returns the vertices. */
static size_t build_scene(const NitroGx3dScene *scene,NitroGx3dGpuVertex *out,float *depth,
                          NitroGx3dBatch *batches,size_t max_batches,size_t *nbatches,unsigned *lost)
{
    static uint16_t order[2][NITRO_GX3D_MAX_TRIANGLES],scratch[NITRO_GX3D_MAX_TRIANGLES];
    static int32_t at[2][NITRO_GX3D_MAX_TRIANGLES];
    u32 number=(sJobNumber+1u)&0xFFFFu,k=number&1u,pieces,i;
    size_t n,count;
    BuildJob *job=&sJob[k];
    count=NitroPort_Gx3dBuildPlan(scene,NITRO_GX3D_PICA_MAX_VERTICES,batches,max_batches,nbatches,lost,
                                  order[k],scratch,at[k],&n);
    if(sHelpO3dsPending){
        sHelpO3dsPending=0;
        sHelpThread=threadCreate(help_main,&sHelpCtx[0],16*1024,sHelpO3dsPrio,1,true);
        sHelpOn=sHelpThread!=NULL;
        sHelpCore1=sHelpOn;
        NitroPort_Log("[pica] the scenes' vertices built %s (an Old 3DS)",
                      sHelpOn?"with a helper on core 1":"on the 3D's drawing thread alone: no thread on core 1");
    }
    if(sHelpOn && !sHelp1Tried){
        /* (made at the first scene: core 1 is the program's only once the
         * display has asked for it, APT_SetAppCpuTimeLimit, after this
         * thread's start) */
        const char *v1=getenv("PORT_GPU_HELP1");
        sHelp1Tried=1;
        if(v1==NULL || atoi(v1)!=0)sHelpThread1=threadCreate(help_main,&sHelpCtx[1],16*1024,0x3F,1,true);
        NitroPort_Log("[pica] and a helper on core 1: %s (PORT_GPU_HELP1=0: none)",sHelpThread1?"yes":"no");
    }
    sBuildRangeOk=0;
    if(!sHelpOn || n<2u*BUILD_PIECE){
        NitroPort_Gx3dBuildRange(scene,order[k],at[k],0,n,out,depth,0);
        return count;
    }
    /* (the job's fields and pieces, then its number in the counter: the
     * helper reads them after taking a piece of it) */
    job->scene=scene;job->order=order[k];job->at=at[k];job->out=out;job->depth=depth;job->n=(u32)n;
    pieces=((u32)n+BUILD_PIECE-1u)/BUILD_PIECE;
    for(i=0;i<pieces;i++){
        __atomic_store_n(&sPieceState[k][i],number<<8,__ATOMIC_RELAXED);
        __atomic_store_n(&sPieceDone[k][i],0u,__ATOMIC_RELAXED);
    }
    __atomic_store_n(&sJobDone[k],0u,__ATOMIC_SEQ_CST);
    sJobNumber=number;
    sJobStartTick=svcGetSystemTick();
    __atomic_store_n(&sJobNext,number<<16,__ATOMIC_SEQ_CST);
    LightEvent_Signal(&sHelpGo);
    if(sHelpThread1 && __atomic_load_n(&sHelp1On,__ATOMIC_RELAXED))LightEvent_Signal(&sHelpGo1);
    build_pieces_here(number);
    if(__atomic_load_n(&sJobDone[k],__ATOMIC_SEQ_CST)<(u32)n){
        /* (the helper's: up to 0.3 ms, then those not done built here) */
        u64 w0=svcGetSystemTick();
        NitroPort_PicaHelpWaits++;
        /* (spun for 0.1 ms at most, not slept: a sleep was 0.7 ms a scene on
         * the console, a piece rebuilt here ~0.1) */
        while(__atomic_load_n(&sJobDone[k],__ATOMIC_SEQ_CST)<(u32)n && svcGetSystemTick()-w0<SYSCLOCK_ARM11/10000u){}
        for(i=0;i<pieces;i++){
            u32 first=i*BUILD_PIECE,last=first+BUILD_PIECE<(u32)n?first+BUILD_PIECE:(u32)n;
            if(__atomic_load_n(&sPieceDone[k][i],__ATOMIC_SEQ_CST)==number)continue;
            for(;;){
                u32 expect=number<<8;
                if(__atomic_compare_exchange_n(&sPieceState[k][i],&expect,(number<<8)|3u,0,__ATOMIC_SEQ_CST,
                                               __ATOMIC_SEQ_CST))break;
                expect=(number<<8)|1u;
                if(__atomic_compare_exchange_n(&sPieceState[k][i],&expect,(number<<8)|3u,0,__ATOMIC_SEQ_CST,
                                               __ATOMIC_SEQ_CST))break;
                /* (being copied in: done in a moment) */
                if(__atomic_load_n(&sPieceDone[k][i],__ATOMIC_SEQ_CST)==number)break;
                svcSleepThread(10000);
            }
            if(__atomic_load_n(&sPieceDone[k][i],__ATOMIC_SEQ_CST)==number)continue;
            NitroPort_Gx3dBuildRange(scene,order[k],at[k],first,last,out,depth,0);
            {
                int32_t lo;
                int span=piece_span(job,first,last,&lo);
                piece_range(number,i,depth&&span>0?depth+lo:NULL,span);
            }
            NitroPort_PicaPiecesTaken++;
            piece_done(number,i,last-first);
        }
        NitroPort_PicaHelpWaitTicks+=svcGetSystemTick()-w0;
    }
    NitroPort_PicaHelpStat[6]+=svcGetSystemTick()-sJobStartTick;
    NitroPort_PicaHelpStat[7]++;
    if(depth){
        /* (every piece done: their ranges together) */
        float lo=3.0e38f,hi=-3.0e38f;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        for(i=0;i<pieces;i++){
            if(sPieceLo[k][i]<lo)lo=sPieceLo[k][i];
            if(sPieceHi[k][i]>hi)hi=sPieceHi[k][i];
        }
        sBuildLo=lo;sBuildHi=hi;
        sBuildRangeOk=__atomic_load_n(&sDepthRangeOn,__ATOMIC_RELAXED);
    }
    return count;
}

/* The finished images, read back: three, as one may be waiting to be
 * converted and another being converted (NitroPort_Gx3dSubmitRGBA8) while
 * the next is drawn into the third. */
/* (with the slider up each scene is two: the pair waiting, the pair being
 * converted, and the one being drawn, with a spare) */
#define IMAGE_SLOTS 6
static u32 *sImages[IMAGE_SLOTS];
/* The last image read back (NitroPort_PicaLastImage). */
static const uint32_t *sLastImage;
/* Whether the 3D's picture is read back into linear memory after each
 * scene: only while the screens are composed by the CPU (the display
 * thread says, NitroPort_PicaSetReadBack). The GPU composes from the ring's
 * texture in VRAM; the read-back was ~1.4 ms of transfer and ~0.5 of cache
 * invalidating an eye, on this thread. A frame composed by the CPU after
 * all asks for its picture then (NitroPort_PicaReadBackImage). */
static volatile int sReadBackWanted=1;
u32 NitroPort_PicaReadBacksSkipped,NitroPort_PicaReadBacksAsked,NitroPort_PicaReadBacksMissed;
void NitroPort_PicaSetReadBack(int on)
{
    __atomic_store_n(&sReadBackWanted,on!=0,__ATOMIC_RELAXED);
}

/* (this thread, outside a frame) Ring slot i's picture into image, the
 * DS's 256 x 192 RGBA8: at the DS's size its first 192 rows as they are; at
 * 512 x 256 its columns halved by the transfer and its 192 lines taken from
 * its 256 rows (the nearest), for the CPU's paths, which read the DS's
 * size. */
static u32 *sRingHalf;   /* (a slot's columns halved: 256 x sRingRows) */
static void ring_read_back(int i,u32 *image)
{
    int y;
    if(sRingSize!=512){
        C3D_SyncDisplayTransfer((u32*)sScene2xT[i]->frameBuf.colorBuf,GX_BUFFER_DIM(GX3D_W,GX3D_H),image,
                                GX_BUFFER_DIM(GX3D_W,GX3D_H),GX3D_TRANSFER_FLAGS);
        return;
    }
    if(!sRingHalf && !(sRingHalf=linearAlloc(256u*256u*4u)))return;
    /* (the same dimensions out as in, as citro3d's C3D_FrameBufTransfer:
     * the engine halves them itself; the slot's sRingRows rows) */
    C3D_SyncDisplayTransfer((u32*)sScene2xT[i]->frameBuf.colorBuf,GX_BUFFER_DIM(512,sRingRows),sRingHalf,
                            GX_BUFFER_DIM(512,sRingRows),GX3D_TRANSFER_FLAGS|GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_X));
    pica_invalidate(sRingHalf,256u*256u*4u);
    /* (the row nearest each line's middle) */
    for(y=0;y<192;y++)memcpy(image+y*256,sRingHalf+((y*2*sRingRows+sRingRows-192)/384)*256,256u*4u);
    /* (written by the CPU: out of its cache, which the read-back's
     * invalidating after would otherwise drop) */
    pica_flush(image,(u32)IMAGE_BYTES);
}
/* (this thread, outside a frame) The picture image was drawn as, read back
 * now from its ring texture: 0 if the ring has another scene there now. */
int NitroPort_PicaReadBackImage(const u32 *image)
{
    int i;
    NitroPort_PicaReadBacksAsked++;
    for(i=0;i<sScene2xCount;i++){
        if(sScene2xImage[i]!=image)continue;
        ring_read_back(i,(u32*)image);
        pica_invalidate((void*)image,(u32)IMAGE_BYTES);
        return 1;
    }
    NitroPort_PicaReadBacksMissed++;
    return 0;
}

const uint32_t *NitroPort_PicaLastImage(void)
{
    return sLastImage;
}
/* The last scene's depth/stencil words, as read back beside it (or NULL
 * when the depth wasn't read back: no edge marking and the A/B harness's
 * depth readback off). */
static const uint32_t *sLastDepthIds;
const uint32_t *NitroPort_PicaLastDepth(void)
{
    return sLastDepthIds;
}
/* The depth/stencil buffer, read back for edge marking: 24-bit depth and
 * the stencil (an opaque polygon ID, or 64-127/255 for none) << 24. */
static u32 *sDepthIds[IMAGE_SLOTS];
/* Edge marking works (off for good if the buffer read back ever isn't as
 * expected), how many scenes' buffers are still to be checked (scenes with
 * opaque polygons: an empty one can't show the IDs aren't written), and how
 * many of those checked had IDs in it. */
/* (off by default, as the user chose on 2026-11-27: the outlines cost the
 * depth read-back and the CPU's outlining every scene, each eye; an option
 * to turn them on is to come. PORT_EDGE=1 in env.txt, debug builds: on) */
static int sEdgeMarking=0;
static unsigned sEdgeChecks=60,sEdgeScenesWithIds;
static int sBuffer;
static NitroGx3dBatch *sBatches;
static TexEntry sTextures[TEX_CACHE_ENTRIES];
static size_t sTextureBytes;
static uint32_t sFrame;
static NitroGx3dTexBanks sBanks;
/* (NitroShadowFootRow: a sprite's first row with an opaque texel from its
 * foot's side, from the texture as the DS samples it. Kept from scene to
 * scene, with the texture's hash as the cache has it (get_texture: its
 * bytes', looked at each frame it's drawn): asked again only when the
 * sprite's picture changes, not sixty times a second for every character;
 * a texture not in the cache yet is looked at each time) */
#define FOOT_ROWS_KEPT 64
static struct { uint32_t param,palette,hash; int s0,s1,t0,t1,row; } sFootRows[FOOT_ROWS_KEPT];
static unsigned sFootRowsKept,sFootRowsNext;
/* Textures converted (new, or their bytes changed), their texels, and the
 * time it took, for the [perf] line. */
static volatile u32 sTexConverted;
static volatile u64 sTexTexels,sTexTicks;

static void free_texture(TexEntry *e)
{
    if(!e->used)return;
    C3D_TexDelete(&e->tex);
    sTextureBytes-=e->bytes;
    if(e->vram)sTexVramBytes-=(u32)e->bytes;
    memset(e,0,sizeof(*e));
}

/* (the 3D thread, between frames) */
void NitroPort_PicaTextureFilter(int mode)
{
    int i;
    if(mode<0)mode=0;
    if(mode>4)mode=4;
    if(mode==sTexMode)return;
    sTexMode=mode;
    settle();
    for(i=0;i<TEX_CACHE_ENTRIES;i++)free_texture(&sTextures[i]);   /* made again the new way */
}

/* The decoded textures made again (NitroPort_Gx3dSetTexExpand's switch):
 * a converted texture is cached by its parameters, so a change to how its
 * texels are widened needs them all dropped. */
void NitroPort_PicaSetTexVram(int on)
{
    __atomic_store_n(&sTexVramWanted,on!=0,__ATOMIC_RELAXED);
}
void NitroPort_PicaFlushTextures(void)
{
    int i;
    settle();
    for(i=0;i<TEX_CACHE_ENTRIES;i++)free_texture(&sTextures[i]);
}

/* The colour grade the textures are decoded with now (sGradeWanted: a
 * period, or -1 for none), the cached ones made again with it. */

/* (the land's trees' shadows' outlines: get_mask, below) */
#define MASK_ENTRIES 16
typedef struct MaskEntry {
    int used;
    uint32_t param, palette, hash, checkedFrame, lastFrame;
    C3D_Tex tex;
    unsigned width, height;
    int wrapS, wrapT;
} MaskEntry;
static MaskEntry sMasks[MASK_ENTRIES];
static uint32_t *sMaskOut;
static size_t sMaskOutWords;
static unsigned sMasksMade;
static void capture_free(void);
static void clean_up(void)
{
    int i;
    for(i=0;i<TEX_CACHE_ENTRIES;i++)free_texture(&sTextures[i]);
    capture_free();
    free(sTexLinear);sTexLinear=NULL;sTexLinearWords=0;
    free(sTexTiled);sTexTiled=NULL;sTexTiledWords=0;
    for(i=0;i<VERT_BUFS;i++){
        if(sVertices[i])linearFree(sVertices[i]);
        sVertices[i]=NULL;
    }
    for(i=0;i<IMAGE_SLOTS;i++){
        if(sImages[i])linearFree(sImages[i]);
        if(sDepthIds[i])linearFree(sDepthIds[i]);
        sImages[i]=NULL;sDepthIds[i]=NULL;
    }
    free(sBatches);sBatches=NULL;
    if(sProgramReady){
        shaderProgramFree(&sProgram);
        sProgramReady=0;
    }
    if(sDvlb){DVLB_Free(sDvlb);sDvlb=NULL;}
    if(sTarget){C3D_RenderTargetDelete(sTarget);sTarget=NULL;}
    C3D_Fini();
}
/* The memory left, for the log: the linear heap's free space, and the
 * program's heap (malloc's): what's in use of its size, and what malloc
 * has free inside what it took. */
extern u32 __ctru_heap_size,__ctru_linear_heap_size;
static void log_memory(const char *what)
{
    struct mallinfo m=mallinfo();
    NitroPort_Log("%s: linear heap %lu KB free of %lu KB; heap: %lu KB in use of %lu KB "
                  "(%lu KB taken, %lu KB of it free)",
                  what,(unsigned long)(linearSpaceFree()/1024u),(unsigned long)(__ctru_linear_heap_size/1024u),
                  (unsigned long)(m.uordblks/1024u),(unsigned long)(__ctru_heap_size/1024u),
                  (unsigned long)(m.arena/1024u),(unsigned long)(m.fordblks/1024u));
}
void NitroPort_PicaLogMemory(void)
{
    log_memory("[perf] memory");
}
/* Why NitroPort_PicaInit failed, in the log: the step, and the memory
 * left then. */
static int init_failed(const char *step)
{
    char what[96];
    snprintf(what,sizeof(what),"[gx3d] 3D setup: %s failed",step);
    log_memory(what);
    clean_up();
    return 0;
}
/* The sun shadows' two programs (DVLE 1 and 2 of the shaders), set up the
 * first time the shadows are turned on (NitroPort_PicaLook): most players
 * never turn them on. Tried again each time the shadows are turned on,
 * until they are. (Their DVLEs through NitroPort_PicaDvle: the port's own
 * DVLE_s isn't libctru's size; &sDvlb->DVLE[1] was wrong, and they never
 * set up on a 3DS, shaderProgramSetVsh failing with -2.) */
int NitroPort_PicaInit(void)
{
    int i;
    C3D_AttrInfo *attrs;
    log_memory("[gx3d] 3D setup");
    /* The command list: 1 MB (citro3d's default, 256 KB, ran out on the
     * 3DS with the remaster's passes, a heavy scene and stereo: citro3d
     * stops the program then, a "Break" on Luma's crash screen). Drawing
     * also stops short of the end (room_for_draw). */
    if(!C3D_Init(CMDBUF_BYTES))return init_failed("citro3d (C3D_Init)");
    {
        /* (the 3D at twice the size: its 1 MB blocks of VRAM taken first,
         * before the screens' buffers break the free space up: made after
         * them, 3.8 MB free held only one) */
        /* (at the 3DS's resolution by default, 2026-12-08: 512 x 256, the
         * wider view's 336 DS pixels in 512 columns and the DS's 192 lines
         * in 256 rows, more than the screen's 420 x 240 either way, in the
         * VRAM the ring's 256 x 256 took and 512 KB more (scene2x_init);
         * PORT_3D_SCALE=1, debug builds: the DS's size. No outlines at
         * this size: they're off by default anyway) */
        const char *v=getenv("PORT_3D_SCALE");
        /* (as an Old 3DS too: at the DS's size the upper screen's compose
         * falls back to the CPU, 14.5 ms a frame there, and a battle ran
         * at 14.0 fps against 17.2, 2026-12-09) */
        sScale3d=v!=NULL && atoi(v)==1?1:2;
        if(sScale3d==2){
            NitroPort_Log("[gx3d] the 3D drawn at 512 x 256 (PORT_3D_SCALE=1: the DS's size)");
            scene2x_init(512);
            if(!sScene2xCount){
                sScale3d=1;   /* (no room: the DS's size, as before) */
                scene2x_init(256);
            }
        }else{
            /* (at the DS's size too: the compose reads the 3D where it was
             * drawn, not uploaded again from its read-back copy, 2-4 ms of
             * the GPU a present; PORT_3D_RING=0, debug builds: uploaded) */
            const char *r=getenv("PORT_3D_RING");
            if(r==NULL || atoi(r)!=0)scene2x_init(256);
        }
    }
    /* (the classic path's render target: made by its first scene, VRAM
     * the remaster's screens use otherwise, NitroPort_PicaRender) */
    sDvlb=DVLB_ParseFile((u32*)gx3d_passthrough_shbin,
                         gx3d_passthrough_shbin_size);
    if(!sDvlb)return init_failed("the shaders (DVLB_ParseFile)");
    if(NitroPort_PicaDvleSize()!=sizeof(DVLE_s))
        NitroPort_Log("[gx3d] libctru's DVLE_s is %u bytes, the port's %u (enum sizes): through NitroPort_PicaDvle",
                      NitroPort_PicaDvleSize(),(unsigned)sizeof(DVLE_s));
    if(R_FAILED(shaderProgramInit(&sProgram)))return init_failed("the shader program");
    sProgramReady=1;
    if(R_FAILED(shaderProgramSetVsh(&sProgram,(DVLE_s *)NitroPort_PicaDvle(sDvlb,0))))
        return init_failed("the vertex shader");
    sUnifMtx=shaderInstanceGetUniformLocation(sProgram.vertexShader,"mtx");
    sUnifStereo=shaderInstanceGetUniformLocation(sProgram.vertexShader,"stereo");
    if(sUnifMtx<0||sUnifStereo<0)return init_failed("the vertex shader's uniforms");
    /* (the sun shadows' programs: shadow_programs, when they're first on) */
    C3D_BindProgram(&sProgram);

    attrs=C3D_GetAttrInfo();
    AttrInfo_Init(attrs);
    /* 4xfloat clip XYZ/W, 4xunsigned-byte RGB/A, 2xfloat UV. */
    AttrInfo_AddLoader(attrs,0,GPU_FLOAT,4);
    AttrInfo_AddLoader(attrs,1,GPU_UNSIGNED_BYTE,4);
    AttrInfo_AddLoader(attrs,2,GPU_FLOAT,2);
    C3D_CullFace(GPU_CULL_NONE); /* Stage 1 geometry already culled. */

    for(i=0;i<IMAGE_SLOTS;i++){
        sImages[i]=linearAlloc(IMAGE_BYTES);
        sDepthIds[i]=linearAlloc(IMAGE_BYTES);
        if(!sImages[i]||!sDepthIds[i])return init_failed("the images read back");
        memset(sImages[i],0,IMAGE_BYTES);
        /* (written out now: after this the CPU only reads these, and the
         * read-backs invalidate them, without a flush before each) */
        pica_flush(sImages[i],IMAGE_BYTES);
        pica_flush(sDepthIds[i],IMAGE_BYTES);
    }
    /* The vertices: room after the scene's for the sun shadows' own
     * (SHADOW_VERTICES) if there's memory for it; else none (no
     * shadow-only triangles: sShadowRoom 0). */
    sShadowRoom=SHADOW_VERTICES;
    for(i=0;i<VERT_BUFS;i++){
        sVertices[i]=linearAlloc((NITRO_GX3D_PICA_MAX_VERTICES+sShadowRoom)*sizeof(NitroGx3dGpuVertex));
        if(!sVertices[i] && sShadowRoom){
            while(--i>=0){linearFree(sVertices[i]);sVertices[i]=NULL;}
            sShadowRoom=0;
            i=-1;
            continue;
        }
        if(!sVertices[i])return init_failed("the vertex buffers");
    }
    sBatches=malloc((MAX_BATCHES+SHADOW_BATCHES)*sizeof(*sBatches));
    if(!sBatches)return init_failed("the batches");
    sBuffer=0;
    help_init();
    {
        /* (PORT_EDGE=1, debug builds: the outlines on) */
        const char *v=getenv("PORT_EDGE");
        if(v!=NULL && atoi(v)!=0){
            sEdgeMarking=1;
            NitroPort_Log("[gx3d] edge marking on (PORT_EDGE=1)");
        }else{
            NitroPort_Log("[gx3d] edge marking off (PORT_EDGE=1 turns it on)");
        }
    }
    return 1;
}
void NitroPort_PicaExit(void)
{
    if(sFlight){
        /* (citro3d's queue as it was, for C3D_Fini) */
        __atomic_store_n(&sFlightWanted,0,__ATOMIC_RELAXED);
        flight_apply();
    }
    if(sSwapThread){
        sSwapQuit=1;
        LightEvent_Signal(&sSwapGo);
        threadJoin(sSwapThread,U64_MAX);
        threadFree(sSwapThread);
        sSwapThread=NULL;
    }
    clean_up();
}

/* ---------------------------------------------- the screens, by the GPU
 * The screens' pictures (the DS's 256 x 192, composed by the display
 * thread) put on the LCDs by the GPU instead of the CPU's blits (~12 ms a
 * frame on the console: they walk the rotated framebuffers a column at a
 * time). Each comes as RGB565 rows in linear memory, 256 x 256 (rows 192
 * on unused); a transfer tiles it into a texture, a quad draws it scaled
 * into a render target, and a transfer copies that into the screen's
 * framebuffer, which is then swapped. On this thread, the 3D's, so
 * citro3d keeps one user. */
#define PRESENT_TEX_UPLOAD (GX_TRANSFER_FLIP_VERT(1) | GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_RAW_COPY(0) | \
                            GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) | \
                            GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))
#define PRESENT_TO_SCREEN (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
                           GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) | \
                           GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))
/* (0, 1: the upper screen's eyes; 2: the lower screen) */
static C3D_RenderTarget *sPresentTarget[3];
static C3D_Tex sPresentTex[3];
/* (the pictures in place, tiled: sPresentTex's views of them; a target's
 * margins stay black once cleared, so each is cleared only at first) */
static int sPresentTiled;
static C3D_Tex sPresentView[3];
static int sPresentClears[3];
/* (PORT_PRESENT_VRAM=1, debug builds) The pictures copied into VRAM each
 * present (the copy engine, queued in the frame), read from there by the
 * passes. A texture read from linear memory costs the GPU about half again
 * (gpubench: 20 quads of 512 x 384, 25.5 ms from FCRAM, 16 from VRAM), but
 * the sharp pass reads each texel four times (nearest, twice the size) and
 * gained nothing (3.35 ms against 3.45), the copies costing 2.2: off. */
static C3D_Tex sPresentVram[3];
static int sPresentVramOn;
void NitroPort_PicaPresentSetTiled(int on)
{
    sPresentTiled=on;
}
static NitroGx3dGpuVertex *sPresentQuad[3];
static int sPresentReady=-1;   /* -1 not tried, 0 failed, 1 ready */
/* (the [present] line: ticks in the uploads, C3D_FrameBegin, the passes
 * to C3D_FrameEnd, the transfers to the screens, the swaps) */
u64 NitroPort_PresentParts[5];
/* Sharp bilinear: each picture first drawn twice its size, nearest (crisp
 * square pixels), into sPresentSharp, which the screen's quad then samples
 * bilinear: the 1.25 times spread evenly (a soft line between pixels)
 * instead of every fourth row and column drawn twice. PORT_PRESENT_SHARP=0
 * (debug builds) draws the picture straight, nearest. */
static C3D_RenderTarget *sPresentSharpTarget[3];
static NitroGx3dGpuVertex *sPresentSharpQuad;
static int sPresentSharpOn;
/* (the compose, NitroPort_PicaPresent's compose) the 3D of each eye and the
 * 2D in front, as textures; the 3D's quads, two for its scroll's wrap; a
 * quad for the master brightness */
static C3D_Tex sCompose3d[2],sComposeOver;
static C3D_Tex sCompose3dView[2],sComposeOverView,*sComposeOverCur=&sComposeOver;
static NitroGx3dGpuVertex *sCompose3dQuad,*sComposeFullQuad;
static NitroGx3dGpuVertex *sCompose3dQuadAll;   /* (two sets: frames in flight use them in turn) */
/* (each set: the 3D's strips over the DS's size texture, COMPOSE_SET
 * vertices; over a 2x texture, as many; the wider screen's sides, twice
 * that. sCompose3dN of the first two and sComposeSidesN of the sides are
 * used: compose_3d_quads) */
#define COMPOSE_SET (192*6)
#define COMPOSE_ALL (4*COMPOSE_SET)
static int sCompose3dN=12,sComposeSidesN;
static int sComposeQuadAlt;
static int sComposeReady;
#define COMPOSE_UPLOAD (GX_TRANSFER_FLIP_VERT(1) | GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_RAW_COPY(0) | \
                        GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) | \
                        GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

/* (the [present] ops line: ticks, counts and the longest of the cache
 * flushes, the uploads, the first transfer to a screen (it waits for the
 * passes to be drawn) and the other transfers to the screens) */
u64 NitroPort_PresentOps[4],NitroPort_PresentOpsMax[4];
u64 NitroPort_SceneBeginTicks,NitroPort_SceneBeginMax;
u32 NitroPort_SceneBegins;
u32 NitroPort_PresentOpsN[4];
static void present_op(int k,u64 t0)
{
    u64 d=svcGetSystemTick()-t0;
    NitroPort_PresentOps[k]+=d;
    NitroPort_PresentOpsN[k]++;
    if(d>NitroPort_PresentOpsMax[k])NitroPort_PresentOpsMax[k]=d;
}
/* (PORT_PRESENT_ASYNC=0, debug builds: each transfer waited for, the
 * screens swapped here, as before) The present queued whole: the uploads
 * in the frame, the screens' targets linked to the screens (citro3d's
 * C3D_FrameEnd queues their transfers, and swaps the screens when the
 * GPU is done); this thread doesn't wait for the GPU. */
static int sPresentAsync=1;
static void timed_flush(const void *p,u32 n)
{
    u64 t0=svcGetSystemTick();
    /* (the kernel's flush, without a request to the GPU's service) */
    if(!range_mapped(p,n,__builtin_return_address(0))){present_op(0,t0);return;}
    if(sPresentAsync)svcFlushProcessDataCache(CUR_PROCESS_HANDLE,(u32)p,n);
    else GSPGPU_FlushDataCache(p,n);
    present_op(0,t0);
}
static void timed_xfer(int k,u32 *in,u32 indim,u32 *out,u32 outdim,u32 flags)
{
    u64 t0=svcGetSystemTick();
    C3D_SyncDisplayTransfer(in,indim,out,outdim,flags);
    present_op(k,t0);
}

/* ------------------------------------------------ the 3D into the screens
 * (PORT_DIRECT3D=1 or "direct3d 1", debug builds; off by default while it's
 * tried) A scene isn't drawn into a texture of the DS's size and composed:
 * its batches' commands are recorded (NitroPort_PicaRender), and each
 * present replays them straight into the screen's own target, at the
 * screen's resolution (320 x 240 for the DS's 256 x 192), for each eye.
 * A frame is then the 2D behind, the rear plane, the scene, the
 * brightness: one scene's draw, not a scene's draw into a texture and a
 * compose of it. The ring's texture is drawn only when something needs it
 * (a frame composed the old way, a read-back): d3d_materialize. Everything
 * pending is put in the command list before the recording (so it holds
 * the batches' own state alone), and the replay puts back what came before
 * it: the program, the vertices, the fog table and colour, the view. */
extern void C3Di_UpdateContext(void);
static void present_state(void);
static int sFogMode;   /* (defined with the fog, below) */
#define D3D_RECS 6
typedef struct D3dRec {
    const u32 *tag[2];                /* (the images handed over, each eye's) */
    u32 *words;
    u32 count;
    const NitroGx3dGpuVertex *verts;
    int fogOn;
    C3D_FogLut fogLut;
    u32 fogColor;
    u32 clearColor;                   /* (R G B A, as the target's clear) */
    int eyes;
    float strength,convergence;
} D3dRec;
static D3dRec sD3d[D3D_RECS];
static int sD3dNext;
static volatile int sDirectOn;
static int sPresentDepth;   /* (the upper screen's targets have a depth buffer) */
static NitroGx3dGpuVertex *sD3dDummy,*sD3dFull;
u32 NitroPort_PicaDirectFrames,NitroPort_PicaDirectMaterialized,NitroPort_PicaDirectRecorded;
void NitroPort_PicaSetDirect3d(int on)
{
    __atomic_store_n(&sDirectOn,on!=0,__ATOMIC_RELAXED);
}

static D3dRec *d3d_find(const u32 *tag,int *eye)
{
    int i,e;
    if(!tag)return NULL;
    for(i=0;i<D3D_RECS;i++)for(e=0;e<2;e++)if(sD3d[i].count && sD3d[i].tag[e]==tag){
        *eye=e;
        return &sD3d[i];
    }
    return NULL;
}

/* (a draw of nothing: a frame whose draws are all replayed has one of
 * citro3d's own; without one the console's GPU hung) */
static void d3d_dummy_draw(void)
{
    if(!sD3dDummy){
        int i;
        sD3dDummy=linearAlloc(3*sizeof(NitroGx3dGpuVertex));
        if(!sD3dDummy)return;
        memset(sD3dDummy,0,3*sizeof(NitroGx3dGpuVertex));
        for(i=0;i<3;i++)sD3dDummy[i].position[3]=1.0f;
        pica_flush(sD3dDummy,3*sizeof(NitroGx3dGpuVertex));
    }
    NitroPort_PicaBindVertices(sD3dDummy);
    C3D_DrawArrays(GPU_TRIANGLES,0,3);
}

/* A recording replayed into the target drawn on: view maps the DS's clip
 * space where it goes, strength the eye's shift. Then the state citro3d
 * didn't see change put back to what it knows. */
static void d3d_replay(const D3dRec *r,const C3D_Mtx *view,float strength)
{
    int i;
    C3D_BindProgram(&sProgram);
    NitroPort_PicaBindVertices(r->verts);
    C3D_CullFace(GPU_CULL_NONE);
    if(r->fogOn){
        C3D_FogColor(r->fogColor);
        C3D_FogLutBind((C3D_FogLut*)&r->fogLut);
    }
    C3D_FogGasMode(GPU_NO_FOG,GPU_PLAIN_DENSITY,false);
    NitroPort_PicaSetView(view,strength,r->convergence);
    C3D_DepthTest(true,GPU_LESS,GPU_WRITE_ALL);
    C3Di_UpdateContext();
    GPUCMD_AddRawCommands(r->words,r->count);
    for(i=0;i<6;i++)C3D_TexEnvInit(C3D_GetTexEnv(i));
    sFogMode=-1;
    C3D_FogGasMode(GPU_NO_FOG,GPU_PLAIN_DENSITY,false);
    sBoundTexKnown=0;
}

/* (this thread, outside a frame) The ring slot tagged src drawn: its
 * scene's recording replayed into it, as the scene would have been. */
static int d3d_materialize(const u32 *src)
{
    int i,eye;
    D3dRec *r=d3d_find(src,&eye);
    C3D_Mtx view;
    for(i=0;i<sScene2xCount && sScene2xImage[i]!=src;i++){}
    if(!r || i>=sScene2xCount)return 0;
    if(!C3D_FrameBegin(0))return 0;
    C3D_RenderTargetClear(sScene2xT[i],C3D_CLEAR_ALL,r->clearColor,0xFFFFFFFFu);
    if(!C3D_FrameDrawOn(sScene2xT[i])){
        C3D_FrameEnd(0);
        return 0;
    }
    Mtx_Identity(&view);
    view.r[1].y=0.75f;
    view.r[1].w=0.25f;
    d3d_replay(r,&view,r->eyes==2?(eye?r->strength:-r->strength):0.0f);
    d3d_dummy_draw();
    C3D_FrameEnd(GX_CMDLIST_FLUSH);
    sScene2xDrawn[i]=1;
    NitroPort_PicaDirectMaterialized++;
    return 1;
}

/* (the present, its frame, on an upper screen's target) Eye k's 3D into
 * the target: the rear plane over the 3D's place (x0, y0, w x h of the
 * screen, ortho its projection), the scene replayed at the screen's
 * resolution. */
static void d3d_present_eye(const D3dRec *r,int eye,const C3D_Mtx *ortho,float x0,float y0,float w,float h,
                            const NitroGx3dGpuVertex *rect)
{
    C3D_Mtx view;
    u32 c=r->clearColor,a=c&255u;
    int i;
    if(a){
        /* (premultiplied, as the 3D's layer is blended) */
        u32 red=(c>>24)*a/255u,green=((c>>16)&255u)*a/255u,blue=((c>>8)&255u)*a/255u;
        C3D_TexEnv *env;
        present_state();
        NitroPort_PicaSetView(ortho,0.0f,1.0f);
        env=C3D_GetTexEnv(0);
        C3D_TexEnvInit(env);
        C3D_TexEnvSrc(env,C3D_Both,GPU_CONSTANT,0,0);
        C3D_TexEnvFunc(env,C3D_Both,GPU_REPLACE);
        C3D_TexEnvColor(env,red|(green<<8)|(blue<<16)|(a<<24));
        C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA);
        NitroPort_PicaBindVertices(rect);
        C3D_DrawArrays(GPU_TRIANGLES,0,6);
    }
    /* (the DS's clip space onto the place: x -1..1 across w from x0, y 1..-1
     * down h from y0; z and w as they are) */
    for(i=0;i<2;i++){
        float ax=ortho->r[i].x,ay=ortho->r[i].y,aw=ortho->r[i].w;
        view.r[i].x=ax*w*0.5f;
        view.r[i].y=-ay*h*0.5f;
        view.r[i].z=0.0f;
        view.r[i].w=ax*(x0+w*0.5f)+ay*(y0+h*0.5f)+aw;
    }
    view.r[2].x=0.0f;view.r[2].y=0.0f;view.r[2].z=1.0f;view.r[2].w=0.0f;
    view.r[3].x=0.0f;view.r[3].y=0.0f;view.r[3].z=0.0f;view.r[3].w=1.0f;
    d3d_replay(r,&view,r->eyes==2?(eye?r->strength:-r->strength):0.0f);
    NitroPort_PicaDirectFrames++;
}

static int capture_alloc(void);
static int present_init(void)
{
    int k;
    if(sPresentReady>=0)return sPresentReady;
    sPresentReady=0;
    for(k=0;k<3;k++){
        sPresentQuad[k]=linearAlloc(6*sizeof(NitroGx3dGpuVertex));
        if(!sPresentQuad[k])return 0;
        /* (RGB565 with a depth buffer, as the reference's compositor
         * draws its screens) */
        /* (no depth buffer: the present's passes don't test depth, and the
         * VRAM is the 3D's at twice the size) */
        /* (the upper screen's with a depth buffer, for the 3D drawn into
         * it: d3d_present_eye; without one if there's no room) */
        sPresentTarget[k]=NULL;
        /* (the upper screen's with a depth buffer for the 3D drawn into
         * the screens, the direct mode, which the ring at the 3DS's
         * resolution doesn't use (dmode: sRingSize 256): there, without,
         * its 768 KB of VRAM for the sharp textures, whose render targets
         * need VRAM too) */
        if(k<2 && !(sScene2xCount && sRingSize==512))
            sPresentTarget[k]=C3D_RenderTargetCreate(240,400,GPU_RB_RGB565,GPU_RB_DEPTH24_STENCIL8);
        if(sPresentTarget[k])sPresentDepth|=1<<k;
        else sPresentTarget[k]=C3D_RenderTargetCreate(240,k<2?400:320,GPU_RB_RGB565,-1);
        if(!sPresentTarget[k]){
            NitroPort_Log("[present] no VRAM for screen %d's target (%lu bytes free)",k,(unsigned long)vramSpaceFree());
            return 0;
        }
        if(!C3D_TexInit(&sPresentTex[k],256,256,GPU_RGB565))return 0;
        C3D_TexSetFilter(&sPresentTex[k],GPU_NEAREST,GPU_NEAREST);
        C3D_TexSetWrap(&sPresentTex[k],GPU_CLAMP_TO_EDGE,GPU_CLAMP_TO_EDGE);
    }
    sPresentReady=1;
    NitroPort_Log("[present] the screens drawn by the GPU");
    {
        const char *v=getenv("PORT_DIRECT3D");
        if(v!=NULL && atoi(v)!=0)sDirectOn=1;
        NitroPort_Log("[present] the 3D drawn into the screens: %s (upper targets' depth %s)",
                      sDirectOn?"on":"off (PORT_DIRECT3D=1 or \"direct3d 1\")",sPresentDepth==3?"there":"missing");
    }
    {
        const char *v=getenv("PORT_PRESENT_VRAM");
        sPresentVramOn=v!=NULL && atoi(v)!=0;
        for(k=0;k<3 && sPresentVramOn;k++){
            if(!C3D_TexInitVRAM(&sPresentVram[k],256,256,GPU_RGB565)){
                NitroPort_Log("[present] no VRAM for the pictures' copies: read from linear memory");
                while(--k>=0)C3D_TexDelete(&sPresentVram[k]);
                sPresentVramOn=0;
                break;
            }
        }
        if(sPresentVramOn)NitroPort_Log("[present] the pictures copied into VRAM (PORT_PRESENT_VRAM)");
    }
    {
        const char *v=getenv("PORT_PRESENT_ASYNC");
        sPresentAsync=v==NULL || atoi(v)!=0;
    }
    if(sPresentAsync){
        C3D_RenderTargetSetOutput(sPresentTarget[0],GFX_TOP,GFX_LEFT,PRESENT_TO_SCREEN);
        C3D_RenderTargetSetOutput(sPresentTarget[1],GFX_TOP,GFX_RIGHT,PRESENT_TO_SCREEN);
        C3D_RenderTargetSetOutput(sPresentTarget[2],GFX_BOTTOM,GFX_LEFT,PRESENT_TO_SCREEN);
        NitroPort_Log("[present] queued whole, not waited for (PORT_PRESENT_ASYNC=0 to wait)");
    }
    {
        /* (a baseline: 8 flushes and 8 uploads, idle) */
        u64 t0,tf=0,tk=0,tx=0;
        u16 *tmp=linearAlloc(256*256*2);
        for(k=0;k<8 && tmp;k++){
            t0=svcGetSystemTick();
            GSPGPU_FlushDataCache(tmp,256*256*2);
            tf+=svcGetSystemTick()-t0;
            t0=svcGetSystemTick();
            pica_flush(tmp,256*256*2);
            tk+=svcGetSystemTick()-t0;
            t0=svcGetSystemTick();
            C3D_SyncDisplayTransfer((u32*)tmp,GX_BUFFER_DIM(256,256),(u32*)sPresentTex[0].data,
                                    GX_BUFFER_DIM(256,256),PRESENT_TEX_UPLOAD);
            tx+=svcGetSystemTick()-t0;
        }
        if(tmp)linearFree(tmp);
        NitroPort_Log("[present] baseline: a flush %lu us (the GPU's service), %lu us (the kernel), an upload %lu us",
                      (unsigned long)(tf/8/(SYSCLOCK_ARM11/1000000)),(unsigned long)(tk/8/(SYSCLOCK_ARM11/1000000)),
                      (unsigned long)(tx/8/(SYSCLOCK_ARM11/1000000)));
    }
    {
        const char *v=getenv("PORT_PRESENT_SHARP");
        /* (as an Old 3DS too: the GPU's compose of the upper screen draws
         * into these textures, and without them it falls back to the CPU,
         * 14.5 ms a frame there, 14.3 fps in a battle against 17.2,
         * 2026-12-09) */
        sPresentSharpOn=v==NULL || atoi(v)!=0;
    }
    if(sPresentSharpOn){
        sPresentSharpQuad=linearAlloc(6*sizeof(NitroGx3dGpuVertex));
        for(k=0;k<3 && sPresentSharpQuad;k++){
            if(!sSharpPre && !C3D_TexInitVRAM(&sPresentSharp[k],512,512,GPU_RGB565) &&
               !C3D_TexInit(&sPresentSharp[k],512,512,GPU_RGB565))break;
            C3D_TexSetFilter(&sPresentSharp[k],GPU_LINEAR,GPU_LINEAR);
            C3D_TexSetWrap(&sPresentSharp[k],GPU_CLAMP_TO_EDGE,GPU_CLAMP_TO_EDGE);
            sPresentSharpTarget[k]=C3D_RenderTargetCreateFromTex(&sPresentSharp[k],GPU_TEXFACE_2D,0,-1);
            if(!sPresentSharpTarget[k])break;
        }
        if(k<3){
            sPresentSharpOn=0;
            NitroPort_Log("[present] no memory for the sharp scaling; the pictures drawn nearest");
        }else{
            /* (the picture's 256 x 192 over 512 x 384 of the target, its
             * first row at y 0, so at v 0 again) */
            static const float corner[6][2]={{0,0},{0,1},{1,1},{0,0},{1,1},{1,0}};
            int i;
            for(i=0;i<6;i++){
                NitroGx3dGpuVertex *v=&sPresentSharpQuad[i];
                v->position[0]=corner[i][0]*512.0f;
                v->position[1]=corner[i][1]*384.0f;
                v->position[2]=0.5f;
                v->position[3]=1.0f;
                v->color[0]=v->color[1]=v->color[2]=v->color[3]=255;
                v->uv[0]=corner[i][0];
                v->uv[1]=corner[i][1]*(192.0f/256.0f);
            }
            pica_flush(sPresentSharpQuad,6*sizeof(NitroGx3dGpuVertex));
            NitroPort_Log("[present] sharp bilinear scaling (PORT_PRESENT_SHARP=0 for nearest)");
        }
    }
    if(sPresentSharpOn){
        sCompose3dQuadAll=linearAlloc(2*COMPOSE_ALL*sizeof(NitroGx3dGpuVertex));
        sCompose3dQuad=sCompose3dQuadAll;
        sComposeFullQuad=linearAlloc(6*sizeof(NitroGx3dGpuVertex));
        sComposeReady=sCompose3dQuad && sComposeFullQuad;
        for(k=0;k<2 && sComposeReady;k++){
            sComposeReady=C3D_TexInit(&sCompose3d[k],256,256,GPU_RGBA8);
            if(sComposeReady){
                C3D_TexSetFilter(&sCompose3d[k],GPU_NEAREST,GPU_NEAREST);
                C3D_TexSetWrap(&sCompose3d[k],GPU_CLAMP_TO_EDGE,GPU_CLAMP_TO_EDGE);
            }
        }
        if(sComposeReady){
            sComposeReady=C3D_TexInit(&sComposeOver,256,256,GPU_RGBA8);
            if(sComposeReady){
                C3D_TexSetFilter(&sComposeOver,GPU_NEAREST,GPU_NEAREST);
                C3D_TexSetWrap(&sComposeOver,GPU_CLAMP_TO_EDGE,GPU_CLAMP_TO_EDGE);
            }
        }
        if(sComposeReady){
            static const float corner[6][2]={{0,0},{0,1},{1,1},{0,0},{1,1},{1,0}};
            int i;
            for(i=0;i<6;i++){
                NitroGx3dGpuVertex *v=&sComposeFullQuad[i];
                v->position[0]=corner[i][0]*512.0f;
                v->position[1]=corner[i][1]*384.0f;
                v->position[2]=0.5f;
                v->position[3]=1.0f;
                v->color[0]=v->color[1]=v->color[2]=v->color[3]=255;
                v->uv[0]=corner[i][0];
                v->uv[1]=corner[i][1];
            }
            pica_flush(sComposeFullQuad,6*sizeof(NitroGx3dGpuVertex));
        }
        NitroPort_Log("[present] %s",sComposeReady?"the upper screen can be composed by the GPU"
                                                  :"no memory for the GPU's compose");
    }
    NitroPort_Log("[capture] the screen's copy for the effects' captures: %s",
                  capture_alloc()?"made":"no VRAM (the DS's capture)");
    return 1;
}

/* (any thread: what the 3D's thread's first present found) */
int NitroPort_PicaPresentCanCompose(void)
{
    return sPresentReady==1 && sComposeReady;
}

static void present_state(void);

/* (Black 2's place name sign, over the 2D in front: NitroPortSign) Its
 * quads, a ring of vertex buffers (the GPU reads a frame's after it's
 * built), its texture the main thread's, read where it is (tiled). */
#define SIGN_VERT_RING 8
static NitroGx3dGpuVertex *sSignVerts[SIGN_VERT_RING];
static int sSignVertAt;
static C3D_Tex sSignView;
unsigned NitroPort_PicaSignPasses;
/* Quads of a texture (the sign's, the weather's sprites' atlas) over what's
 * drawn: the DS's x, y times scale, from x off. */
static void quad_pass(const NitroPortSign *l,const C3D_Mtx *ortho,float scale,float off)
{
    static const float corner[6][2]={{0,0},{0,1},{1,1},{0,0},{1,1},{1,0}};
    NitroGx3dGpuVertex *v,*v0;
    int k,i,n=l->n>NITRO_PORT_SIGN_QUADS?NITRO_PORT_SIGN_QUADS:l->n;
    if(n<=0 || !l->tex)return;
    if(!sSignVerts[sSignVertAt]){
        sSignVerts[sSignVertAt]=linearAlloc(NITRO_PORT_SIGN_QUADS*6*sizeof(NitroGx3dGpuVertex));
        if(!sSignVerts[sSignVertAt])return;
    }
    v0=v=sSignVerts[sSignVertAt];
    sSignVertAt=(sSignVertAt+1)%SIGN_VERT_RING;
    for(k=0;k<n;k++){
        const NitroPortSignQuad *q=&l->q[k];
        for(i=0;i<6;i++,v++){
            float cx=corner[i][0],cy=corner[i][1];
            v->position[0]=off+((float)q->x0+cx*(float)(q->x1-q->x0))*scale;
            v->position[1]=((float)q->y0+cy*(float)(q->y1-q->y0))*scale;
            v->position[2]=0.5f;
            v->position[3]=1.0f;
            v->color[0]=v->color[1]=v->color[2]=v->color[3]=255;
            v->uv[0]=((float)q->u0+cx*(float)(q->u1-q->u0))/256.0f;
            v->uv[1]=((float)q->v0+cy*(float)(q->v1-q->v0))/256.0f;
        }
    }
    pica_flush(v0,(u32)(n*6)*sizeof(NitroGx3dGpuVertex));
    sSignView=sComposeOver;
    sSignView.data=(void*)l->tex;
    present_state();
    NitroPort_PicaSetView(ortho,0.0f,1.0f);
    C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA);
    NitroPort_PicaBindVertices(v0);
    C3D_TexBind(0,&sSignView);
    C3D_DrawArrays(GPU_TRIANGLES,0,n*6);
    NitroPort_PicaSignPasses++;
}
static void sign_pass(const NitroPortPresentCompose *c,const C3D_Mtx *ortho)
{
    quad_pass(&c->sign,ortho,2.0f,0.0f);
}

/* The 3D's two quads at the compose's scale (2), moved left by scroll
 * pixels and wrapped at 512, as BG0HOFS moves the 3D layer. */
/* Where a 256 x 192 picture goes in its 256 x 256 RGBA8 texture: 64 rows
 * (8 rows of tiles, 64 KB) in, so that its rows sit where the 2D's do
 * (uploaded from 256 x 256, the DS's 192 rows first: with the flip, row y
 * is the texture's row 255 - y, and v = y / 256 reads it). From the
 * texture's start, the 3D was drawn 64 DS lines too low (the first GPU
 * compose on the console, 2026-11-27). */
static u32 *compose_rows(C3D_Tex *tex)
{
    return (u32*)((u8*)tex->data+64*256*4);
}

/* One strip of the 3D: DS lines y0 to y1 - 1, the DS's columns x0 to x1 - 1
 * (cut to where the texture is), the texture's column 0 at DS column tx
 * and W columns wide; at ox + x * sx, y * sy on the target; texture v 1 -
 * y / 256 (flip) or y / 256. Returns the vertices written (0 or 6). */
static int compose_strip(NitroGx3dGpuVertex *v,int y0,int y1,int x0,int x1,int tx,int W,float ox,float sx,float sy,
                         int flip)
{
    static const float corner[6][2]={{0,0},{0,1},{1,1},{0,0},{1,1},{1,0}};
    int i;
    if(x0<tx)x0=tx;
    if(x1>tx+W)x1=tx+W;
    if(x0>=x1 || y0>=y1)return 0;
    for(i=0;i<6;i++){
        int x=corner[i][0]?x1:x0,y=corner[i][1]?y1:y0;
        v[i].position[0]=ox+(float)x*sx;
        v[i].position[1]=(float)y*sy;
        v[i].position[2]=0.5f;
        v[i].position[3]=1.0f;
        v[i].color[0]=v[i].color[1]=v[i].color[2]=v[i].color[3]=255;
        v[i].uv[0]=(float)(x-tx)/(float)W;
        /* (a ring texture's (flip): its rows' sRingRowsFrac the DS's 192) */
        v[i].uv[1]=flip?1.0f-(float)y/192.0f*sRingRowsFrac:(float)y/256.0f;
    }
    return 6;
}

/* The 3D's strips at the compose's scale (2), each run of lines with one
 * scroll moved left by it (BG0HOFS, wrapped at 512: -256 to 255), as the DS
 * moves the 3D layer: over the DS's size texture (its 256 columns), over a
 * 2x one (wide: a wider view's, its middle 256 columns the DS's, the rest
 * moved with them), and with a wider view the screen's sides (32 DS
 * columns each side, at 1.25 the DS's pixel: the upper screen's 400 x
 * 240) from the same texture. Where the moved texture doesn't reach,
 * nothing is drawn (the 2D behind shows, as on the DS). */
static void compose_3d_quads(const NitroPortPresentCompose *c,int wide)
/* (wide: the view's width in DS pixels, or 0) */
{
    NitroGx3dGpuVertex *a=sCompose3dQuad,*b=sCompose3dQuad+COMPOSE_SET,*sd=sCompose3dQuad+2*COMPOSE_SET;
    int na=0,nb=0,ns=0,y0=0,W=wide?wide:256,L=-(W-256)/2;
    while(y0<192){
        int s=c->scroll3dLines?c->scroll3dLine[y0]:c->scroll3d,y1=y0+1;
        if(c->scroll3dLines){
            while(y1<192 && c->scroll3dLine[y1]==c->scroll3dLine[y0])y1++;
        }else{
            y1=192;
        }
        s&=511;
        if(s>=256)s-=512;
        na+=compose_strip(a+na,y0,y1,0,256,-s,256,0.0f,2.0f,2.0f,0);
        nb+=compose_strip(b+nb,y0,y1,0,256,L-s,W,0.0f,2.0f,2.0f,1);
        if(wide){
            ns+=compose_strip(sd+ns,y0,y1,-32,0,L-s,W,40.0f,1.25f,1.25f,1);
            ns+=compose_strip(sd+ns,y0,y1,256,288,L-s,W,40.0f,1.25f,1.25f,1);
        }
        y0=y1;
    }
    /* (the two sets drawn with one count: the shorter padded with empty
     * triangles) */
    while(na<nb){memset(&a[na],0,sizeof(a[na]));na++;}
    while(nb<na){memset(&b[nb],0,sizeof(b[nb]));nb++;}
    sCompose3dN=na;
    sComposeSidesN=ns;
    pica_flush(sCompose3dQuad,(u32)(2*COMPOSE_SET+ns)*sizeof(NitroGx3dGpuVertex));
}

/* One eye's picture composed into its sharp texture (twice the size,
 * nearest): the 2D behind (bound already in under), the 3D blended by its
 * own alpha (premultiplied: what it covers plus what's behind by the rest),
 * the 2D in front the same way, the master brightness. */
/* ("composeunder 0|1", a debug command: the 2D behind always drawn, or
 * left out under an opaque 3D) */
static volatile int sComposeSkipUnder=1;
u32 NitroPort_PicaComposeUnderSkipped,NitroPort_PicaComposeUnderFolded;
void NitroPort_PicaSetComposeSkipUnder(int on)
{
    __atomic_store_n(&sComposeSkipUnder,on!=0,__ATOMIC_RELAXED);
}

static u32 sComposeOverPasses,sComposeEyes;   /* (the [batches] line) */
/* BLDCNT's brightness on the 3D (c->tint3d 2 brighter, 3 darker, by evy
 * sixteenths): white or black over the 3D's quads drawn last, weighed by
 * its alpha, so its opaque pixels change as the DS changes them (c + (1 -
 * c) k, c (1 - k)) and the 2D behind where it's clear doesn't. */
u32 NitroPort_PicaTintPasses;
static void tint_pass(const NitroPortPresentCompose *c,int count)
{
    C3D_TexEnv *env;
    unsigned k,v;
    if(!c || (c->tint3d!=2 && c->tint3d!=3) || c->evy<=0)return;
    k=(unsigned)(c->evy>16?16:c->evy)*255u/16u;
    v=c->tint3d==2?255u:0u;
    env=C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env,C3D_RGB,GPU_CONSTANT,0,0);
    C3D_TexEnvFunc(env,C3D_RGB,GPU_REPLACE);
    C3D_TexEnvSrc(env,C3D_Alpha,GPU_TEXTURE0,GPU_CONSTANT,0);
    C3D_TexEnvFunc(env,C3D_Alpha,GPU_MODULATE);
    C3D_TexEnvColor(env,v|(v<<8)|(v<<16)|(k<<24));
    C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_SRC_ALPHA,GPU_ONE_MINUS_SRC_ALPHA,GPU_ZERO,GPU_ONE);
    C3D_DrawArrays(GPU_TRIANGLES,0,count);
    NitroPort_PicaTintPasses++;
}
static void compose_eye(int k,C3D_Tex *under,C3D_Tex *tex3d,int has3d,const NitroPortPresentCompose *c,int is2x)
{
    sComposeEyes++;
    C3D_Mtx ortho;
    C3D_TexEnv *env;
    Mtx_Ortho(&ortho,0.0f,512.0f,0.0f,512.0f,0.0f,1.0f,true);
    present_state();
    NitroPort_PicaSetView(&ortho,0.0f,1.0f);
    NitroPort_PicaBindVertices(sPresentSharpQuad);
    /* (the 2D behind the 3D, unless the 3D covers it all: then the 3D's pass
     * writes every pixel, as it is) */
    if(has3d && c->opaque3d && !c->scroll3d && !c->scroll3dLines && __atomic_load_n(&sComposeSkipUnder,__ATOMIC_RELAXED)){
        NitroPort_PicaComposeUnderSkipped++;
        C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA);
    }else if(has3d && c->underUniform && !c->scroll3d && !c->scroll3dLines && __atomic_load_n(&sComposeSkipUnder,__ATOMIC_RELAXED)){
        /* (the 2D behind one colour, the 3D's quad over the whole picture:
         * the 3D over that colour in its own pass, the 3D's premultiplied
         * colour plus the colour times what the 3D leaves, written as it
         * is; a 512 x 384 pass less an eye) */
        env=C3D_GetTexEnv(0);
        C3D_TexEnvInit(env);
        C3D_TexEnvSrc(env,C3D_RGB,GPU_CONSTANT,GPU_TEXTURE0,GPU_TEXTURE0);
        C3D_TexEnvOpRgb(env,GPU_TEVOP_RGB_SRC_COLOR,GPU_TEVOP_RGB_ONE_MINUS_SRC_ALPHA,GPU_TEVOP_RGB_SRC_COLOR);
        C3D_TexEnvFunc(env,C3D_RGB,GPU_MULTIPLY_ADD);
        C3D_TexEnvSrc(env,C3D_Alpha,GPU_TEXTURE0,0,0);
        C3D_TexEnvFunc(env,C3D_Alpha,GPU_REPLACE);
        C3D_TexEnvColor(env,c->underColor);
        NitroPort_PicaBindVertices(is2x?sCompose3dQuad+COMPOSE_SET:sCompose3dQuad);
        C3D_TexBind(0,tex3d);
        C3D_DrawArrays(GPU_TRIANGLES,0,sCompose3dN);
        tint_pass(c,sCompose3dN);
        NitroPort_PicaComposeUnderFolded++;
        present_state();
        NitroPort_PicaSetView(&ortho,0.0f,1.0f);
        C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA);
        has3d=0;   /* (drawn) */
    }else{
        C3D_TexBind(0,under);
        C3D_DrawArrays(GPU_TRIANGLES,0,6);
        C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA);
    }
    if(has3d){
        NitroPort_PicaBindVertices(is2x?sCompose3dQuad+COMPOSE_SET:sCompose3dQuad);
        C3D_TexBind(0,tex3d);
        C3D_DrawArrays(GPU_TRIANGLES,0,sCompose3dN);
        if(c->tint3d==2 || c->tint3d==3){
            tint_pass(c,sCompose3dN);
            present_state();
            NitroPort_PicaSetView(&ortho,0.0f,1.0f);
            C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA);
        }
    }
    if(c->objs.n>0 && c->objsUnder){
        quad_pass(&c->objs,&ortho,2.0f,0.0f);   /* (a weather's sprites behind the 2D in front) */
        present_state();
        NitroPort_PicaSetView(&ortho,0.0f,1.0f);
        C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA);
    }
    if(c->over){
        sComposeOverPasses++;
        NitroPort_PicaBindVertices(sPresentSharpQuad);
        C3D_TexBind(0,sComposeOverCur);
        C3D_DrawArrays(GPU_TRIANGLES,0,6);
    }
    if(c->objs.n>0 && !c->objsUnder)quad_pass(&c->objs,&ortho,2.0f,0.0f);
    if(c->sign.tex && c->sign.n>0)sign_pass(c,&ortho);
    if((c->mbMode==1 || c->mbMode==2) && c->mbFactor>0){
        unsigned f=(unsigned)(c->mbFactor>16?16:c->mbFactor);
        unsigned a=f*255u/16u;
        unsigned v=c->mbMode==1?255u:0u;
        env=C3D_GetTexEnv(0);
        C3D_TexEnvInit(env);
        C3D_TexEnvSrc(env,C3D_Both,GPU_CONSTANT,0,0);
        C3D_TexEnvFunc(env,C3D_Both,GPU_REPLACE);
        C3D_TexEnvColor(env,v|(v<<8)|(v<<16)|(a<<24));
        C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_SRC_ALPHA,GPU_ONE_MINUS_SRC_ALPHA,GPU_ZERO,GPU_ONE);
        NitroPort_PicaBindVertices(sComposeFullQuad);
        C3D_DrawArrays(GPU_TRIANGLES,0,6);
    }
    (void)k;
}

/* The pass-through state for the present's quads: the texture as it is. */
static void present_state(void)
{
    C3D_TexEnv *env;
    C3D_BindProgram(&sProgram);
    sBoundTexKnown=0;
    env=C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env,C3D_Both,GPU_TEXTURE0,0,0);
    C3D_TexEnvFunc(env,C3D_Both,GPU_REPLACE);
    C3D_FogGasMode(GPU_NO_FOG,GPU_PLAIN_DENSITY,false);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthTest(false,GPU_ALWAYS,GPU_WRITE_COLOR);
    C3D_StencilTest(false,GPU_ALWAYS,0,0,0);
    C3D_AlphaTest(false,GPU_ALWAYS,0);
    C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ZERO,GPU_ONE,GPU_ZERO);
}

/* A quad over x0, y0, w x h of the target, the picture's 256 x 192. */
/* (the lower screen as a menu, port_lowermenu.c) Its picture as a 512 x
 * 256 RGB565 texture, copied in when it changes; its quad (the 320 x 240 at
 * the texture's corner) and the panel's (the DS's lower screen). Made the
 * first time it's shown. */
static C3D_Tex sMenuTex;
static NitroGx3dGpuVertex *sMenuQuad,*sMenuPanelQuad;
static int sMenuMade;
static u32 sMenuSerial;
static void present_quad(NitroGx3dGpuVertex *q,float x0,float y0,float w,float h);
static int lowermenu_ready(void)
{
    u32 serial;
    if(sMenuMade==0){
        static const float corner[6][2]={{0,0},{0,1},{1,1},{0,0},{1,1},{1,0}};
        int i;
        sMenuMade=-1;
        sMenuQuad=linearAlloc(6*sizeof(NitroGx3dGpuVertex));
        sMenuPanelQuad=linearAlloc(6*sizeof(NitroGx3dGpuVertex));
        if(!sMenuQuad || !sMenuPanelQuad || !C3D_TexInit(&sMenuTex,512,256,GPU_RGB565)){
            NitroPort_Log("[lowermenu] no memory for its picture: the lower screen as before");
            return 0;
        }
        C3D_TexSetFilter(&sMenuTex,GPU_NEAREST,GPU_NEAREST);
        C3D_TexSetWrap(&sMenuTex,GPU_CLAMP_TO_EDGE,GPU_CLAMP_TO_EDGE);
        for(i=0;i<6;i++){
            NitroGx3dGpuVertex *v=&sMenuQuad[i];
            v->position[0]=corner[i][0]*(float)LOWERMENU_W;
            v->position[1]=corner[i][1]*(float)LOWERMENU_H;
            v->position[2]=0.5f;
            v->position[3]=1.0f;
            v->color[0]=v->color[1]=v->color[2]=v->color[3]=255;
            v->uv[0]=corner[i][0]*((float)LOWERMENU_W/512.0f);
            v->uv[1]=corner[i][1]*((float)LOWERMENU_H/256.0f);
        }
        pica_flush(sMenuQuad,6*sizeof(NitroGx3dGpuVertex));
        present_quad(sMenuPanelQuad,(float)LOWERMENU_PANEL_X,(float)LOWERMENU_PANEL_Y,(float)LOWERMENU_PANEL_W,
                     (float)LOWERMENU_PANEL_H);
        sMenuSerial=LowerMenu_Serial()-1u;
        sMenuMade=1;
        NitroPort_Log("[lowermenu] its picture made");
    }
    if(sMenuMade<0)return 0;
    serial=LowerMenu_Serial();
    if(serial!=sMenuSerial){
        sMenuSerial=serial;
        LowerMenu_CopyTiled((uint16_t*)sMenuTex.data);
        pica_flush(sMenuTex.data,512u*256u*2u);
    }
    return 1;
}
static void present_quad(NitroGx3dGpuVertex *q,float x0,float y0,float w,float h)
{
    static const float corner[6][2]={{0,0},{0,1},{1,1},{0,0},{1,1},{1,0}};
    int i;
    for(i=0;i<6;i++){
        NitroGx3dGpuVertex *v=&q[i];
        v->position[0]=x0+corner[i][0]*w;
        v->position[1]=y0+corner[i][1]*h;
        v->position[2]=0.5f;
        v->position[3]=1.0f;
        v->color[0]=v->color[1]=v->color[2]=v->color[3]=255;
        /* (the picture's first row at v 0 after the upload's flip, its
         * 192 rows to v 0.75) */
        v->uv[0]=corner[i][0];
        v->uv[1]=corner[i][1]*(192.0f/256.0f);
    }
    pica_flush(q,6*sizeof(NitroGx3dGpuVertex));
}

/* The GPU's time a frame, as citro3d measures it (from the frame's end to
 * its queue done), scenes' and presents' apart, without disturbing them:
 * read when the next frame begins (the same thread draws both). Logged
 * every 240 presents as a [gputime] line. */
/* The 3D thread's time in a scene, by part (CPU timestamps, nothing
 * waited for that wasn't already): the wait for the GPU as each eye's frame
 * begins, its commands built, the frame ended, its colour read back, its
 * depth read back; logged with the [gputime] line, eyes counted apart. */
#define EYE_T 9
static u64 sEyeT[2][EYE_T];
static u32 sEyeN[2];
static const char *const kEyeTName[EYE_T]={"begin-wait","build","end","colour-back","depth-back",
                                          "(depth flush","transfer","invalidate)","(colour invalidate)"};

static u32 sReplays;   /* (second eyes replayed: the [gpueye] line) */
/* (the [gpueye] line: a scene's preparing before its first eye, summed:
 * the vertices built, their depths spread, the fog and banks, the setup) */
static u64 sPrepSum[4];
static u32 sPrepN;
static u64 sRenderTicks,sPresentAllTicks,sWindowT0,sWaitMark[2];   /* (this thread's time in scenes, in presents) */
static u32 sReplayWordSum,sReplayDraws;
static int sGpuTimeKind=-1;
static float sGpuTimeSum[2];
static u32 sGpuTimeN[2];
static void gpu_time_note(int kind)
{
    if(sGpuTimeKind>=0){
        sGpuTimeSum[sGpuTimeKind]+=C3D_GetDrawingTime();
        sGpuTimeN[sGpuTimeKind]++;
    }
    sGpuTimeKind=kind;
    if(kind==1 && sGpuTimeN[1]>=240){
        u64 now=svcGetSystemTick();
        static u64 last;
        float secs=last?(float)(now-last)/(float)SYSCLOCK_ARM11:0.0f;
        NitroPort_Log("[gputime] a scene %lu us (%lu), a present %lu us (%lu): the GPU %lu%% busy",
                      (unsigned long)(sGpuTimeN[0]?sGpuTimeSum[0]*1000.0f/(float)sGpuTimeN[0]:0.0f),
                      (unsigned long)sGpuTimeN[0],(unsigned long)(sGpuTimeSum[1]*1000.0f/(float)sGpuTimeN[1]),
                      (unsigned long)sGpuTimeN[1],
                      (unsigned long)(secs>0.0f?(sGpuTimeSum[0]+sGpuTimeSum[1])/(secs*10.0f):0.0f));
        last=now;
        {
            char line[600];
            size_t at=0;
            int e,k;
            for(e=0;e<2;e++)if(sEyeN[e]){
                at+=(size_t)snprintf(line+at,sizeof(line)-at," eye %d (%lu):",e,(unsigned long)sEyeN[e]);
                for(k=0;k<EYE_T;k++)
                    at+=(size_t)snprintf(line+at,sizeof(line)-at," %s %lu",kEyeTName[k],
                                         (unsigned long)(sEyeT[e][k]/sEyeN[e]/(SYSCLOCK_ARM11/1000000)));
            }
            if(at)NitroPort_Log("[gpueye] us a scene:%s; second eyes replayed %lu; %lu command words a draw",line,
                                (unsigned long)sReplays,(unsigned long)(sReplayDraws?sReplayWordSum/sReplayDraws:0));
            {
                u64 now=svcGetSystemTick(),span=sWindowT0?now-sWindowT0:0;
                if(span)NitroPort_Log("[gputhread] in %lu ms: scenes %lu ms, presents %lu ms; waited for the GPU %lu ms, "
                                      "for a framebuffer %lu ms",
                                      (unsigned long)(span/(SYSCLOCK_ARM11/1000u)),
                                      (unsigned long)(sRenderTicks/(SYSCLOCK_ARM11/1000u)),
                                      (unsigned long)(sPresentAllTicks/(SYSCLOCK_ARM11/1000u)),
                                      (unsigned long)((sFWaitAll-sWaitMark[0])/(SYSCLOCK_ARM11/1000u)),
                                      (unsigned long)((sSwapLateAll-sWaitMark[1])/(SYSCLOCK_ARM11/1000u)));
                sWaitMark[0]=sFWaitAll;
                sWaitMark[1]=sSwapLateAll;
                sWindowT0=now;
                sRenderTicks=sPresentAllTicks=0;
            }
            if(sPrepN)NitroPort_Log("[gpuprep] us a scene (%lu): build %lu, depths %lu (the GPU path's vertices %lu, "
                                    "the fog cap %lu, spread %lu, flush %lu), fog+banks %lu, setup %lu",
                                    (unsigned long)sPrepN,
                                    (unsigned long)(sPrepSum[0]/sPrepN/(SYSCLOCK_ARM11/1000000)),
                                    (unsigned long)(sPrepSum[1]/sPrepN/(SYSCLOCK_ARM11/1000000)),
                                    (unsigned long)(sPrepDepthPart[0]/sPrepN/(SYSCLOCK_ARM11/1000000)),
                                    (unsigned long)(sPrepDepthPart[1]/sPrepN/(SYSCLOCK_ARM11/1000000)),
                                    (unsigned long)(sPrepDepthPart[2]/sPrepN/(SYSCLOCK_ARM11/1000000)),
                                    (unsigned long)(sPrepDepthPart[3]/sPrepN/(SYSCLOCK_ARM11/1000000)),
                                    (unsigned long)(sPrepSum[2]/sPrepN/(SYSCLOCK_ARM11/1000000)),
                                    (unsigned long)(sPrepSum[3]/sPrepN/(SYSCLOCK_ARM11/1000000)));
            if(NitroPort_PicaGpvStats[0]|NitroPort_PicaGpvStats[1]){
                NitroPort_Log("[gpupath] its vertices in chunks: here %lu, the helper's %lu; waited for it %lu times, "
                              "%lu us",
                              (unsigned long)NitroPort_PicaGpvStats[0],(unsigned long)NitroPort_PicaGpvStats[1],
                              (unsigned long)NitroPort_PicaGpvStats[2],
                              (unsigned long)(NitroPort_PicaGpvStats[3]/(SYSCLOCK_ARM11/1000000)));
                memset(NitroPort_PicaGpvStats,0,sizeof(NitroPort_PicaGpvStats));
            }
            if(sDrawsAll){
                char bits[256];
                size_t at=0;
                int k;
                bits[0]=0;
                for(k=2;k<32;k++)if(sRawDirtyBit[k] && at<sizeof(bits)-16)
                    at+=(size_t)snprintf(bits+at,sizeof(bits)-at," %d:%lu",k,(unsigned long)sRawDirtyBit[k]);
                NitroPort_Log("[gpuprep] draws %lu: raw %lu, refused %lu (the last batch or a recording) and %lu "
                              "(citro3d's state dirty; its flag bits:%s); written directly: fragment state %lu, "
                              "texture binds %lu; the GPU path's draws %lu, raw %lu",
                              (unsigned long)sDrawsAll,(unsigned long)sRawDraws,(unsigned long)sRawRefused[0],
                              (unsigned long)sRawRefused[1],bits,(unsigned long)sDirectFx,(unsigned long)sDirectTex,
                              (unsigned long)sElementsAll,(unsigned long)sRawElements);
                sDirectFx=sDirectTex=0;
                sElementsAll=sRawElements=0;
                {
                    const u64 us=SYSCLOCK_ARM11/1000000;
                    u32 nc=sDrawsAll-sRawDraws;
                    NitroPort_Log("[gpuprep] the draws' time: citro3d's %lu us each (%lu us a scene), the raw %lu us each; "
                                  "the batch loop's textures %lu us a scene, its states %lu",
                                  (unsigned long)(nc?sDrawT[0]/nc/us:0),
                                  (unsigned long)(sPrepSetupN?sDrawT[0]/sPrepSetupN/us:0),
                                  (unsigned long)(sRawDraws?sDrawT[1]/sRawDraws/us:0),
                                  (unsigned long)(sPrepSetupN?sLoopTexT/sPrepSetupN/us:0),
                                  (unsigned long)(sPrepSetupN?sLoopStateT/sPrepSetupN/us:0));
                    sDrawT[0]=sDrawT[1]=sLoopTexT=sLoopStateT=0;
                }
                sDrawsAll=sRawDraws=0;sRawRefused[0]=sRawRefused[1]=0;
                memset(sRawDirtyBit,0,sizeof(sRawDirtyBit));
            }
            {
                extern uint32_t NitroPort_Gx3dTexHashBytes[4];
                if(sPrepSetupN)NitroPort_Log("[gpuprep] the textures a scene: %lu hashed in %lu us, %lu KB of texels, %lu KB "
                                             "of palettes, %lu KB of 4x4 descriptors (%lu 4x4 textures), %lu of them "
                                             "texels hashed already with another palette",
                                             (unsigned long)(sTexHashN/sPrepSetupN),
                                             (unsigned long)(sTexHashTicks/sPrepSetupN/(SYSCLOCK_ARM11/1000000)),
                                             (unsigned long)(sTexHashBytes/sPrepSetupN/1024u),
                                             (unsigned long)(NitroPort_Gx3dTexHashBytes[1]/sPrepSetupN/1024u),
                                             (unsigned long)(NitroPort_Gx3dTexHashBytes[2]/sPrepSetupN/1024u),
                                             (unsigned long)(NitroPort_Gx3dTexHashBytes[3]/sPrepSetupN),
                                             (unsigned long)(sTexHashAgain/sPrepSetupN));
                memset(NitroPort_Gx3dTexHashBytes,0,sizeof(NitroPort_Gx3dTexHashBytes));
            }
            sTexHashN=sTexHashBytes=sTexHashAgain=0;
            sTexHashTicks=0;
            if(sPrepBatchN)NitroPort_Log("[gpuprep] the batches and edges, us a scene: the GPU path's draws %lu, the batches "
                                         "%lu, the ID pass %lu (%lu batches), the outlines %lu",
                                         (unsigned long)(sBatchPart[0]/sPrepBatchN/(SYSCLOCK_ARM11/1000000)),
                                         (unsigned long)(sBatchPart[1]/sPrepBatchN/(SYSCLOCK_ARM11/1000000)),
                                         (unsigned long)(sBatchPart[2]/sPrepBatchN/(SYSCLOCK_ARM11/1000000)),
                                         (unsigned long)(sBatchPartIds/sPrepBatchN),
                                         (unsigned long)(sBatchPart[3]/sPrepBatchN/(SYSCLOCK_ARM11/1000000)));
            memset(sBatchPart,0,sizeof(sBatchPart));
            sBatchPartIds=0;
            if(sPrepBatchN)NitroPort_Log("[gpuprep] the batches' loop, us a scene: the recorded commands' copy %lu (%lu words), "
                                         "each batch's draws and tests %lu (%lu batches)",
                                         (unsigned long)(sBatchPreCopy/sPrepBatchN/(SYSCLOCK_ARM11/1000000)),
                                         (unsigned long)(sBatchPreWords/sPrepBatchN),
                                         (unsigned long)(sBatchRest/sPrepBatchN/(SYSCLOCK_ARM11/1000000)),
                                         (unsigned long)(sBatchRestN/sPrepBatchN));
            sBatchPreCopy=sBatchPreWords=sBatchRest=0;
            if(sPrepBatchN)NitroPort_Log("[gpuprep] the batches' tails, us a scene: the stencil %lu, to the opaque ones' draws "
                                         "%lu, their draws %lu; the translucent ones %lu (%lu), their draws %lu",
                                         (unsigned long)(sBatchTail[0]/sPrepBatchN/(SYSCLOCK_ARM11/1000000)),
                                         (unsigned long)(sBatchTail[1]/sPrepBatchN/(SYSCLOCK_ARM11/1000000)),
                                         (unsigned long)(sBatchTail[2]/sPrepBatchN/(SYSCLOCK_ARM11/1000000)),
                                         (unsigned long)(sBatchTail[3]/sPrepBatchN/(SYSCLOCK_ARM11/1000000)),
                                         (unsigned long)(sBatchTrN/sPrepBatchN),
                                         (unsigned long)(sBatchTail[4]/sPrepBatchN/(SYSCLOCK_ARM11/1000000)));
            memset(sBatchTail,0,sizeof(sBatchTail));
            sBatchTrN=0;
            sBatchRestN=0;
            if(sPrepSetupN)NitroPort_Log("[gpuprep] the setup's us a scene (%u): before the textures %lu, the textures %lu, "
                                         "the frame's begin %lu, its building to the flush %lu; the batches and edges %lu",
                                         sPrepSetupN,
                                         (unsigned long)(sPrepSetupPart[0]/sPrepSetupN/(SYSCLOCK_ARM11/1000000)),
                                         (unsigned long)(sPrepSetupPart[1]/sPrepSetupN/(SYSCLOCK_ARM11/1000000)),
                                         (unsigned long)(sPrepSetupPart[2]/sPrepSetupN/(SYSCLOCK_ARM11/1000000)),
                                         (unsigned long)(sPrepSetupPart[3]/sPrepSetupN/(SYSCLOCK_ARM11/1000000)),
                                         (unsigned long)(sPrepBatchN?sPrepBatchTicks/sPrepBatchN/(SYSCLOCK_ARM11/1000000):0));
            sPrepBatchTicks=0;sPrepBatchN=0;
            memset(sPrepSetupPart,0,sizeof(sPrepSetupPart));
            sPrepSetupN=0;
            memset(sPrepSum,0,sizeof(sPrepSum));
            memset(sPrepDepthPart,0,sizeof(sPrepDepthPart));
            sPrepN=0;
            memset(sEyeT,0,sizeof(sEyeT));
            memset(sEyeN,0,sizeof(sEyeN));
        }
        sGpuTimeSum[0]=sGpuTimeSum[1]=0.0f;
        sGpuTimeN[0]=sGpuTimeN[1]=0;
    }
}

/* The GPU's time step by step ("gpuprof N", a debug command: the next N
 * scenes and presents). Each mark ends the frame there and begins the
 * next, which waits for the GPU: the time between marks is the GPU's for
 * what was queued between them, plus a mark's own cost (the "empty" step,
 * a mark straight after another). Logged as [gpuprof] lines when done. */
#define PROF_STEPS 16
static volatile int sProfFrames;
static int sProfOn;
static u64 sProfT,sProfSum[PROF_STEPS];
static u32 sProfN[PROF_STEPS];
static const char *sProfName[PROF_STEPS];
static C3D_RenderTarget *sProfTarget;

void NitroPort_PicaGpuProfile(int frames)
{
    __atomic_store_n(&sProfFrames,frames,__ATOMIC_RELAXED);
}

/* (a scene or present begins: whether this one's measured) */
static void prof_begin(C3D_RenderTarget *t)
{
    int was=sProfOn;
    sProfOn=__atomic_load_n(&sProfFrames,__ATOMIC_RELAXED)>0;
    if(sProfOn && !was)sProfDraws=sProfBinds=0;
    if(!sProfOn)return;
    sProfTarget=t;
    sProfT=svcGetSystemTick();
}

static void prof_mark(int id,const char *name)
{
    u64 now;
    if(!sProfOn)return;
    C3D_FrameEnd(GX_CMDLIST_FLUSH);
    C3D_FrameBegin(0);   /* (waits for the GPU) */
    now=svcGetSystemTick();
    sProfSum[id]+=now-sProfT;
    sProfN[id]++;
    sProfName[id]=name;
    if(sProfTarget)C3D_FrameDrawOn(sProfTarget);
    sProfT=svcGetSystemTick();
}

/* (outside a frame: a step that waited for itself, timed from t0) */
static void prof_add(int id,const char *name,u64 t0)
{
    if(!sProfOn)return;
    sProfSum[id]+=svcGetSystemTick()-t0;
    sProfN[id]++;
    sProfName[id]=name;
}

static void prof_end_scene(void)
{
    int i,left;
    char line[400];
    size_t at=0;
    if(!sProfOn)return;
    left=__atomic_sub_fetch(&sProfFrames,1,__ATOMIC_RELAXED);
    if(left>0)return;
    for(i=0;i<PROF_STEPS;i++)if(sProfN[i] && at<sizeof(line)-40)
        at+=(size_t)snprintf(line+at,sizeof(line)-at," %s %lu",sProfName[i],
                             (unsigned long)(sProfSum[i]/sProfN[i]/(SYSCLOCK_ARM11/1000000)));
    NitroPort_Log("[gpuprof] us a time:%s; a scene: %lu draws, %lu texture binds",line,
                  (unsigned long)(sProfDraws/(sProfN[1]?sProfN[1]:1)),(unsigned long)(sProfBinds/(sProfN[1]?sProfN[1]:1)));
    sProfDraws=sProfBinds=0;
    memset(sProfSum,0,sizeof(sProfSum));
    memset(sProfN,0,sizeof(sProfN));
}

/* ("gpubench", a debug command) The GPU's fill: a 512 x 384 quad drawn
 * 20 times into the compose's canvas, sampling a 256 x 256 RGB565 texture
 * in linear memory (FCRAM), the same in VRAM, and none: whether textures
 * read from FCRAM are what makes every step slow. Run by the next present,
 * outside its frame; logged as a [gpubench] line. */
static volatile int sBenchWanted;
void NitroPort_PicaGpuBench(void)
{
    __atomic_store_n(&sBenchWanted,1,__ATOMIC_RELAXED);
}

static u64 bench_draws(C3D_Tex *tex)
{
    C3D_Mtx ortho;
    C3D_TexEnv *env;
    u64 t0;
    int i;
    C3D_FrameBegin(0);
    C3D_FrameDrawOn(sPresentSharpTarget[0]);
    Mtx_Ortho(&ortho,0.0f,512.0f,0.0f,512.0f,0.0f,1.0f,true);
    present_state();
    NitroPort_PicaSetView(&ortho,0.0f,1.0f);
    NitroPort_PicaBindVertices(sPresentSharpQuad);
    env=C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    if(tex){
        C3D_TexBind(0,tex);
        C3D_TexEnvSrc(env,C3D_Both,GPU_TEXTURE0,0,0);
    }else{
        C3D_TexEnvSrc(env,C3D_Both,GPU_PRIMARY_COLOR,0,0);
    }
    C3D_TexEnvFunc(env,C3D_Both,GPU_REPLACE);
    for(i=0;i<20;i++)C3D_DrawArrays(GPU_TRIANGLES,0,6);
    t0=svcGetSystemTick();
    C3D_FrameEnd(GX_CMDLIST_FLUSH);
    C3Di_RenderQueueWaitDone();
    return svcGetSystemTick()-t0;
}

/* (200 small draws, 8 x 8 pixels each: mode 0 the same state, 1 the
 * texture switched between two before each, 2 the combiner changed before
 * each; what a draw call itself costs the GPU) */
static u64 bench_small(int mode,C3D_Tex *a,C3D_Tex *b)
{
    static NitroGx3dGpuVertex *q;
    C3D_Mtx ortho;
    u64 t0;
    int i;
    if(!q){
        static const float corner[6][2]={{0,0},{0,1},{1,1},{0,0},{1,1},{1,0}};
        q=linearAlloc(6*sizeof(*q));
        for(i=0;i<6;i++){
            q[i].position[0]=corner[i][0]*8.0f;
            q[i].position[1]=corner[i][1]*8.0f;
            q[i].position[2]=0.5f;
            q[i].position[3]=1.0f;
            q[i].color[0]=q[i].color[1]=q[i].color[2]=q[i].color[3]=255;
            q[i].uv[0]=corner[i][0]*0.03f;
            q[i].uv[1]=corner[i][1]*0.03f;
        }
        pica_flush(q,6*sizeof(*q));
    }
    C3D_FrameBegin(0);
    C3D_FrameDrawOn(sPresentSharpTarget[0]);
    Mtx_Ortho(&ortho,0.0f,512.0f,0.0f,512.0f,0.0f,1.0f,true);
    present_state();
    NitroPort_PicaSetView(&ortho,0.0f,1.0f);
    NitroPort_PicaBindVertices(q);
    C3D_TexBind(0,a);
    for(i=0;i<200;i++){
        if(mode==1)C3D_TexBind(0,(i&1)?b:a);
        if(mode==2){
            C3D_TexEnv *env=C3D_GetTexEnv(0);
            C3D_TexEnvInit(env);
            C3D_TexEnvSrc(env,C3D_Both,(i&1)?GPU_TEXTURE0:GPU_PRIMARY_COLOR,GPU_PRIMARY_COLOR,0);
            C3D_TexEnvFunc(env,C3D_Both,(i&1)?GPU_MODULATE:GPU_REPLACE);
        }
        C3D_DrawArrays(GPU_TRIANGLES,0,6);
    }
    t0=svcGetSystemTick();
    C3D_FrameEnd(GX_CMDLIST_FLUSH);
    C3Di_RenderQueueWaitDone();
    return svcGetSystemTick()-t0;
}

static void gpu_bench(void)
{
    static C3D_Tex lin,vram;
    static int made;
    u64 tl,tv,tn,us=SYSCLOCK_ARM11/1000000;
    if(!sPresentSharpTarget[0] || !sPresentSharpQuad){
        NitroPort_Log("[gpubench] no canvas (the sharp scaling off)");
        return;
    }
    if(!made){
        u32 i;
        if(!C3D_TexInit(&lin,256,256,GPU_RGB565) || !C3D_TexInitVRAM(&vram,256,256,GPU_RGB565)){
            NitroPort_Log("[gpubench] no room for the textures");
            return;
        }
        C3D_TexSetFilter(&lin,GPU_LINEAR,GPU_LINEAR);
        C3D_TexSetFilter(&vram,GPU_LINEAR,GPU_LINEAR);
        for(i=0;i<256u*256u;i++)((u16*)lin.data)[i]=(u16)(i*2654435761u>>16);
        pica_flush(lin.data,lin.size);
        /* (into VRAM by the GPU: the CPU may not write it) */
        C3D_SyncTextureCopy((u32*)lin.data,GX_BUFFER_DIM(lin.size/16u,0),(u32*)vram.data,
                            GX_BUFFER_DIM(lin.size/16u,0),lin.size,8);
        made=1;
    }
    tn=bench_draws(NULL);
    tl=bench_draws(&lin);
    tv=bench_draws(&vram);
    NitroPort_Log("[gpubench] 20 quads of 512 x 384: no texture %lu us, texture in FCRAM %lu us, in VRAM %lu us",
                  (unsigned long)(tn/us),(unsigned long)(tl/us),(unsigned long)(tv/us));
    if(sScene2xCount && sRingSize==256){
        /* (the read-back: the 3D's depth buffer, 256 x 192 x 4 bytes, to
         * linear memory: by the display transfer (untiled, as now), by a
         * texture copy (as it is, tiled), and the same colour buffer) */
        static u32 *dst;
        u64 t0,td,tt,tc;
        if(!dst)dst=linearAlloc(256*256*4);
        if(dst){
            C3D_RenderTarget *t=sScene2xT[0];
            t0=svcGetSystemTick();
            C3D_SyncDisplayTransfer((u32*)t->frameBuf.depthBuf,GX_BUFFER_DIM(GX3D_W,GX3D_H),dst,
                                    GX_BUFFER_DIM(GX3D_W,GX3D_H),GX3D_TRANSFER_FLAGS);
            td=svcGetSystemTick()-t0;
            t0=svcGetSystemTick();
            C3D_SyncTextureCopy((u32*)t->frameBuf.depthBuf,GX_BUFFER_DIM(GX3D_W*GX3D_H*4u/16u,0),dst,
                                GX_BUFFER_DIM(GX3D_W*GX3D_H*4u/16u,0),GX3D_W*GX3D_H*4u,8);
            tt=svcGetSystemTick()-t0;
            t0=svcGetSystemTick();
            C3D_SyncDisplayTransfer((u32*)t->frameBuf.colorBuf,GX_BUFFER_DIM(GX3D_W,GX3D_H),dst,
                                    GX_BUFFER_DIM(GX3D_W,GX3D_H),GX3D_TRANSFER_FLAGS);
            tc=svcGetSystemTick()-t0;
            NitroPort_Log("[gpubench] read-back of 192 KB: depth by display transfer %lu us, by texture copy %lu us; "
                          "colour by display transfer %lu us",
                          (unsigned long)(td/us),(unsigned long)(tt/us),(unsigned long)(tc/us));
        }
    }
    {
        u64 s0=bench_small(0,&lin,&vram),s1=bench_small(1,&lin,&vram),s2=bench_small(2,&lin,&vram);
        NitroPort_Log("[gpubench] 200 draws of 8 x 8: the same state %lu us, the texture switched each time %lu us, "
                      "the combiner changed each time %lu us",
                      (unsigned long)(s0/us),(unsigned long)(s1/us),(unsigned long)(s2/us));
    }
}

/* (the network console's GET /gpushot.raw) The screens as they are: read
 * from the framebuffers themselves (linear memory) by the asking thread,
 * the upper screen's left eye (240 x 400) then the lower (240 x 320),
 * RGB565, the framebuffers' own layout (columns of 240 pixels, bottom to
 * top). (A copy queued for the GPU after a present's frame hung the GPU's
 * queue now and then -- the presents stopped, then the console froze at
 * the restart, 2026-11-27: the GPU is left out of it.) The framebuffer read
 * is the one to be drawn next, a frame old, or partly the new one. */
static u16 *sShot;

/* (GET /gpushot-right.raw: the upper screen's right eye instead) */
int NitroPort_PicaShotRight;

int NitroPort_PicaShot(const u16 **top,const u16 **bottom,int timeoutMs)
{
    u16 w,h;
    u8 *fb;
    (void)timeoutMs;
    if(!sShot){
        sShot=malloc((240*400+240*320)*2);
        if(!sShot)return 0;
    }
    if(sFlight && sFbTop[0][0]){
        /* (frames in flight: the sets on the screens now) */
        int t=(int)(__atomic_load_n(&sFbShown[0],__ATOMIC_ACQUIRE)%FB_SETS);
        int b=(int)(__atomic_load_n(&sFbShown[1],__ATOMIC_ACQUIRE)%FB_SETS);
        fb=sFbTop[t][NitroPort_PicaShotRight?1:0];
        pica_invalidate(fb,240*400*2);
        memcpy(sShot,fb,240*400*2);
        if(__atomic_load_n(&sFbShown[1],__ATOMIC_ACQUIRE)>0){
            pica_invalidate(sFbBottom[b],240*320*2);
            memcpy(sShot+240*400,sFbBottom[b],240*320*2);
        }else{
            /* (the lower screen not drawn since: gfx's still on it) */
            fb=gfxGetFramebuffer(GFX_BOTTOM,GFX_LEFT,&w,&h);
            if(fb && (u32)w*h==240u*320u){
                pica_invalidate(fb,240*320*2);
                memcpy(sShot+240*400,fb,240*320*2);
            }
        }
        *top=sShot;
        *bottom=sShot+240*400;
        return 1;
    }
    fb=gfxGetFramebuffer(GFX_TOP,NitroPort_PicaShotRight?GFX_RIGHT:GFX_LEFT,&w,&h);
    if(!fb || (u32)w*h!=240u*400u)return 0;
    pica_invalidate(fb,240*400*2);
    memcpy(sShot,fb,240*400*2);
    fb=gfxGetFramebuffer(GFX_BOTTOM,GFX_LEFT,&w,&h);
    if(fb && (u32)w*h==240u*320u){
        pica_invalidate(fb,240*320*2);
        memcpy(sShot+240*400,fb,240*320*2);
    }
    *top=sShot;
    *bottom=sShot+240*400;
    return 1;
}

/* The wider screen's sides (the upper screen's 40 pixels left and right of
 * the DS's picture): the 3D of a wider view's 2x texture, over the 2D
 * behind's one colour unless the 3D covers it all, under the master
 * brightness; or black (tex NULL), for the presents after the wider view
 * ends, until every framebuffer has had its sides cleared. */
static NitroGx3dGpuVertex *sWideSides;
static int sWideSidesW;   /* (the view's width the sides' texture coordinates are for) */
static int sWideClear;   /* (upper-screen presents still to clear the sides of) */
u32 NitroPort_PicaWidePresents,NitroPort_PicaWideCleared;
u32 NitroPort_PicaWideWhy[6];
u32 NitroPort_PicaWideHeld,NitroPort_PicaRingNewest;
u32 NitroPort_PicaSceneKept[2];
u32 NitroPort_PicaOpaqueIgnored;
u32 NitroPort_PicaSceneOrder[4];
static volatile int sWideHoldOn=1;   /* ("widehold 0|1") */
void NitroPort_PicaSetWideHold(int on)
{
    __atomic_store_n(&sWideHoldOn,on!=0,__ATOMIC_RELAXED);
}
static void wide_sides(const C3D_Mtx *ortho,C3D_Tex *tex,const NitroPortPresentCompose *c,int viewW)
{
    C3D_TexEnv *env;
    static C3D_Tex sidesTex;
    static int sidesTexReady;
    C3D_Tex sidesView;
    const int sides2d=tex && c->sides;
    if(!sWideSides){
        /* (the 3D's quads, then the 2D behind's and the 2D in front's from
         * the side texture: each band 32 texels of its 128, a half texel
         * in from its edges, the filter not reaching the band beside) */
        static const float corner[6][2]={{0,0},{0,1},{1,1},{0,0},{1,1},{1,0}};
        int q,i;
        sWideSides=linearAlloc(36*sizeof(NitroGx3dGpuVertex));
        if(!sWideSides)return;
        for(q=0;q<6;q++)for(i=0;i<6;i++){
            NitroGx3dGpuVertex *v=&sWideSides[q*6+i];
            v->position[0]=((q&1)?360.0f:0.0f)+corner[i][0]*40.0f;
            v->position[1]=corner[i][1]*240.0f;
            v->position[2]=0.5f;
            v->position[3]=1.0f;
            v->color[0]=v->color[1]=v->color[2]=v->color[3]=255;
            v->uv[0]=((float)(q-2)*32.0f+0.5f+corner[i][0]*31.0f)/128.0f;
            v->uv[1]=corner[i][1]*0.75f;
        }
        pica_flush(sWideSides,36*sizeof(NitroGx3dGpuVertex));
    }
    if(sides2d && !sidesTexReady){
        if(!C3D_TexInit(&sidesTex,128,256,GPU_RGBA8))return;
        C3D_TexSetFilter(&sidesTex,GPU_LINEAR,GPU_LINEAR);
        C3D_TexSetWrap(&sidesTex,GPU_CLAMP_TO_EDGE,GPU_CLAMP_TO_EDGE);
        sidesTexReady=1;
    }
    if(sides2d){
        sidesView=sidesTex;
        sidesView.data=(void*)c->sides;
    }
    if(tex && viewW>=320 && viewW!=sWideSidesW){
        /* (the screen's 32 DS pixels each side of the DS's 256, the view
         * wider still: its edges past the screen's, for the eyes' shifts) */
        static const float corner[6][2]={{0,0},{0,1},{1,1},{0,0},{1,1},{1,0}};
        int q,i;
        float W=(float)viewW;
        sWideSidesW=viewW;
        for(q=0;q<2;q++)for(i=0;i<6;i++){
            NitroGx3dGpuVertex *v=&sWideSides[q*6+i];
            v->position[0]=(q?360.0f:0.0f)+corner[i][0]*40.0f;
            v->position[1]=corner[i][1]*240.0f;
            v->position[2]=0.5f;
            v->position[3]=1.0f;
            v->color[0]=v->color[1]=v->color[2]=v->color[3]=255;
            v->uv[0]=((q?(W+256.0f)*0.5f:(W-320.0f)*0.5f)+corner[i][0]*32.0f)/W;
            v->uv[1]=1.0f-corner[i][1]*sRingRowsFrac;
        }
        pica_flush(sWideSides,12*sizeof(NitroGx3dGpuVertex));
    }
    present_state();
    NitroPort_PicaSetView(ortho,0.0f,1.0f);
    NitroPort_PicaBindVertices(sWideSides);
    const int covered=c->opaque3d && !c->scroll3d && !c->scroll3dLines;
    if(sides2d && !covered){
        /* (the 2D behind, its bands) */
        C3D_TexBind(0,&sidesView);
        C3D_DrawArrays(GPU_TRIANGLES,12,12);
        C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA);
    }else if(!tex || !covered){
        /* (what's behind: the 2D's one colour, or black) */
        env=C3D_GetTexEnv(0);
        C3D_TexEnvInit(env);
        C3D_TexEnvSrc(env,C3D_Both,GPU_CONSTANT,0,0);
        C3D_TexEnvFunc(env,C3D_Both,GPU_REPLACE);
        C3D_TexEnvColor(env,tex && c->underUniform?(c->underColor|0xFF000000u):0xFF000000u);
        C3D_DrawArrays(GPU_TRIANGLES,0,12);
        present_state();
        NitroPort_PicaSetView(ortho,0.0f,1.0f);
        if(!tex)return;
        C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA);
    }
    /* (the 3D's strips of the sides: compose_3d_quads) */
    if(sComposeSidesN>0){
        NitroPort_PicaBindVertices(sCompose3dQuad+2*COMPOSE_SET);
        C3D_TexBind(0,tex);
        C3D_DrawArrays(GPU_TRIANGLES,0,sComposeSidesN);
        if(c->tint3d==2 || c->tint3d==3){
            tint_pass(c,sComposeSidesN);
            present_state();
            NitroPort_PicaSetView(ortho,0.0f,1.0f);
        }
        NitroPort_PicaBindVertices(sWideSides);
    }
    if(c->objSides.n>0 && c->objsUnder){
        quad_pass(&c->objSides,ortho,1.25f,40.0f);   /* (a weather's sprites on the sides, behind the 2D in front) */
        NitroPort_PicaBindVertices(sWideSides);
    }
    if(sides2d){
        /* (the 2D in front, premultiplied) */
        C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA,GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA);
        C3D_TexBind(0,&sidesView);
        C3D_DrawArrays(GPU_TRIANGLES,24,12);
    }
    if(c->objSides.n>0 && !c->objsUnder){
        quad_pass(&c->objSides,ortho,1.25f,40.0f);
        NitroPort_PicaBindVertices(sWideSides);
    }
    if((c->mbMode==1 || c->mbMode==2) && c->mbFactor>0){
        unsigned f=(unsigned)(c->mbFactor>16?16:c->mbFactor);
        unsigned a=f*255u/16u,v=c->mbMode==1?255u:0u;
        env=C3D_GetTexEnv(0);
        C3D_TexEnvInit(env);
        C3D_TexEnvSrc(env,C3D_Both,GPU_CONSTANT,0,0);
        C3D_TexEnvFunc(env,C3D_Both,GPU_REPLACE);
        C3D_TexEnvColor(env,v|(v<<8)|(v<<16)|(a<<24));
        C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_SRC_ALPHA,GPU_ONE_MINUS_SRC_ALPHA,GPU_ZERO,GPU_ONE);
        C3D_DrawArrays(GPU_TRIANGLES,0,12);
    }
    present_state();
}

/* ------------------------------------------------------ captured screens
 * The encounter effects capture the field's screen (a display capture,
 * 256 x 192) and draw it as a 3D texture that spins or breaks apart. The
 * DS's capture is the DS's picture: on the 3DS the screen shown is wider
 * and sharper, and the effect's first frame a step down from it, the
 * picture's resolution dropping for a moment (2026-12-08). Here the
 * capture is drawn from the screen as it was shown instead:
 * - when a capture of the wider view is armed (main_3ds.c's WideDecide,
 *   NitroPort_PicaCaptureSnap), the next present copies its upper screen's
 *   target, still the last picture shown, before drawing over it
 *   (capture_snap_copy), and draws it into a 512 x 256 texture laid out
 *   as the DS's 256 x 256 texture is at twice the size (capture_snap_draw):
 *   DS texel u the screen's column -10 + u * 420 / 256, where the
 *   effect, drawn in the DS's view and stretched over the screen
 *   (NitroPort_FieldEffectStretched), shows it; texel v its row v * 1.25;
 * - the capture made, its VRAM is noted (NitroPort_Gx3dNoteCapture, the
 *   display's thread), and a direct-colour 256 x 256 texture read from
 *   there is the snapshot instead (capture_texture), as long as the
 *   capture's bytes stay as they were. */
#define CAP_SNAP_X0 (-10.0f)               /* (the screen's column of DS texel 0) */
#define CAP_SNAP_SX (420.0f / 256.0f)      /* (its columns a DS texel) */
static volatile int sCapSnapWanted;        /* (NitroPort_PicaCaptureSnap: the next present copies) */
static volatile int sCapAwaitNote;         /* (a snapshot waits for its capture's VRAM) */
static const void *volatile sCapNoteDest;  /* (that VRAM) */
static volatile uint32_t sCapNoteSerial;
static volatile uint32_t sCapSnapSerial;   /* (the notes before the snapshot asked for) */
static uint32_t sCapSeen,sCapHash,sCapHashFrame,sCapUsedFrame;
static int sCapSnapDraw,sCapReady,sCapHashKnown;
static C3D_Tex sCapSnap,sCapTex;           /* (the screen's copy, 256 x 512; the capture's, 512 x 256) */
static C3D_RenderTarget *sCapTarget;
static int sCapHold;   /* (the snapshot shown as it is, capture_hold) */
static NitroGx3dGpuVertex *sCapQuads;
void NitroPort_PicaCaptureSnap(void)
{
    __atomic_store_n(&sCapSnapSerial,__atomic_load_n(&sCapNoteSerial,__ATOMIC_ACQUIRE),__ATOMIC_RELEASE);
    __atomic_store_n(&sCapAwaitNote,1,__ATOMIC_RELEASE);
    __atomic_store_n(&sCapSnapWanted,1,__ATOMIC_RELEASE);
}
void NitroPort_Gx3dNoteCapture(const void *dest)
{
    if(!__atomic_load_n(&sCapAwaitNote,__ATOMIC_ACQUIRE))return;
    sCapAwaitNote=0;
    sCapNoteDest=dest;
    __atomic_add_fetch(&sCapNoteSerial,1u,__ATOMIC_RELEASE);
}
static void capture_free(void)
{
    if(sCapTarget){C3D_RenderTargetDelete(sCapTarget);sCapTarget=NULL;}
    if(sCapTex.data)C3D_TexDelete(&sCapTex);
    if(sCapSnap.data)C3D_TexDelete(&sCapSnap);
    if(sCapQuads){linearFree(sCapQuads);sCapQuads=NULL;}
    memset(&sCapTex,0,sizeof(sCapTex));
    memset(&sCapSnap,0,sizeof(sCapSnap));
    sCapReady=0;
    sCapSnapDraw=0;
    sCapHold=0;
}
/* (a vertex of the snapshot's quads: the capture's texel (u, v) from the
 * screen's (x, y). The screen's target is 240 x 400 (Mtx_OrthoTilt's): its
 * row r the screen's column r, its column 240 - y the screen's row y; a
 * texture's t counts from its last row, the copy's 512: t (512 - x) / 512,
 * s (240 - y) / 256. Found in Azahar, 2026-12-08: t (400 - x) / 512 showed
 * the picture 112 pixels over, black past the copy's 400 rows) */
static void capture_vertex(NitroGx3dGpuVertex *d,float u,float v,float x)
{
    float y=v*1.25f;
    d->position[0]=u*2.0f;
    d->position[1]=v;   /* (the DS's rows as they are: 512 x 256) */
    d->position[2]=0.5f;
    d->position[3]=1.0f;
    d->color[0]=d->color[1]=d->color[2]=d->color[3]=255;
    d->uv[0]=(240.0f-y)/256.0f;
    d->uv[1]=(512.0f-x)/512.0f;
}
/* The screen's copy's memory, made once, with the screens' (present_init):
 * its texture is a render target, which citro3d makes only in VRAM, and
 * made as an effect began the VRAM left was in pieces too small for it.
 * 1 if made. */
static int capture_alloc(void)
{
    if(sCapTex.data)return 1;
    /* (twice the DS's columns, its rows as they are: 256 KB, not 512 x 512's
     * 512, which with the 3D's four slots found no room, 2026-12-09) */
    if(vramSpaceFree()<512u*256u*2u || !C3D_TexInitVRAM(&sCapTex,512,256,GPU_RGB565)){
        memset(&sCapTex,0,sizeof(sCapTex));
        return 0;
    }
    C3D_TexSetFilter(&sCapTex,GPU_LINEAR,GPU_LINEAR);
    C3D_TexSetWrap(&sCapTex,GPU_CLAMP_TO_EDGE,GPU_CLAMP_TO_EDGE);
    sCapTarget=C3D_RenderTargetCreateFromTex(&sCapTex,GPU_TEXFACE_2D,0,-1);
    if(!C3D_TexInit(&sCapSnap,256,512,GPU_RGB565))memset(&sCapSnap,0,sizeof(sCapSnap));
    else{
        C3D_TexSetFilter(&sCapSnap,GPU_LINEAR,GPU_LINEAR);
        C3D_TexSetWrap(&sCapSnap,GPU_CLAMP_TO_EDGE,GPU_CLAMP_TO_EDGE);
    }
    sCapQuads=linearAlloc(24*sizeof(NitroGx3dGpuVertex));
    if(!sCapTarget || !sCapSnap.data || !sCapQuads){
        capture_free();
        return 0;
    }
    return 1;
}
/* (the present's thread, before its frame) The upper screen as shown last
 * copied, when a capture of it is armed. */
static void capture_snap_copy(void)
{
    static const float corner[6][2]={{0,0},{0,1},{1,1},{0,0},{1,1},{1,0}};
    float uL,uR,edge[4];
    int q,i;
    if(!__atomic_exchange_n(&sCapSnapWanted,0,__ATOMIC_ACQ_REL))return;
    sCapReady=0;
    if(!sPresentTarget[0]){
        NitroPort_Log("[capture] no upper screen target: the DS's capture");
        return;
    }
    if(!sCapTex.data && !capture_alloc()){
        NitroPort_Log("[capture] no memory for the screen's copy: the DS's capture");
        return;
    }
    /* (its 50 strips of 8 rows, 240 pixels of RGB565 each (240 units of 16
     * bytes), each into a strip of 256 pixels) */
    C3D_SyncTextureCopy((u32*)sPresentTarget[0]->frameBuf.colorBuf,GX_BUFFER_DIM(240u,0),(u32*)sCapSnap.data,
                        GX_BUFFER_DIM(240u,16u),240u*8u*2u*50u,8);
    /* (three quads: the screen's columns 0-400, and its edge columns carried
     * on past them, where the stretched effect's texels lie off the screen) */
    uL=(0.5f-CAP_SNAP_X0)/CAP_SNAP_SX;
    uR=(399.5f-CAP_SNAP_X0)/CAP_SNAP_SX;
    edge[0]=0.0f;edge[1]=uL;edge[2]=uR;edge[3]=256.0f;
    for(q=0;q<3;q++)for(i=0;i<6;i++){
        float u=edge[q]+corner[i][0]*(edge[q+1]-edge[q]),v=corner[i][1]*192.0f;
        float x=q==0?0.5f:q==2?399.5f:CAP_SNAP_X0+u*CAP_SNAP_SX;
        capture_vertex(&sCapQuads[q*6+i],u,v,x);
    }
    pica_flush(sCapQuads,18*sizeof(NitroGx3dGpuVertex));
    /* (the screen's own quad: the copy back onto it as it was) */
    for(i=0;i<6;i++){
        NitroGx3dGpuVertex *d=&sCapQuads[18+i];
        float x=corner[i][0]*400.0f,y=corner[i][1]*240.0f;
        d->position[0]=x;
        d->position[1]=y;
        d->position[2]=0.5f;
        d->position[3]=1.0f;
        d->color[0]=d->color[1]=d->color[2]=d->color[3]=255;
        d->uv[0]=(240.0f-y)/256.0f;
        d->uv[1]=(512.0f-x)/512.0f;
    }
    pica_flush(sCapQuads,24*sizeof(NitroGx3dGpuVertex));
    sCapSnapDraw=1;
    sCapHold=1;
}
/* Whether this present's upper screen is the snapshot as it is: at an
 * effect's start, stretched (NitroPort_FieldEffectStretched), the presents
 * before its own 3D: the capture's frames, the CPU's picture of the DS's
 * 256 columns (the field narrower, stretched), and the scenes made in the
 * wider view before the effect's view came (its model in their middle,
 * the sides empty). Over at the first stretched present of a scene in the
 * DS's view, or any present not stretched. */
static int capture_hold(float topX,float topW,const NitroPortPresentCompose *compose,int wide)
{
    if(!sCapHold)return 0;
    if(!(topX<=0.0f && topX+topW>=400.0f) || (compose && !wide)){
        sCapHold=0;
        return 0;
    }
    return 1;
}
/* (the present's thread, in its frame, before the screens are drawn) The
 * copy drawn into the capture's texture. */
static void capture_snap_draw(void)
{
    C3D_Mtx ortho;
    if(!sCapSnapDraw)return;
    sCapSnapDraw=0;
    if(!frame_draw_on(sCapTarget))return;
    C3D_RenderTargetClear(sCapTarget,C3D_CLEAR_COLOR,0,0);
    Mtx_Ortho(&ortho,0.0f,512.0f,0.0f,256.0f,0.0f,1.0f,true);
    present_state();
    NitroPort_PicaSetView(&ortho,0.0f,1.0f);
    NitroPort_PicaBindVertices(sCapQuads);
    C3D_TexBind(0,&sCapSnap);
    C3D_DrawArrays(GPU_TRIANGLES,0,18);
    sCapReady=1;
    sCapHashKnown=0;
    /* (its capture's note: the one after the snapshot was asked for, made
     * before this present or after it) */
    sCapSeen=__atomic_load_n(&sCapSnapSerial,__ATOMIC_ACQUIRE);
    sCapUsedFrame=sFrame;
    NitroPort_Log("[capture] the screen as shown copied for an effect's capture");
}
/* The screen's copy for a texture that is the capture as it was made, or
 * NULL. */
static C3D_Tex *capture_texture(uint32_t param,uint32_t palette,unsigned width,unsigned height)
{
    uint32_t offset=(param&0xFFFFu)*8u,serial;
    unsigned slot=offset>>17;
    if(!sCapReady)return NULL;
    serial=__atomic_load_n(&sCapNoteSerial,__ATOMIC_ACQUIRE);
    if(serial==sCapSeen)return NULL;   /* (not made yet) */
    if(NitroPort_Gx3dTexFormat(param)!=7u || width!=256u || height!=256u || slot>3u || !sBanks.texture[slot] ||
       (const void *)(sBanks.texture[slot]+(offset&0x1FFFFu))!=sCapNoteDest)
        return NULL;
    if(sCapHashFrame!=sFrame || !sCapHashKnown){
        /* (the bytes as the capture left them: checked once a scene) */
        uint32_t hash=NitroPort_Gx3dTextureHash(&sBanks,param,palette);
        sCapHashFrame=sFrame;
        if(!sCapHashKnown){
            sCapHash=hash;
            sCapHashKnown=1;
            NitroPort_Log("[capture] the effect's texture drawn from the screen's copy");
        }else if(hash!=sCapHash){
            sCapReady=0;
            NitroPort_Log("[capture] the captured screen's VRAM written over: the screen's copy dropped");
            return NULL;
        }
    }
    sCapUsedFrame=sFrame;
    return &sCapTex;
}

extern u32 NitroPort_PicaWideWhy[6];
extern u32 NitroPort_PicaSceneOrder[4];
extern u32 NitroPort_PicaOpaqueIgnored;
extern u32 NitroPort_PicaSceneKept[2];
static int pica_present(const u16 *topLeft,const u16 *topRight,const u16 *bottom,float topX,float topY,
                        float topW,float topH,const NitroPortPresentCompose *compose);
int NitroPort_PicaPresent(const u16 *topLeft,const u16 *topRight,const u16 *bottom,float topX,float topY,
                          float topW,float topH,const NitroPortPresentCompose *compose)
{
    u64 t0=svcGetSystemTick();
    int r=pica_present(topLeft,topRight,bottom,topX,topY,topW,topH,compose);
    sPresentAllTicks+=svcGetSystemTick()-t0;
    return r;
}
static int pica_present(const u16 *topLeft,const u16 *topRight,const u16 *bottom,float topX,float topY,
                        float topW,float topH,const NitroPortPresentCompose *compose)
{
    const u16 *src[3];
    C3D_Tex *tex2x[2]={NULL,NULL};
    int slot2x[2]={-1,-1};   /* (their ring slots) */
    const D3dRec *drec[2]={NULL,NULL};
    int deye[2]={0,0},direct=0;
    int k,pass;
    unsigned drawnMask=0;   /* (the screens' targets drawn on: k 0-2) */
    int stereo3d=0,wide=0,capHold=0,w8=0;
    u64 pt0=svcGetSystemTick(),pt1,pt2=0,pt3,pt4;
    if(!present_init())return 0;
    flight_apply();
    capture_snap_copy();
    {
        /* (the band of rows, a multiple of 8: the tiles' rows) */
        int lo=(int)topX,hi=(int)(topX+topW);
        if(__atomic_load_n(&sFbBandOn,__ATOMIC_RELAXED) && topY==0.0f && topH==240.0f && (float)lo==topX &&
           (float)hi==topX+topW && lo>=0 && hi<=400 && !(lo&7) && !(hi&7) && hi>lo){
            sFbBandLo=lo;
            sFbBandHi=hi;
        }else{
            sFbBandLo=0;
            sFbBandHi=400;
        }
    }
    if(__atomic_load_n(&sBenchWanted,__ATOMIC_RELAXED)){
        sBenchWanted=0;
        gpu_bench();
    }
    if(compose && !sComposeReady)compose=NULL;
    {
        /* (the 3D into the screens: no 2D in front or scroll, both eyes'
         * scenes recorded) */
        int st=compose && (compose->ring3d?compose->src3d[1]!=NULL && compose->src3d[1]!=compose->src3d[0]:0);
        if(compose && compose->ring3d && __atomic_load_n(&sDirectOn,__ATOMIC_RELAXED) && sPresentDepth==3 &&
           !compose->over && !compose->sign.n && !compose->objs.n && !compose->objSides.n && !compose->scroll3d &&
           !compose->scroll3dLines){
            drec[0]=d3d_find(compose->src3d[0],&deye[0]);
            if(st)drec[1]=d3d_find(compose->src3d[1],&deye[1]);
            direct=drec[0]!=NULL && (!st || drec[1]!=NULL);
        }
    }
    if(compose){
        topRight=NULL;
        stereo3d=compose->ring3d?compose->src3d[1]!=NULL && compose->src3d[1]!=compose->src3d[0]
                                :compose->raw3d[1]!=NULL && compose->raw3d[1]!=compose->raw3d[0];
        for(k=0;k<2;k++){
            if(direct || (k==1 && !stereo3d)){
                tex2x[k]=NULL;
            }else if(k==0){
                slot2x[0]=scene2x_find_eye(compose->src3d[0],0);
                tex2x[0]=scene2x_slot_tex(slot2x[0],compose->src3d[0]);
            }else{
                /* (the right eye of the left eye's scene: never another's) */
                slot2x[1]=scene2x_pair(slot2x[0]);
                if(slot2x[1]<0)slot2x[1]=scene2x_find_eye(compose->src3d[1],1);
                tex2x[1]=scene2x_slot_tex(slot2x[1],compose->src3d[1]);
            }
            if((compose->raw3d[k] || compose->ring3d) && (k==0 || stereo3d)){
                if(tex2x[k])NitroPort_PicaScene2xUsed++;
                else if(sScene2xCount)NitroPort_PicaScene2xMissed++;
            }
        }
        /* (a wider view's 3D: the sides drawn from it too) */
        wide=!direct && tex2x[0] && (!stereo3d || tex2x[1])?sScene2xWide[slot2x[0]]:0;
        /* (why a present isn't wide: NitroPort_PicaWideWhy, the [wide] line) */
        if(!wide)NitroPort_PicaWideWhy[direct?0:!tex2x[0]?1:stereo3d && !tex2x[1]?2:compose->scroll3d?3:4]++;
        else if(stereo3d && sScene2xWide[slot2x[1]]!=wide)NitroPort_PicaWideWhy[5]++;
        /* (a present that would show the DS's narrower picture, or one eye
         * of another width, in the middle of the wider view: its 2x texture
         * already drawn over by a newer scene (the ring holds 4: with the
         * slider up and in-between scenes, two scenes), the 1x squeezed and
         * the sides black for a frame, the flicker the user saw. The
         * newest scene's textures instead, a frame or so ahead. (Not the
         * upper screen left as it was: with 4 framebuffers in turn that
         * showed one 4 presents old, a jump back.) */
        if(sWideClear>0 && !direct && topLeft && __atomic_load_n(&sWideHoldOn,__ATOMIC_RELAXED) &&
           (!wide || (stereo3d && sScene2xWide[slot2x[1]]!=wide))){
            C3D_Tex *n0,*n1;
            int w=scene2x_newest(stereo3d,&n0,&n1);
            if(w){
                tex2x[0]=n0;
                if(stereo3d)tex2x[1]=n1;
                wide=w;
                NitroPort_PicaWideHeld++;
            }
        }
        /* (the 3D at the 3DS's resolution: a present whose scene's slot was
         * drawn over since (with three slots, before four fit) took the DS-size
         * read-back, the screen the DS's resolution and narrower for that
         * frame, a few times a second on the console, 2026-12-08. The
         * newest scene's instead, a frame or so ahead; rare with four.) */
        if(sScene2xCount && sRingSize==512 && !direct && topLeft && (compose->raw3d[0] || compose->ring3d) &&
           (!tex2x[0] || (stereo3d && !tex2x[1]))){
            int n0,n1;
            if(scene2x_newest_any(stereo3d,&n0,&n1)){
                slot2x[0]=n0;
                tex2x[0]=&sScene2x[n0];
                if(stereo3d){
                    slot2x[1]=n1;
                    tex2x[1]=&sScene2x[n1];
                }
                wide=sScene2xWide[n0];
                NitroPort_PicaRingNewest++;
            }
        }
    }
    if(compose && tex2x[0] && wide && !direct && __atomic_load_n(&sWideHoldOn,__ATOMIC_RELAXED)){
        /* (never a scene older than the one shown before: that one again,
         * if its texture still has it; and the eyes always of one scene:
         * its right eye's texture gone, its left eye's for both, not
         * another scene's right eye (with the slider up, the battle's
         * background seemed to darken for a frame, very rarely)) */
        static int lastSlot=-1;
        static u32 lastSeq;
        int s0=(int)(tex2x[0]-sScene2x);
        if(s0>=0 && s0<sScene2xCount){
            if(lastSlot>=0 && (s32)(sScene2xSeq[s0]-lastSeq)<0 && sScene2xSeq[lastSlot]==lastSeq &&
               sScene2xImage[lastSlot] && sScene2xDrawn[lastSlot] && sScene2xWide[lastSlot]==wide &&
               (!stereo3d || scene2x_pair(lastSlot)>=0)){
                s0=lastSlot;
                tex2x[0]=&sScene2x[s0];
                if(stereo3d)tex2x[1]=&sScene2x[scene2x_pair(s0)];
                NitroPort_PicaSceneKept[0]++;
            }
            if(stereo3d){
                int s1=tex2x[1]?(int)(tex2x[1]-sScene2x):-1;
                if(s1<0 || s1>=sScene2xCount || sScene2xSeq[s1]!=sScene2xSeq[s0]+1){
                    int p=scene2x_pair(s0);
                    if(p>=0 && sScene2xDrawn[p] && sScene2xWide[p]==wide)tex2x[1]=&sScene2x[p];
                    else tex2x[1]=tex2x[0];
                    NitroPort_PicaSceneKept[1]++;
                }
            }
            lastSlot=s0;
            lastSeq=sScene2xSeq[s0];
        }
    }
    if(compose && topLeft && tex2x[0]){
        /* (the scenes shown, in order: NitroPort_PicaSceneOrder, the [order]
         * line: a present going back to an older scene than the one before;
         * the eyes of two scenes; the same scene again) */
        static u32 lastSeq;
        int i0=(int)(tex2x[0]-sScene2x),i1=stereo3d && tex2x[1]?(int)(tex2x[1]-sScene2x):-1;
        if(i0>=0 && i0<sScene2xCount){
            u32 q=sScene2xSeq[i0];
            if(lastSeq && (s32)(q-lastSeq)<0)NitroPort_PicaSceneOrder[0]++;
            else if(q==lastSeq)NitroPort_PicaSceneOrder[2]++;
            if(i1>=0 && i1<sScene2xCount && sScene2xSeq[i1]!=q+1)NitroPort_PicaSceneOrder[1]++;
            if(stereo3d)NitroPort_PicaSceneOrder[3]++;
            lastSeq=q;
        }
    }
    if(compose && compose->opaque3d && (tex2x[0] || tex2x[1])){
        /* ("the 3D covers every pixel" was worked out on the read-back image
         * at the DS's size, not on the 2x textures drawn from (another
         * scene, a wider view): the 2D behind drawn after all. Without it,
         * for a second after a CPU frame (a battle's start: its camera's
         * sweep) the battle's ground and sky showed what an earlier frame
         * left there, black or old stripes) */
        static NitroPortPresentCompose cc;
        cc=*compose;
        cc.opaque3d=0;
        compose=&cc;
        NitroPort_PicaOpaqueIgnored++;
    }
    if(sWide800<0)sWide800=wide800_init();
    if(topLeft)sFlatPresents=sEyeStrength!=0.0f?0:sFlatPresents<WIDE800_SETTLE?sFlatPresents+1:sFlatPresents;
    w8=sWide800 && sFlight && topLeft && sFlatPresents>=WIDE800_SETTLE && !stereo3d && topRight==NULL &&
       sPresentTarget[1];
    if(topLeft){
        /* (the sides: drawn, or cleared once the wider view is over, so the
         * whole width goes to the framebuffers) */
        if(wide){
            sWideClear=2*FB_SETS+2;
            NitroPort_PicaWidePresents++;
        }else if(sWideClear>0){
            sWideClear--;
            NitroPort_PicaWideCleared++;
        }
        if(wide || sWideClear>0){
            sFbBandLo=0;
            sFbBandHi=400;
        }
        capHold=capture_hold(topX,topW,compose,wide);
    }
    src[0]=topLeft;src[1]=topRight!=NULL?topRight:topLeft;src[2]=bottom;
    /* the pictures flushed, then into their textures (tiled): before the
     * frame, each transfer waited for; queued in it (in order before the
     * passes) when async */
    if(compose){
        u32 bytes=compose->tiled?256u*256u*4u:256u*192u*4u;
        for(k=0;k<2;k++){
            if(compose->raw3d[k] && (k==0 || stereo3d) && !tex2x[k])timed_flush(compose->raw3d[k],bytes);
        }
        if(compose->over)timed_flush(compose->over,bytes);
        if(compose->sides)timed_flush(compose->sides,128u*256u*4u);
        /* (tiled by the CPU: the textures over them as they are) */
        sComposeOverCur=&sComposeOver;
        if(compose->tiled){
            for(k=0;k<2;k++){
                sCompose3dView[k]=sCompose3d[k];
                if(compose->raw3d[k])sCompose3dView[k].data=(void*)compose->raw3d[k];
            }
            if(compose->over){
                sComposeOverView=sComposeOver;
                sComposeOverView.data=(void*)compose->over;
                sComposeOverCur=&sComposeOverView;
            }
        }
    }
    for(k=0;k<3;k++){
        if(src[k] && !(k==1 && topRight==NULL))timed_flush(src[k],256*256*2);
    }
    present_quad(sPresentQuad[0],topX,topY,topW,topH);
    present_quad(sPresentQuad[1],topX,topY,topW,topH);
    present_quad(sPresentQuad[2],0.0f,0.0f,320.0f,240.0f);
    if(compose && sFlight && sCompose3dQuadAll){
        sComposeQuadAlt^=1;
        sCompose3dQuad=sCompose3dQuadAll+(sComposeQuadAlt?COMPOSE_ALL:0);
    }
    if(compose)compose_3d_quads(compose,wide);
    pt1=svcGetSystemTick();
    for(pass=0;pass<2;pass++){
        if(pass==1){
            if(sFlight){
                flight_begin();
                gpu_time_note(1);   /* (its [gpueye] and [gpuprep] lines; the GPU's times aren't citro3d's here) */
            }else{
                if(!C3D_FrameBegin(0))return 0;
                gpu_time_note(1);
                tex_staging_reset();
            }
            pt2=svcGetSystemTick();
        }
        if(pass!=(sPresentAsync?1:0))continue;
        if(compose && !compose->tiled){
            /* (the 3D and the 2D in front; the 2D behind is topLeft, for
             * both eyes) */
            for(k=0;k<2;k++){
                const u32 *raw=compose->raw3d[k];
                if(!raw || (k==1 && !stereo3d))continue;
                /* (its 2x texture still there: nothing to upload) */
                if(tex2x[k])continue;
                timed_xfer(1,(u32*)raw,GX_BUFFER_DIM(256,192),compose_rows(&sCompose3d[k]),
                           GX_BUFFER_DIM(256,192),COMPOSE_UPLOAD);
            }
            if(compose->over)
                timed_xfer(1,(u32*)compose->over,GX_BUFFER_DIM(256,192),compose_rows(&sComposeOver),
                           GX_BUFFER_DIM(256,192),COMPOSE_UPLOAD);
        }
        for(k=0;k<3;k++){
            if(!src[k] || (k==1 && topRight==NULL))continue;
            if(sPresentTiled)continue;
            timed_xfer(1,(u32*)src[k],GX_BUFFER_DIM(256,256),(u32*)sPresentTex[k].data,
                       GX_BUFFER_DIM(256,256),PRESENT_TEX_UPLOAD);
        }
    }
    for(k=0;k<3;k++){
        sPresentView[k]=sPresentTex[k];
        if(sPresentTiled && src[k]){
            sPresentView[k].data=(void*)src[k];
            if(sPresentVramOn && !(k==1 && topRight==NULL)){
                /* (copied in, then read from VRAM) */
                C3D_SyncTextureCopy((u32*)src[k],GX_BUFFER_DIM(256u*256u*2u/16u,0),(u32*)sPresentVram[k].data,
                                    GX_BUFFER_DIM(256u*256u*2u/16u,0),256u*256u*2u,8);
                sPresentView[k].data=sPresentVram[k].data;
            }
        }
    }
    capture_snap_draw();
    prof_begin(NULL);
    prof_mark(7,"pres-uploads");
    /* the sharp (or composed) pictures first, then the screens (the
     * screens' targets drawn on are what C3D_FrameEnd transfers and
     * swaps: the profile's marks come before them) */
    for(k=0;k<3;k++){
        C3D_Mtx ortho;
        int pic=k==1 && ((topRight==NULL && !stereo3d) || !sPresentSharpTarget[1])?0:k;
        if(k==2 && !bottom)continue;
        if(k<2 && !topLeft)continue;   /* (the upper screen left as it is) */
        if(compose && k<2){
            /* (the upper screen composed: each eye with its 3D) */
            if(direct && pic==k && frame_draw_on(sPresentSharpTarget[k])){
                /* (the 2D behind alone: the 3D and the brightness go
                 * straight onto the screen) */
                NitroPortPresentCompose under=*compose;
                under.over=NULL;
                under.mbMode=0;
                compose_eye(k,&sPresentView[0],NULL,0,&under,0);
            }else if(sPresExp==2){
            }else if(!direct && pic==k && frame_draw_on(sPresentSharpTarget[k]))
                compose_eye(k,&sPresentView[0],tex2x[k]?tex2x[k]:compose->tiled?&sCompose3dView[k]:&sCompose3d[k],
                            compose->ring3d?tex2x[k]!=NULL:compose->raw3d[k]!=NULL,compose,
                            tex2x[k]!=NULL);
        }else if(sPresentSharpOn){
            /* twice the size, nearest, into the picture's sharp texture
             * (once for the eyes' shared picture) */
            if(pic==k && frame_draw_on(sPresentSharpTarget[k])){
                Mtx_Ortho(&ortho,0.0f,512.0f,0.0f,512.0f,0.0f,1.0f,true);
                present_state();
                NitroPort_PicaSetView(&ortho,0.0f,1.0f);
                NitroPort_PicaBindVertices(sPresentSharpQuad);
                C3D_TexBind(0,&sPresentView[k]);
                C3D_DrawArrays(GPU_TRIANGLES,0,6);
            }
        }
    }
    prof_mark(8,compose?"pres-compose":"pres-sharp");
    for(k=0;k<3;k++){
        C3D_Mtx ortho;
        int pic=k==1 && ((topRight==NULL && !stereo3d) || !sPresentSharpTarget[1])?0:k;
        C3D_Tex *tex=&sPresentView[pic];
        if(k==2 && !bottom)continue;
        if(k<2 && !topLeft)continue;
        /* (the right eye only with the slider up: in mono it was the left's
         * picture drawn and copied again, a screen nobody sees) */
        if(k==1 && topRight==NULL && !stereo3d && !w8)continue;
        if((compose && k<2) || sPresentSharpOn)tex=&sPresentSharp[pic];
        if(sPresentClears[k]<2){
            C3D_RenderTargetClear(sPresentTarget[k],C3D_CLEAR_ALL,0,0);   /* (black in any format) */
            sPresentClears[k]++;
        }else if(direct && k<2){
            C3D_RenderTargetClear(sPresentTarget[k],C3D_CLEAR_DEPTH,0,0xFFFFFFFFu);
        }
        if(sPresExp==3 && k<2)continue;   /* (nor their transfers) */
        if(!frame_draw_on(sPresentTarget[k]))continue;
        drawnMask|=1u<<k;
        if(sPresExp==1 && k<2)continue;
        /* (in the 800 px mode each target half the screen's 400 columns) */
        if(w8 && k<2)Mtx_OrthoTilt(&ortho,200.0f*(float)k,200.0f*(float)k+200.0f,240.0f,0.0f,0.0f,1.0f,true);
        else Mtx_OrthoTilt(&ortho,0.0f,k<2?400.0f:320.0f,240.0f,0.0f,0.0f,1.0f,true);
        present_state();
        NitroPort_PicaSetView(&ortho,0.0f,1.0f);
        if(k==2 && LowerMenu_On() && lowermenu_ready()){
            /* (the lower screen as a menu: its picture, the DS's lower
             * screen into its panel, smoothed from 256 x 192 to 240 x 180) */
            C3D_Tex view=*tex;
            NitroPort_PicaBindVertices(sMenuQuad);
            C3D_TexBind(0,&sMenuTex);
            C3D_DrawArrays(GPU_TRIANGLES,0,6);
            C3D_TexSetFilter(&view,GPU_LINEAR,GPU_LINEAR);
            NitroPort_PicaBindVertices(sMenuPanelQuad);
            C3D_TexBind(0,&view);
            C3D_DrawArrays(GPU_TRIANGLES,0,6);
        }else if(k<2 && capHold){
            /* (an effect's start: the screen as it was, capture_hold) */
            NitroPort_PicaBindVertices(sCapQuads+18);
            C3D_TexBind(0,&sCapSnap);
            C3D_DrawArrays(GPU_TRIANGLES,0,6);
        }else{
        NitroPort_PicaBindVertices(sPresentQuad[k]);
        C3D_TexBind(0,tex);
        C3D_DrawArrays(GPU_TRIANGLES,0,6);
        }
        /* (not when the picture itself covers the whole width, an encounter
         * effect stretched: the sides cleared over it for the presents after
         * the wider view ended, black bars for a third of a second as the
         * effect began, 2026-12-08) */
        if(k<2 && !direct && (wide || sWideClear>0) && !(topX<=0.0f && topX+topW>=400.0f))
            wide_sides(&ortho,wide?tex2x[k==1 && stereo3d?1:0]:NULL,compose,wide);
        if(direct && k<2){
            /* the eye's 3D, at the screen's resolution, then the master
             * brightness over it all */
            int e=k==1 && stereo3d?1:0;
            if(drec[e])d3d_present_eye(drec[e],deye[e],&ortho,topX,topY,topW,topH,sPresentQuad[k]);
            if((compose->mbMode==1 || compose->mbMode==2) && compose->mbFactor>0){
                unsigned f=(unsigned)(compose->mbFactor>16?16:compose->mbFactor);
                unsigned a=f*255u/16u,v=compose->mbMode==1?255u:0u;
                C3D_TexEnv *env;
                if(!sD3dFull){
                    sD3dFull=linearAlloc(6*sizeof(NitroGx3dGpuVertex));
                    if(sD3dFull)present_quad(sD3dFull,0.0f,0.0f,400.0f,240.0f);
                }
                if(sD3dFull){
                    present_state();
                    NitroPort_PicaSetView(&ortho,0.0f,1.0f);
                    env=C3D_GetTexEnv(0);
                    C3D_TexEnvInit(env);
                    C3D_TexEnvSrc(env,C3D_Both,GPU_CONSTANT,0,0);
                    C3D_TexEnvFunc(env,C3D_Both,GPU_REPLACE);
                    C3D_TexEnvColor(env,v|(v<<8)|(v<<16)|(a<<24));
                    C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_SRC_ALPHA,GPU_ONE_MINUS_SRC_ALPHA,GPU_ZERO,GPU_ONE);
                    NitroPort_PicaBindVertices(sD3dFull);
                    C3D_DrawArrays(GPU_TRIANGLES,0,6);
                }
            }
            present_state();
        }
    }
    /* (GX_CMDLIST_FLUSH: without it citro3d flushes the cache over all of
     * linear memory; what the passes read is flushed above) */
    if(sFlight){
        /* (the passes handed over; the targets into the framebuffers not
         * shown, once the present before has been swapped in; the swap
         * thread swaps when the GPU's done) */
        SwapRec r;
        u32 head=sSwapHead;
        flight_split();
        r.top=r.bottom=-1;
        r.stereo=w8?2:(drawnMask&2u)!=0;
        if(drawnMask&1u){
            r.top=++sFbSeq[0];
            fb_wait(0,r.top);
        }
        if(drawnMask&4u){
            r.bottom=++sFbSeq[1];
            fb_wait(1,r.bottom);
        }
        while(head-__atomic_load_n(&sSwapTail,__ATOMIC_ACQUIRE)>=SWAP_RING){
            LightEvent_Signal(&sSwapGo);
            svcSleepThread(100000);
        }
        for(k=0;k<3;k++)
            if(drawnMask&(1u<<k)){
                int set=(int)((k<2?r.top:r.bottom)%FB_SETS);
                u8 *fb=k==2?sFbBottom[set]:sFbTop[set][k];
                if(k<2 && sFbBandHi-sFbBandLo<400 && !sWide800){
                    u32 skip=(u32)sFbBandLo*240u*2u,rows=(u32)(sFbBandHi-sFbBandLo);
                    GX_DisplayTransfer((u32*)((u8*)sPresentTarget[k]->frameBuf.colorBuf+skip),GX_BUFFER_DIM(240,rows),
                                       (u32*)(fb+skip),GX_BUFFER_DIM(240,rows),PRESENT_TO_SCREEN);
                }else{
                    GX_DisplayTransfer((u32*)sPresentTarget[k]->frameBuf.colorBuf,GX_BUFFER_DIM(240,k<2?400:320),
                                       (u32*)fb,GX_BUFFER_DIM(240,k<2?400:320),PRESENT_TO_SCREEN);
                }
            }
        flight_end();
        r.end=sFSubmitted;
        sSwapRing[head%SWAP_RING]=r;
        __atomic_store_n(&sSwapHead,head+1u,__ATOMIC_RELEASE);
        LightEvent_Signal(&sSwapGo);
    }else C3D_FrameEnd(GX_CMDLIST_FLUSH);
    pt3=svcGetSystemTick();
    if(sProfOn && !sFlight){
        /* (the screens drawn and transferred, waited for) */
        u64 t0=sProfT;
        C3Di_RenderQueueWaitDone();
        prof_add(9,"pres-screens",t0);
    }
    if(!sPresentAsync){
        /* each target into its framebuffer, then the screens swapped */
        for(k=0;k<3;k++){
            int first=k==0;
            u16 fw,fh;
            u32 *fb;
            if(k==2 && !bottom)continue;
            if(k<2 && !topLeft)continue;
            fb=(u32*)gfxGetFramebuffer(k<2?GFX_TOP:GFX_BOTTOM,k==1?GFX_RIGHT:GFX_LEFT,&fw,&fh);
            timed_xfer(first?2:3,(u32*)sPresentTarget[k]->frameBuf.colorBuf,GX_BUFFER_DIM(240,k<2?400:320),
                       fb,GX_BUFFER_DIM(240,k<2?400:320),PRESENT_TO_SCREEN);
        }
    }
    pt4=svcGetSystemTick();
    if(!sPresentAsync){
        if(topLeft){
            u16 fw,fh;
            osd_top(gfxGetFramebuffer(GFX_TOP,GFX_LEFT,&fw,&fh));
            osd_top(gfxGetFramebuffer(GFX_TOP,GFX_RIGHT,&fw,&fh));
        }
        if(topLeft)gfxScreenSwapBuffers(GFX_TOP,true);
        if(bottom)gfxScreenSwapBuffers(GFX_BOTTOM,false);
    }
    NitroPort_PresentParts[0]+=pt1-pt0;
    NitroPort_PresentParts[1]+=pt2-pt1;
    NitroPort_PresentParts[2]+=pt3-pt2;
    NitroPort_PresentParts[3]+=pt4-pt3;
    NitroPort_PresentParts[4]+=svcGetSystemTick()-pt4;
    return 1;
}

static GPU_TEXTURE_WRAP_PARAM wrap_mode(uint32_t param,int repeatBit,int flipBit)
{
    if(!(param&(1u<<repeatBit)))return GPU_CLAMP_TO_EDGE;
    return (param&(1u<<flipBit))?GPU_MIRRORED_REPEAT:GPU_REPEAT;
}

/* Frees the least recently used texture not drawn this frame, to make
 * room. Returns it, or NULL if every texture is in use this frame. One
 * the GPU may still be reading (the frame it's drawing, NitroPort_PicaFrameOpen)
 * only once it's done. */
static TexEntry *evict_one(void)
{
    TexEntry *oldest=NULL;
    int i;
    for(i=0;i<TEX_CACHE_ENTRIES;i++){
        TexEntry *e=&sTextures[i];
        if(!e->used || e->lastFrame==sFrame)continue;
        if(sFramesOwn && (int32_t)(e->lastFrame-sFlightFrame)>0)continue;   /* (this frame's) */
        if(!oldest || e->lastFrame<oldest->lastFrame)oldest=e;
    }
    if(oldest && in_flight(oldest->lastFrame))settle();
    if(oldest)free_texture(oldest);
    return oldest;
}

/* The converted texture for (param, palette), converting it if it's new or
 * its source bytes changed (hashed at most once a frame). Texture data is
 * read here, on the 3D thread, not at SWAP: the game updates textures in
 * V-blank, as on the DS, so this is close enough. NULL if there's no
 * memory for it. */
/* Room for n words in a conversion buffer. */
static uint32_t *scratch(uint32_t **buf,size_t *have,size_t n)
{
    if(*have<n){
        uint32_t *grown=realloc(*buf,n*sizeof(uint32_t));
        if(!grown)return NULL;
        *buf=grown;*have=n;
    }
    return *buf;
}

/* Whether any of n RGBA8 texels isn't fully opaque. */
static int any_holes(const uint32_t *t,size_t n)
{
    size_t i;
    for(i=0;i<n;i++)if((t[i]&0xFFu)!=0xFFu)return 1;
    return 0;
}

/* A texture's texels into its PICA texture: as they are (nearest),
 * through NitroPort_Gx3dFilterTexels for the bilinear filter, or 2x2 until
 * its xBRZ is done (xbrz_work). 0 if there's no memory for the conversion. */
static u32 sConversionSeq;
/* PORT_GPU_LINDEC (diagnostic): decode through the rasterizer's own texel
 * sampler (NitroPort_Gx3dDecodeTexture) and tile that, instead of the
 * whole-texture fast decoder. The two agree on every format; a texture
 * that comes out differently names the fast decoder's fault. */
static int linear_decode(void)
{
    static int wanted=-1;
    if(wanted<0){
        const char *v=getenv("PORT_GPU_LINDEC");
        wanted=v!=NULL && atoi(v)!=0;
    }
    return wanted;
}
/* PORT_GPU_TEXLOG: the palette entries one texture is converted with, once
 * per conversion, so a texture that comes out dark can be traced to the
 * palette the decoder read. 0: no texture logged. */
static uint32_t tex_log_param(void)
{
    static uint32_t param=0xFFFFFFFFu;
    if(param==0xFFFFFFFFu){
        const char *v=getenv("PORT_GPU_TEXLOG");
        param=v!=NULL?(uint32_t)strtoul(v,NULL,16):0u;
    }
    return param;
}
static void log_texture_palette(const TexEntry *e)
{
    unsigned fmt=NitroPort_Gx3dTexFormat(e->param);
    uint32_t addr=e->palette*(fmt==2?8u:16u);
    unsigned slot=addr>>14,ofs=addr&0x3FFFu;
    const unsigned char *p=slot<6?sBanks.palette[slot]:NULL;
    unsigned v[8],i;

    for(i=0;i<8;i++){
        v[i]=(p!=NULL && ofs+i*2u+1u<0x4000u)?
             (unsigned)(p[ofs+i*2u]|((unsigned)p[ofs+i*2u+1u]<<8))&0x7FFFu:0u;
    }
    NitroPort_Log("[texpal] %08lx pltt %08lx fmt %u: %04x %04x %04x %04x %04x %04x %04x %04x",
                  (unsigned long)e->param,(unsigned long)e->palette,fmt,
                  v[0],v[1],v[2],v[3],v[4],v[5],v[6],v[7]);
}
static int convert_texture(TexEntry *e,unsigned width,unsigned height)
{
    uint32_t *lin,*out;
    if(tex_log_param()!=0u && e->param==tex_log_param())log_texture_palette(e);
    if(e->xbrz!=XBRZ_NONE){
        /* (filter3d xbrz) each texel 2x2 for now; the xBRZ later
         * (xbrz_work), once the texture has kept still for a second if
         * it was changed just before (an animation, a fade) */
        u64 now=svcGetSystemTick();
        size_t n=(size_t)width*height;
        out=scratch(&sTexTiled,&sTexTiledWords,n*4u);
        lin=scratch(&sTexLinear,&sTexLinearWords,n);
        if(!lin||!out)return 0;
        NitroPort_Gx3dDecodeTextureTiled(&sBanks,e->param,e->palette,out);
        NitroPort_Gx3dUntileRGBA8(out,width,height,lin);
        e->holes=any_holes(lin,n);
        NitroPort_Gx3dFilterTexelsTiled(lin,width,height,2u,out);
        if(e->packed)NitroPort_Gx3dPackRGBA5551(out,(uint16_t*)e->tex.data,n*4u);
        else memcpy(e->tex.data,out,n*16u);
        e->xbrzAfter=e->conversions && now-e->convertedAt<SYSCLOCK_ARM11 ? now+SYSCLOCK_ARM11 : now;
        e->convertedAt=now;
        e->xbrz=XBRZ_WAITING;
        e->conversions=++sConversionSeq;
        return 1;
    }
    if(e->packed){
        /* (decoded as RGBA8, then each texel's 16 bits: exact for these
         * formats; half what the GPU reads in each of a frame's passes) */
        out=scratch(&sTexTiled,&sTexTiledWords,(size_t)width*height);
        if(!out)return 0;
        NitroPort_Gx3dDecodeTextureTiled(&sBanks,e->param,e->palette,out);
        e->holes=any_holes(out,(size_t)width*height);
        NitroPort_Gx3dPackRGBA5551(out,(uint16_t*)e->tex.data,(size_t)width*height);
        return 1;
    }
    if(!e->filtered){
        if(linear_decode()){
            size_t n=(size_t)width*height;
            lin=scratch(&sTexLinear,&sTexLinearWords,n);
            if(!lin)return 0;
            NitroPort_Gx3dDecodeTexture(&sBanks,e->param,e->palette,lin);
            e->holes=any_holes(lin,n);
            NitroPort_Gx3dTileRGBA8(lin,width,height,(uint32_t*)e->tex.data);
            return 1;
        }
        NitroPort_Gx3dDecodeTextureTiled(&sBanks,e->param,e->palette,(uint32_t*)e->tex.data);
        e->holes=any_holes((const uint32_t*)e->tex.data,(size_t)width*height);
        return 1;
    }
    /* (the fast decoder gives tiles: back to rows, then filtered and
     * tiled in one pass) */
    out=scratch(&sTexTiled,&sTexTiledWords,(size_t)width*height);
    lin=scratch(&sTexLinear,&sTexLinearWords,(size_t)width*height);
    if(!lin||!out)return 0;
    NitroPort_Gx3dDecodeTextureTiled(&sBanks,e->param,e->palette,out);
    NitroPort_Gx3dUntileRGBA8(out,width,height,lin);
    e->holes=any_holes(lin,(size_t)width*height);
    NitroPort_Gx3dFilterTexelsTiled(lin,width,height,e->scale,(uint32_t*)e->tex.data);
    return 1;
}

/* filter3d xbrz: one texture's xBRZ at a time, a few rows at a time, up
 * to XBRZ_BUDGET of the 3D thread's time a scene (NitroPort_PicaDrawScene).
 * A 256x256 texture takes xBRZ a millisecond or two on a PC, so some tens
 * on the 3DS: too long to wait for in one frame. A new map's textures come
 * out over a second or so instead, each one as it's finished, the most
 * recently drawn first. */
#define XBRZ_BUDGET (SYSCLOCK_ARM11/500u)   /* 2 ms */


/* Whether the texture being worked on is still the one it was begun for
 * (not thrown out of the cache, converted again, or replaced). */

/* Begins the next waiting texture's xBRZ, its texels decoded again (the
 * same as when it was converted, by its hash). 0 if none is waiting. */

/* The finished xBRZ into the texture, in its format; see-through texels
 * coloured as an opaque one beside them (for xbrz smooth's filter: no dark
 * fringes). */

/* Up to XBRZ_BUDGET of xBRZ, 4 rows at a time. Where textures are
 * converted (the GPU done with the last frame): their memory is free to
 * write. Its time goes in the [perf] line's texture time. */

/* The converted texture for (param, palette), converting it if it's new or
 * its source bytes changed (hashed at most once a frame). Texture data is
 * read here, on the 3D thread, not at SWAP: the game updates textures in
 * V-blank, as on the DS, so this is close enough. NULL if there's no
 * memory for it. sBoundCut is set for it. */
#define TEX_INDEX_SLOTS 512u
static TexEntry *sTexIndex[TEX_INDEX_SLOTS];
static inline unsigned tex_index_slot(uint32_t param,uint32_t palette)
{
    uint32_t h=(param*0x9E3779B1u)^(palette*0x85EBCA77u);
    return (h>>16)&(TEX_INDEX_SLOTS-1u);
}
static C3D_Tex *get_texture(uint32_t param,uint32_t palette)
{
    if(sTexVram<0){
        const char *v=getenv("PORT_TEX_VRAM");
        if(v!=NULL)sTexVramWanted=atoi(v)!=0;
        sTexVram=sTexVramWanted;
        NitroPort_Log("[gx3d] the DS's textures in VRAM while there's room: %s (PORT_TEX_VRAM)",sTexVram?"yes":"no");
    }
    if(__atomic_load_n(&sTexVramWanted,__ATOMIC_RELAXED)!=sTexVram){
        /* (switched: every texture made again, the new way) */
        sTexVram=sTexVramWanted;
        NitroPort_PicaFlushTextures();
        sBoundTexKnown=0;
    }
    TexEntry *e=NULL,*free_slot=NULL;
    unsigned width=NitroPort_Gx3dTexWidth(param);
    unsigned height=NitroPort_Gx3dTexHeight(param);
    size_t bytes=(size_t)width*height*4u;
    uint32_t hash;
    int i;
    sBoundCut=0;
    sBoundHoles=1;
    {
        C3D_Tex *captured=capture_texture(param,palette,width,height);
        if(captured)return captured;
    }
    {
        /* (the entry through a small index first, checked against its own
         * fields, so a stale one only means a search: the 256 entries,
         * ~25 KB, searched for each batch's texture missed the data cache
         * for most of a field scene's ~1.6 ms texture pass, 2026-12-29) */
        TexEntry *x=sTexIndex[tex_index_slot(param,palette)];
        if(x && x->used && x->param==param && x->palette==palette)e=x;
    }
    if(!e){
        for(i=0;i<TEX_CACHE_ENTRIES;i++){
            TexEntry *c=&sTextures[i];
            if(c->used && c->param==param && c->palette==palette){e=c;break;}
            if(!c->used && !free_slot)free_slot=c;
        }
        if(e)sTexIndex[tex_index_slot(param,palette)]=e;
    }
    if(e && e->checkedFrame==sFrame){
        e->lastFrame=sFrame;
        sBoundCut=e->filtered?127:0;
        sBoundHoles=e->holes;
        return &e->tex;
    }
    {
        u64 h0=svcGetSystemTick();
        hash=NitroPort_Gx3dTextureHash(&sBanks,param,palette);
        sTexHashTicks+=svcGetSystemTick()-h0;
    }
    {
        /* (the [gpuprep] line's: textures hashed a scene, their texels'
         * bytes, and those whose texels were hashed already this scene
         * with another palette) */
        static const unsigned bpt[8]={0,8,2,4,8,2,8,16};
        static uint32_t seen[64],seenFrame;
        unsigned k,n=sTexHashSeenN;
        if(seenFrame!=sFrame){seenFrame=sFrame;n=0;}
        sTexHashN++;
        sTexHashBytes+=width*height*bpt[NitroPort_Gx3dTexFormat(param)]/8u;
        for(k=0;k<n && seen[k]!=param;k++){}
        if(k<n)sTexHashAgain++;
        else if(n<64u)seen[n++]=param;
        sTexHashSeenN=n;
    }
    /* (PORT_GPU_AB: the texture's hash each 120 frames of it, and every
     * time it changes — whether the game's VRAM texture changed and the
     * cache noticed, without re-converting it) */
    if(param==0x0c937050u){
        static uint32_t sGlowHash,sGlowFrames,sGlowLast;
        if(e && e->hash!=hash && sGlowLast!=hash){
            NitroPort_Log("[thash] glow texture changed: %08lx -> %08lx (frame %lu)",
                          (unsigned long)(e?e->hash:0u),(unsigned long)hash,(unsigned long)sFrame);
            sGlowLast=hash;
        }
        if(++sGlowFrames>=120u){
            const unsigned char *t=sBanks.texture[1],*p=sBanks.palette[0];
            sGlowFrames=0;
            if(hash!=sGlowHash){
                NitroPort_Log("[thash] glow hash %08lx (was %08lx) frame %08lx pal %08lx",
                              (unsigned long)hash,(unsigned long)sGlowHash,(unsigned long)sFrame,
                              (unsigned long)(uintptr_t)p);
                sGlowHash=hash;
            }
            /* (the raw bytes the hash covers: the first 8 texture bytes and
             * the first 8 palette words the banks point to) */
            NitroPort_Log("[gt] tex %02x%02x%02x%02x%02x%02x%02x%02x pal %04x%04x%04x%04x%04x%04x%04x%04x "
                          "t%08lx p%08lx vramcnt %02x%02x%02x%02x%02x%02x%02x",
                          t?t[0x18280]:0,t?t[0x18281]:0,t?t[0x18282]:0,t?t[0x18283]:0,
                          t?t[0x18284]:0,t?t[0x18285]:0,t?t[0x18286]:0,t?t[0x18287]:0,
                          p?(unsigned)(p[0x3D0]|(p[0x3D1]<<8)):0,p?(unsigned)(p[0x3D2]|(p[0x3D3]<<8)):0,
                          p?(unsigned)(p[0x3D4]|(p[0x3D5]<<8)):0,p?(unsigned)(p[0x3D6]|(p[0x3D7]<<8)):0,
                          p?(unsigned)(p[0x3D8]|(p[0x3D9]<<8)):0,p?(unsigned)(p[0x3DA]|(p[0x3DB]<<8)):0,
                          p?(unsigned)(p[0x3DC]|(p[0x3DD]<<8)):0,p?(unsigned)(p[0x3DE]|(p[0x3DF]<<8)):0,
                          (unsigned long)(uintptr_t)t,(unsigned long)(uintptr_t)p,
                          NitroPort_IoReg[0x240],NitroPort_IoReg[0x241],NitroPort_IoReg[0x242],
                          NitroPort_IoReg[0x243],NitroPort_IoReg[0x244],NitroPort_IoReg[0x245],
                          NitroPort_IoReg[0x246]);
        }
    }
    if(e && e->hash==hash){
        e->checkedFrame=e->lastFrame=sFrame;
        sBoundCut=e->filtered?127:0;
        sBoundHoles=e->holes;
        return &e->tex;
    }
    sBoundTexKnown=0;   /* (a texture made again, maybe the bound one's entry) */
    /* (changed: made again where it is; drawn since the GPU last caught
     * up, this frame's draws included, while it has a frame) */
    if(e && !e->vram && sFlightFrame!=sSafeFrame && (int32_t)(e->lastFrame-sSafeFrame)>0)settle();
    if(!e){
        /* 2x2 texels a texel when sharp, if it fits (the PICA's 1024 and
         * the cache), else as it is; 16 bits a texel where that's exact */
        unsigned scale=(sTexMode>=2 && width*2u<=1024u && height*2u<=1024u)?2u:1u;
        int packed=(sTexMode==0 || sTexMode>=3) && NitroPort_Gx3dTexIs5551(param);
        if(packed)bytes/=2u;
        if(scale==2u){
            while(sTextureBytes+bytes*4u>TEX_CACHE_BYTES && evict_one()){}
            if(sTextureBytes+bytes*4u>TEX_CACHE_BYTES)scale=1u;
        }
        while(sTextureBytes+bytes*scale*scale>TEX_CACHE_BYTES && evict_one()){}
        if(!free_slot || free_slot->used){
            free_slot=NULL;
            for(i=0;i<TEX_CACHE_ENTRIES;i++)if(!sTextures[i].used){free_slot=&sTextures[i];break;}
        }
        if(!free_slot){
            free_slot=evict_one();
            if(!free_slot)return NULL;
        }
        e=free_slot;
        memset(e,0,sizeof(*e));
        /* (no linear memory for it: as it is, then older ones let go
         * until it fits; with little memory the cache's 8 MB aren't
         * there, issue #188) */
        if(sTexVram && scale==1u && sTexMode<3 && !sTexStaging)sTexStaging=linearAlloc(TEX_STAGING_BYTES);
        /* (not before the screens' buffers are made: with the 3D's ring at
         * twice the width the VRAM left is theirs, 2026-12-09) */
        if(sTexVram && scale==1u && sTexMode<3 && sPresentReady>0 && tex_vram_room(bytes) &&
           vramSpaceFree()>=bytes+TEX_VRAM_RESERVE &&
           C3D_TexInitVRAM(&e->tex,(u16)width,(u16)height,packed?GPU_RGBA5551:GPU_RGBA8)){
            e->vram=1;
            sTexVramMade++;
            sTexVramBytes+=(u32)bytes;
        }
        else for(;;){
            if(C3D_TexInit(&e->tex,(u16)(width*scale),(u16)(height*scale),packed?GPU_RGBA5551:GPU_RGBA8))break;
            if(scale==2u && C3D_TexInit(&e->tex,(u16)width,(u16)height,packed?GPU_RGBA5551:GPU_RGBA8)){
                scale=1u;
                break;
            }
            if(!evict_one())return NULL;
        }
        e->scale=scale;
        e->packed=packed;
        e->filtered=sTexMode==1 || sTexMode==2 || sTexMode==4;
        e->xbrz=sTexMode>=3 && scale==2u ? XBRZ_WAITING : XBRZ_NONE;
        if(e->filtered)C3D_TexSetFilter(&e->tex,GPU_LINEAR,GPU_LINEAR);
        else C3D_TexSetFilter(&e->tex,GPU_NEAREST,GPU_NEAREST);
        C3D_TexSetWrap(&e->tex,wrap_mode(param,16,18),wrap_mode(param,17,19));
        e->used=1;
        e->param=param;
        e->palette=palette;
        e->bytes=bytes*scale*scale;
        sTextureBytes+=e->bytes;
        sTexIndex[tex_index_slot(param,palette)]=e;
    }
    if(e->vram && !tex_vram_room(e->bytes)){
        /* (made again, and no room left in the staging area this frame:
         * into FCRAM after all) */
        free_texture(e);
        sBoundTexKnown=0;
        return get_texture(param,palette);
    }
    {
        u64 start=svcGetSystemTick();
        void *vramData=e->tex.data;
        if(e->vram)e->tex.data=tex_staging_base()+sTexStagingAt;
        if(!convert_texture(e,width,height)){
            e->tex.data=vramData;
            free_texture(e);
            return NULL;
        }
        if(e->vram){
            u8 *from=tex_staging_base()+sTexStagingAt;
            sTexStagingAt+=(e->bytes+127u)&~(size_t)127u;
            e->tex.data=vramData;
            pica_flush(from,(u32)e->bytes);
            tex_copy_in(from,vramData,(u32)e->bytes);
        }
        else C3D_TexFlush(&e->tex);
        sTexTicks+=svcGetSystemTick()-start;
        sTexTexels+=(u64)width*height;
        sTexConverted++;
    }
    e->hash=hash;
    e->checkedFrame=e->lastFrame=sFrame;
    sBoundCut=e->filtered?127:0;
    sBoundHoles=e->holes;
    if(sTexLog){
        const uint32_t *t=e->vram?NULL:(const uint32_t*)e->tex.data;
        unsigned tw=(unsigned)width*e->scale,th=(unsigned)height*e->scale;
        NitroPort_Log("[tex] %08lx pltt %08lx %ux%u (scale %u, %s, fmt %lu): holes %d, first %08lx %08lx %08lx %08lx "
                      "%08lx %08lx %08lx %08lx",
                      (unsigned long)param,(unsigned long)palette,tw,th,e->scale,
                      e->packed?"RGBA5551":(e->filtered?"RGBA8 filtered":"RGBA8"),
                      (unsigned long)((param>>26)&7u),e->holes,
                      (unsigned long)(t&&e->tex.data?t[0]:0u),(unsigned long)(t&&e->tex.data?t[1]:0u),
                      (unsigned long)(t&&e->tex.data?t[2]:0u),(unsigned long)(t&&e->tex.data?t[3]:0u),
                      (unsigned long)(t&&e->tex.data?t[4]:0u),(unsigned long)(t&&e->tex.data?t[5]:0u),
                      (unsigned long)(t&&e->tex.data?t[6]:0u),(unsigned long)(t&&e->tex.data?t[7]:0u));
    }
    return &e->tex;
}

/* The land's trees' shadows' outlines (NITRO_GX3D_TAG_SHADE batches: a
 * tree's own layers laid on the ground with their texture coordinates):
 * for each tree texture, a copy of its texels' alpha blurred and cut at
 * its middle (NitroPort_ShadowTreeMask: the leaves' clusters and tiers
 * kept, their pixel steps and thin tips rounded off, the edge soft),
 * white, the same size and wrap, sampled smoothly. Made once, again only
 * if the texture's bytes change; MASK_ENTRIES of them, the least recently
 * drawn let go. NULL if there's no memory for one. */


/* Polygon modes (attribute bits 4-5) on the colour combiner. */
static void polygon_combiner(C3D_TexEnv *env,uint32_t attr,int textured,GPU_TEVSRC tex)
{
    unsigned mode=(attr>>4)&3u;
    C3D_TexEnvInit(env);
    if(!textured){
        C3D_TexEnvSrc(env,C3D_Both,GPU_PRIMARY_COLOR,0,0);
        C3D_TexEnvFunc(env,C3D_Both,GPU_REPLACE);
    }else if(mode==1){
        /* Decal: RGB = mix(vertex, texture, texture alpha); alpha from
         * the vertex (the polygon). */
        C3D_TexEnvSrc(env,C3D_RGB,tex,GPU_PRIMARY_COLOR,tex);
        C3D_TexEnvOpRgb(env,GPU_TEVOP_RGB_SRC_COLOR,GPU_TEVOP_RGB_SRC_COLOR,
                        GPU_TEVOP_RGB_SRC_ALPHA);
        C3D_TexEnvFunc(env,C3D_RGB,GPU_INTERPOLATE);
        C3D_TexEnvSrc(env,C3D_Alpha,GPU_PRIMARY_COLOR,0,0);
        C3D_TexEnvFunc(env,C3D_Alpha,GPU_REPLACE);
    }else{
        /* Modulation; also toon/highlight and shadow polygons until their
         * PR, as in the PC reference. */
        C3D_TexEnvSrc(env,C3D_Both,tex,GPU_PRIMARY_COLOR,0);
        C3D_TexEnvFunc(env,C3D_Both,GPU_MODULATE);
    }
}
static void set_combiner(uint32_t attr,int textured)
{
    polygon_combiner(C3D_GetTexEnv(0),attr,textured,GPU_TEXTURE0);
}
/* A tree's layers lit by the sun (NITRO_GX3D_TAG_CANOPY batches: the game
 * sends them with a tint a vertex, darker on the side the light leaves,
 * brighter on the one it comes to): the tints are half what the colour is
 * times, so one over 1 can be told; drawn at twice their colour. After
 * the batch's combiner is set. */
static void canopy_scale(const NitroGx3dBatch *batch)
{
    (void)batch;
}

/* DS 5-bit colour to 8 bits. */
static u32 widen5(u32 v)
{
    return (v<<3)|(v>>2);
}

/* The scene's depths spread over 0..1 (sDepthA, sDepthK). A vertex's d is
 * -z (W-buffer scenes) or -z / w (Z-buffer ones); the new z keeps that
 * form. W-buffer scenes keep d' <= w (the GPU clips z at -w): d is w /
 * 4096 there, so a scale up to 4096 keeps it.
 *
 * Z-buffer scenes start at DEPTH_NEAR (d' of the nearest vertices) rather
 * than 0. At 0 the nearest vertices were on the GPU's near plane (z = 0),
 * and z' = k z + lo k w came out a rounding either side of it: a polygon
 * all at the nearest depth, its corners at the one depth (a sprite, at the
 * bottom of the field at the DS's pixel size the nearest thing in the
 * scene), was a hair in front of the plane, and clipped away whole. A
 * hiker on Route 207 at the screen's bottom edge was seen only as the
 * player stepped, the depths changing (videos and logs of 2026-11-06; the
 * PC, whose simulation has no near plane, drew him; his corners there came
 * to z' +0.0005, w 562). Now z' = -(DEPTH_NEAR + (d - lo) k) w: for the
 * nearest, d - lo is 0 exactly (lo is their own d), so z' is -DEPTH_NEAR w,
 * and the order of everything is as before. */
#define DEPTH_NEAR (1.0f/1024.0f)
/* (sFogCap) The farthest d of the triangles (in threes) within the DS's
 * rows, |y| <= b w: their vertices there, and where their edges cross
 * those rows' top and bottom (clip space is linear along an edge). -1 for
 * none. */
/* Each vertex's depth (normalize_depth's first pass: -z / w, or -z in a
 * W-buffer scene; w above 0), worked out once for its three passes: their
 * divisions were most of the depths' time (Amity Square's lake, 4 ms a
 * scene for 6,300 vertices, 2026-11-09). */
static float sVertexDepth[NITRO_GX3D_PICA_MAX_VERTICES];
/* (one triangle's part: its corners p[], their depths d[]) */
static float ds_rows_farthest_tri(const NitroGx3dGpuVertex *const *p3,const float *d3,int wbuffer,float b,float farthest)
{
    int i,side;
    /* Nothing of a triangle is farther than its farthest corner (w
     * above 0 at all three: d along an edge goes from one corner's to
     * the other's, -z / w of two straight lines' with w not 0 between,
     * or -z itself): one with none farther than the farthest found so
     * far can't change it, its edges not worked out. The same answer;
     * the edges' crossings were most of the depths' time (Amity
     * Square's lake, 2 ms a scene, 2026-11-09), and after a few
     * triangles almost none is farther. */
    if(p3[0]->position[3]>0.0f && p3[1]->position[3]>0.0f && p3[2]->position[3]>0.0f &&
       d3[0]<=farthest && d3[1]<=farthest && d3[2]<=farthest)
        return farthest;
    for(i=0;i<3;i++){
        const float *p=p3[i]->position,*q=p3[(i+1)%3]->position;
        if(p[3]>0.0f && p[1]<=b*p[3] && p[1]>=-b*p[3]){
            float d=d3[i];
            if(d>farthest)farthest=d;
        }
        for(side=-1;side<=1;side+=2){
            /* where y - side b w changes sign along p..q */
            float fp=p[1]-side*b*p[3],fq=q[1]-side*b*q[3],u,z,w;
            if((fp<0.0f)==(fq<0.0f) || fp==fq)continue;
            u=fp/(fp-fq);
            z=p[2]+u*(q[2]-p[2]);
            w=p[3]+u*(q[3]-p[3]);
            if(w<=0.0f)continue;
            {
                float d=wbuffer? -z : -z/w;
                if(d>farthest)farthest=d;
            }
        }
    }
    return farthest;
}
/* (the GPU path's triangles too, an Old 3DS: indices into v and depth,
 * gpu_path_prepare's; set before normalize_depth, NULL otherwise. Without
 * them the farthest came from the CPU path's few triangles left, changing
 * from scene to scene: the fog of a cliff and a sign at the screen's top
 * went lighter and darker each scene, 2026-12-11) */
static const u16 *sRowsIdx;
static u32 sRowsIdxN;
static float ds_rows_farthest(const NitroGx3dGpuVertex *v,const float *depth,size_t count,int wbuffer,float b)
{
    float farthest=-1.0f;
    size_t t;
    for(t=0;t+2<count;t+=3){
        const NitroGx3dGpuVertex *p3[3]={&v[t],&v[t+1],&v[t+2]};
        farthest=ds_rows_farthest_tri(p3,&depth[t],wbuffer,b,farthest);
    }
    if(sRowsIdx){
        for(t=0;t+2<sRowsIdxN;t+=3){
            const NitroGx3dGpuVertex *p3[3]={&v[sRowsIdx[t]],&v[sRowsIdx[t+1]],&v[sRowsIdx[t+2]]};
            float d3[3]={depth[sRowsIdx[t]],depth[sRowsIdx[t+1]],depth[sRowsIdx[t+2]]};
            farthest=ds_rows_farthest_tri(p3,d3,wbuffer,b,farthest);
        }
    }
    return farthest;
}

/* The prepared scene's fog on (DISP3DCNT bit 7, not bit 6's alpha only:
 * setup_fog's sFogOn, from the same registers, scene_registers). */
static u32 sDisp3d;
static int scene_fogged(void)
{
    return (sDisp3d&0x80u) && !(sDisp3d&0x40u);
}

/* known: sVertexDepth already has the vertices' depths
 * (NitroPort_Gx3dBuildBatchesDepths), else worked out here from their
 * positions. */
typedef struct DepthOut { float a,k,cap; int capOn; } DepthOut;
/* (extra: vertices after count, the GPU path's: spread as the rest, not
 * triangles in threes for ds_rows_farthest) */
static void normalize_depth_into(NitroGx3dGpuVertex *v,size_t count,size_t extra,uint32_t swap,uint32_t screenHeight,
                                 int known,int exact,float *depth,u32 disp3d,const float *range,DepthOut *o)
{
    int wbuffer=(swap&2u)!=0;
    float lo=1.0f,hi=0.0f,k;
    size_t i,all;
    if(count>NITRO_GX3D_PICA_MAX_VERTICES)count=NITRO_GX3D_PICA_MAX_VERTICES;
    if(extra>NITRO_GX3D_PICA_MAX_VERTICES-count)extra=NITRO_GX3D_PICA_MAX_VERTICES-count;
    all=count+extra;
    if(known && range){
        /* (the pieces' ranges: the same minimum and maximum) */
        if(range[0]<lo)lo=range[0];
        if(range[1]>hi)hi=range[1];
    }else if(known){
        for(i=0;i<all;i++){
            float d=depth[i];
            if(d<lo)lo=d;
            if(d>hi)hi=d;
        }
    }else{
        for(i=0;i<count;i++){
            float w=v[i].position[3];
            float d=wbuffer? -v[i].position[2] : (w>0.0f? -v[i].position[2]/w : 0.0f);
            depth[i]=d;
            if(d<lo)lo=d;
            if(d>hi)hi=d;
        }
    }
    o->capOn=0;
    /* (only for the fog: without it the cap isn't used, setup_fog) */
    if(screenHeight>192u && count && (disp3d&0x80u) && !(disp3d&0x40u)){
        u64 tr=svcGetSystemTick();
        float cap=ds_rows_farthest(v,depth,count,wbuffer,192.0f/(float)screenHeight);
        sRowsTicks+=svcGetSystemTick()-tr;
        if(cap>=0.0f && cap<hi){
            o->cap=cap;
            o->capOn=1;
            if(sFogCapScenes++%1800u==0u)
                NitroPort_Log("[compose] the taller view's fog held at the DS's top row's (depth %.3f of %.3f; %u scenes so far)",
                              cap,hi,sFogCapScenes);
        }
    }
    if(!all || hi<=lo){o->a=0.0f;o->k=1.0f;return;}
    k=1.0f/(hi-lo);
    if(wbuffer && k>4096.0f)k=4096.0f;
    /* Not past 1 (rounding): a hair's margin at the far end. */
    k*=0.999f;
    if(wbuffer){
        if(exact){
            /* The exact-iz z the vertex build left (z = -w (iz - 1/2) 2^-24,
             * iz the CPU's per-pixel affine): z/w is affine in screen space,
             * which the PICA's linear interpolation reproduces exactly, so
             * the ordering matches the CPU's cell for cell whatever the
             * triangles' size (the range-spread mapping below isn't affine
             * in screen space: the PICA's interpolation of it drifts on big
             * triangles, the title's close-up chest, 2026-11-25). The depth
             * map (+1, +1) stores 2^24 - iz, the DS's own cells; the map's
             * +1 offset is folded into z/w by the caller's depth map. */
            o->a=0.0f;o->k=1.0f;
            return;
        }
        /* The DS's W-buffer keeps the W: the depth is the perspective-correct
         * W itself (the CPU rasterizer's depth = W in 20.12; the LESS test
         * makes the smaller W nearer, the larger W farther). The PICA's
         * depth gets W normalized over the scene's range, affine in w:
         * z = -(d - lo) k. The hardware interpolates z / w in screen space
         * and multiplies by the pixel's w; z affine in w makes that exactly
         * (d_pixel - lo) k, the CPU's own ordering. (Mapping 1/d instead
         * put the depth the other way up: the title's glow, W up to 31
         * against the background's 4, drew over everything, 2026-11-14.) */
        o->a=lo;o->k=k;
        /* Spread every W-buffered scene over its own depth range -- fogged or
         * not -- instead of trusting whatever z/w the vertex build left behind.
         *
         * That leftover ("exact iz": z = -w*(iz-1/2)*2^-24 against
         * C3D_DepthMap(true,+1,+1)) encodes stored depth as roughly -(iz-1/2),
         * so it separates fragments only as well as iz itself does. iz comes
         * from inv_w measured against CLIP-space W -- about twenty thousand for
         * an establishing shot -- which lands it in single digits there and
         * packs an entire screen into a couple of dozen levels just under the
         * viewport clamp: ab-depth.bin showed 21 distinct values inside
         * ffffffd6..fffffffe while ab-scene.txt carried 37464 real cells for
         * those very triangles, so later translucent layers painted straight
         * over earlier ones and Kyurem washed out pale blue-white instead of
         * staying navy.
         *
         * This mapping is affine in W itself, which keeps nearest-first order
         * exactly: larger W sorts farther under GPU_LESS just as on the DS and
         * in the CPU rasterizer's reference picture, and every fragment gets a
         * share of the full range proportional to how much distance separates
         * it from its neighbours -- no dependence on iz surviving intact.
         */
        for(i=0;i<all;i++){
            float w=v[i].position[3],d=depth[i];
            if(!(w>0.0f)){v[i].position[2]=0.0f;continue;}
            if(!(d>lo&&d<=hi)){
                v[i].position[2]=-(hi-lo)*k*w;
                continue;
            }
            v[i].position[2]=-w*(d-lo)*k;
        }
        return;
    }
    /* (and DEPTH_NEAR at the near end: d' = DEPTH_NEAR + (d - lo) k) */
    k*=1.0f-DEPTH_NEAR;
    o->a=lo-DEPTH_NEAR/k;o->k=k;
    for(i=0;i<all;i++){
        float w=v[i].position[3];
        if(w>0.0f){
            /* z = -d w  ->  -(DEPTH_NEAR + (d - lo) k) w, d as above */
            float d=depth[i];
            v[i].position[2]=-(DEPTH_NEAR+(d-lo)*k)*w;
        }else{
            v[i].position[2]=k*v[i].position[2]+o->a*k*w;
        }
    }
}
/* (the 3D's thread: the scene's depths spread, into the globals the draw uses) */
static void normalize_depth(NitroGx3dGpuVertex *v,size_t count,size_t extra,uint32_t swap,uint32_t screenHeight,
                            int known,int exact)
{
    DepthOut o;
    float range[2]={sBuildLo,sBuildHi};
    o.a=sDepthA;o.k=sDepthK;o.cap=sFogCap;o.capOn=sFogCapOn;
    normalize_depth_into(v,count,extra,swap,screenHeight,known,exact,sVertexDepth,sDisp3d,sBuildRangeOk?range:NULL,&o);
    sBuildRangeOk=0;
    sDepthA=o.a;sDepthK=o.k;sFogCap=o.cap;sFogCapOn=o.capOn;
}

/* The prepared scene's 3D registers (NitroGx3dScene.disp3dcnt, regs3d: as
 * the game had them at its SWAP_BUFFERS). Read live, a scene drawn a few
 * V-blanks after the game made it had the clear colour, the fog and the
 * outlines' colours of the game's scene since. */
static u32 sDisp3d;
static uint8_t sRegs3d[NITRO_GX3D_REGS_SIZE];
static void scene_registers(const NitroGx3dScene *scene)
{
    sDisp3d=scene->disp3dcnt;
    memcpy(sRegs3d,scene->regs3d,sizeof(sRegs3d));
}
/* A register of the prepared scene's: DISP3DCNT (0x60), or 0x320-0x3BF. */
static u32 io32(unsigned offset)
{
    const uint8_t *r;
    if(offset==0x60)return sDisp3d;
    if(offset<NITRO_GX3D_REGS_AT||offset+4u>NITRO_GX3D_REGS_AT+NITRO_GX3D_REGS_SIZE)return 0;   /* (none other) */
    r=&sRegs3d[offset-NITRO_GX3D_REGS_AT];
    return (u32)r[0]|((u32)r[1]<<8)|((u32)r[2]<<16)|((u32)r[3]<<24);
}
static void scene_edge_setup(NitroGx3dEdgeSetup *edges)
{
    NitroPort_Gx3dEdgeSetupFrom(edges,sDisp3d,sRegs3d);
}

/* The DS's fog density (0-128) at a 24-bit depth: FOG_OFFSET, the shift
 * (DISP3DCNT bits 8-11) and the 32 entries of FOG_TABLE, interpolated
 * (as melonDS works it out). */
static unsigned fog_density(u32 depth,u32 offset,unsigned shift,const uint8_t table[34])
{
    u32 id,frac,z;
    unsigned density;
    if(depth<offset){id=0;frac=0;}
    else{
        z=((depth-offset)>>2)<<shift;
        id=z>>17;
        if(id>=32){id=32;frac=0;}
        else frac=z&0x1FFFFu;
    }
    density=(unsigned)(((u32)table[id]*(0x20000u-frac)+(u32)table[id+1]*frac)>>17);
    return density>=127u?128u:density;
}

/* The fog for the prepared scene, from the registers as they are now. */
static void setup_fog(void)
{
    u32 disp=io32(0x60),color=io32(0x358),clear=io32(0x350);
    u32 offset=(io32(0x35C)&0x7FFFu)*0x200u;
    unsigned shift=(disp>>8)&15u,i;
    uint8_t table[34];
    float data[256],f[129];
    /* DISP3DCNT bit 7: fog. Bit 6: alpha only, which the PICA's fog can't
     * do (it fogs the colour): left out. */
    sFogOn=(disp&0x80u) && !(disp&0x40u);
    if(!sFogOn)return;
    table[0]=sRegs3d[0x360-NITRO_GX3D_REGS_AT]&127u;
    for(i=0;i<32;i++)table[i+1]=sRegs3d[0x360-NITRO_GX3D_REGS_AT+i]&127u;
    table[33]=table[32];
    for(i=0;i<=128;i++){
        float d=sDepthA+((float)i/128.0f)/sDepthK;
        u32 depth;
        if(sFogCapOn && d>sFogCap)d=sFogCap;   /* (no thicker than the DS's top row's) */
        depth=d<=0.0f?0u:d>=1.0f?0xFFFFFFu:(u32)(d*16777215.0f);
        /* The PICA's table: 1 keeps the colour, 0 is all fog. */
        f[i]=1.0f-(float)fog_density(depth,offset,shift,table)/128.0f;
    }
    for(i=0;i<128;i++){data[i]=f[i];data[128+i]=f[i+1]-f[i];}
    FogLut_FromArray(&sFogLut,data);
    sFogColor=widen5(color&31u)|(widen5((color>>5)&31u)<<8)|(widen5((color>>10)&31u)<<16);
    /* CLEAR_COLOR bit 15: the rear plane is fogged too, at CLEAR_DEPTH. */
    sFogRear=(clear>>15)&1u;
    sFogDensityRear=(uint8_t)fog_density((io32(0x354)&0x7FFFu)*0x200u+0x1FFu,offset,shift,table);
    if(sFogCapOn){
        u32 cap=sFogCap<=0.0f?0u:sFogCap>=1.0f?0xFFFFFFu:(u32)(sFogCap*16777215.0f);
        unsigned d=fog_density(cap,offset,shift,table);
        if(d<sFogDensityRear)sFogDensityRear=(uint8_t)d;
    }
}

/* The fog mode as last set here; -1 when not known (something else may
 * have set it since). Each change costs a few words of command list, and
 * binding the table costs 130 more: citro3d sends the whole table again
 * on the next fogged draw. Per batch, a fogged scene sent the table for
 * every batch, in each of the five draws of its polygons with the fog
 * (2026-10-15, the opening's forest). Now the table and colour go in once
 * per scene's draw and the mode only when it changes. */
static int sFogMode=-1;

static void fog_mode(int on)
{
    if(on==sFogMode)return;
    C3D_FogGasMode(on?GPU_FOG:GPU_NO_FOG,GPU_PLAIN_DENSITY,false);
    sFogMode=on;
}

/* At the start of a scene's draw: its fog table and colour, fog off. */
static void fog_begin(void)
{
    sFogMode=-1;
    if(sFogOn){
        C3D_FogColor(sFogColor);
        C3D_FogLutBind(&sFogLut);
    }
    fog_mode(0);
}

/* Fog on for a batch's polygons (attribute bit 15) or off. */
static void batch_fog(uint32_t attr)
{
    fog_mode(sFogOn && (attr&(1u<<15)));
}

/* The rear plane's colour with the fog on it, if it's fogged. */
static uint16_t fog_rear(uint16_t color)
{
    unsigned d=sFogDensityRear,k;
    uint16_t out=0;
    if(!sFogOn||!sFogRear||!d)return color;
    for(k=0;k<3;k++){
        unsigned c=(color>>(k*5))&31u;
        unsigned fc=((sFogColor>>(k*8))&255u)>>3;
        out|=(uint16_t)(((fc*d+c*(128u-d))>>7)<<(k*5));
    }
    return out;
}

/* Returns number of GPU vertices on success, -1 if frame submission or
 * transfer failed. 3DS image publication is after GPU/PPF completion only. */
/* Where the 3D thread's time goes, for the [perf] line: building the
 * draws (CPU), waiting for the GPU and the copy, converting the image. */
static volatile u64 sBuildTicks,sWaitTicks,sPublishTicks;
void NitroPort_PicaTimes(u64 *build,u64 *wait,u64 *publish)
{
    *build=sBuildTicks;*wait=sWaitTicks;*publish=sPublishTicks;
}
void NitroPort_PicaTextureStats(u32 *converted,u64 *texels,u64 *ticks)
{
    *converted=sTexConverted;*texels=sTexTexels;*ticks=sTexTicks;
}
/* ------------------------------------------------- edge marking on the GPU
 * The DS's outlines (port_gx3d_edge.c has the rule and the CPU's version)
 * drawn by the GPU into the 3D's image, after its polygons: an opaque
 * pixel (polygon ID 0-63 in the stencil) is outlined when a neighbour
 * (left, right, above, below; the first that qualifies) has another ID and
 * is farther away; a neighbour without an opaque polygon counts as the
 * rear plane's ID at its own depth, one off the picture as the rear plane.
 * The PICA's combiners can't compare, but a saturating subtraction made 4
 * x 8 x 8 times bigger is 1 for any difference of a 255th and 0 for none:
 * exact greater-than flags on bytes. So, a scene (each eye):
 *  - the depth/stencil buffer and the colour copied into textures, the
 *    rows below the picture (a 256 x 256 texture's last 64) the rear
 *    plane's (sEdDid, sEdCol);
 *  - the effective IDs: 64 and up (no opaque polygon) the rear plane's
 *    (sEdEff);
 *  - for each direction: neighbour above here (sEdGt), here above
 *    neighbour (sEdLt), then the outline (another ID, and farther by the
 *    depth's top 16 bits), with the neighbour's colour, into sEdBehind (the
 *    first direction a pixel's outlined by stays);
 *  - for each group of 8 IDs in the scene: its edge colour where the
 *    stencil has those IDs and sEdBehind an outline; with anti-aliasing
 *    17/32 of it over the neighbour's colour, as the DS.
 * The copies are the target's memory, which has the picture's first row
 * first: a texel row t (v = t/256) is the picture's row 255 - t, so the
 * row below is 1/256 lower in v. PORT_GPU_EDGE=0, debug builds: the CPU's
 * outlines (the depth/stencil buffer read back). */
/* (off by default: on a 3DS the passes cost ~3.4 ms of the GPU a scene
 * in the field, where most of the picture has outlines to look for, and
 * with the GPU's compose the GPU had more than a frame's work: 23 frames a
 * second on the screen against 39, 2026-11-27. PORT_GPU_EDGE=1 or the
 * "gpuedge 1" command turns them on.) */
static int sGpuEdges=0,sGpuEdgesReady,sEdgeTest;
static C3D_Tex sEdDid,sEdEff,sEdCol,sEdGt,sEdLt,sEdBehind;
static C3D_RenderTarget *sEdEffT,*sEdGtT,*sEdLtT,*sEdBehindT;
static NitroGx3dGpuVertex *sEdQuad,*sEdQuadScene;
/* (sUnifTcShift: declared before draw_arrays) */
u32 NitroPort_PicaGpuEdgeScenes;
/* (the [present] line: the passes' regions, their pixels in all; scenes
 * with nothing to outline) */
u64 NitroPort_PicaGpuEdgeArea;
u32 NitroPort_PicaGpuEdgeNone;

#define ED_COPY_BYTES (GX3D_W*GX3D_H*4u)
#define ED_TEX_BYTES (256u*256u*4u)

/* (PORT_EDGE_LINEAR=1, debug builds: the passes' textures in linear memory,
 * so the network console can hand them over: GET /edgetex.raw) */
static int sEdgeLinear;

static int edge_texture(C3D_Tex *t)
{
    if((sEdgeLinear || !C3D_TexInitVRAM(t,256,256,GPU_RGBA8)) && !C3D_TexInit(t,256,256,GPU_RGBA8))return 0;
    C3D_TexSetFilter(t,GPU_NEAREST,GPU_NEAREST);
    C3D_TexSetWrap(t,GPU_CLAMP_TO_BORDER,GPU_CLAMP_TO_BORDER);
    return 1;
}

static void edge_quad(NitroGx3dGpuVertex *q,float x0,float y0,float x1,float y1,float u0,float u1,float v0,float v1,
                      float z)
{
    /* (x0, y0 at u0, v0; x1, y1 at u1, v1) */
    static const float corner[6][2]={{0,0},{0,1},{1,1},{0,0},{1,1},{1,0}};
    int i;
    for(i=0;i<6;i++){
        NitroGx3dGpuVertex *v=&q[i];
        v->position[0]=x0+(x1-x0)*corner[i][0];
        v->position[1]=y0+(y1-y0)*corner[i][1];
        v->position[2]=z;
        v->position[3]=1.0f;
        v->color[0]=v->color[1]=v->color[2]=v->color[3]=255;
        v->uv[0]=u0+(u1-u0)*corner[i][0];
        v->uv[1]=v0+(v1-v0)*corner[i][1];
    }
}

/* (the network console) The passes' six textures (Did Eff Col Gt Lt
 * Behind, 256 x 256 RGBA8, tiled), as they are now. */
int NitroPort_PicaEdgeTextures(const void *tex[6])
{
    C3D_Tex *t[6]={&sEdDid,&sEdEff,&sEdCol,&sEdGt,&sEdLt,&sEdBehind};
    int i;
    if(sGpuEdgesReady<=0)return 0;
    for(i=0;i<6;i++){
        /* (VRAM is the CPU's to read too, uncached; linear memory is
         * cached) */
        if(sEdgeLinear)pica_invalidate(t[i]->data,256*256*4);
        tex[i]=t[i]->data;
    }
    return 1;
}

void NitroPort_PicaSetGpuEdges(int on)
{
    __atomic_store_n(&sGpuEdges,on!=0,__ATOMIC_RELAXED);
}

static int gpu_edges_init(void)
{
    const char *v=getenv("PORT_GPU_EDGE");
    if(sGpuEdgesReady)return sGpuEdgesReady>0;
    sGpuEdgesReady=-1;
    {
        const char *t=getenv("PORT_EDGE_TEST");
        sEdgeTest=t!=NULL && atoi(t)!=0;
        t=getenv("PORT_EDGE_LINEAR");
        sEdgeLinear=t!=NULL && atoi(t)!=0;
    }
    if(v==NULL || atoi(v)==0){
        NitroPort_Log("[gx3d] the outlines drawn by the CPU (PORT_GPU_EDGE=1: by the GPU)");
        return 0;
    }
    sGpuEdges=1;
    sUnifTcShift=shaderInstanceGetUniformLocation(sProgram.vertexShader,"tcshift");
    sEdQuad=linearAlloc(66*sizeof(NitroGx3dGpuVertex));
    if(sUnifTcShift<0 || !sEdQuad || !edge_texture(&sEdDid) || !edge_texture(&sEdEff) || !edge_texture(&sEdCol) ||
       !edge_texture(&sEdGt) || !edge_texture(&sEdLt) || !edge_texture(&sEdBehind)){
        NitroPort_Log("[gx3d] no room for the GPU's outlines: the CPU draws them");
        sGpuEdges=0;
        return 0;
    }
    sEdEffT=C3D_RenderTargetCreateFromTex(&sEdEff,GPU_TEXFACE_2D,0,-1);
    sEdGtT=C3D_RenderTargetCreateFromTex(&sEdGt,GPU_TEXFACE_2D,0,-1);
    sEdLtT=C3D_RenderTargetCreateFromTex(&sEdLt,GPU_TEXFACE_2D,0,-1);
    /* (off them: no flags, no outline) */
    sEdGt.border=sEdLt.border=0;
    sEdBehindT=C3D_RenderTargetCreateFromTex(&sEdBehind,GPU_TEXFACE_2D,0,-1);
    if(!sEdEffT || !sEdGtT || !sEdLtT || !sEdBehindT){
        NitroPort_Log("[gx3d] no render targets for the GPU's outlines: the CPU draws them");
        sGpuEdges=0;
        return 0;
    }
    /* (the textures' own space, as the compose's: x, y over 256, at u, v
     * 0..1) */
    edge_quad(sEdQuad,0.0f,0.0f,256.0f,256.0f,0.0f,1.0f,0.0f,1.0f,0.5f);
    /* (the 3D's target in the DS's clip space, the picture's top row at
     * y 1: rows 0-191 are the texels v 1 down to 0.25) */
    sEdQuadScene=sEdQuad+6;
    /* (z -0.5: the PICA keeps z from -w to 0 only, as the scene's own
     * vertices have it; at 0.5 the quad was clipped away whole) */
    edge_quad(sEdQuadScene,-1.0f,1.0f,1.0f,-1.0f,0.0f,1.0f,1.0f,0.25f,-0.5f);
    pica_flush(sEdQuad,12*sizeof(NitroGx3dGpuVertex));
    C3D_FVUnifSet(GPU_VERTEX_SHADER,sUnifTcShift,0.0f,0.0f,0.0f,0.0f);
    sGpuEdgesReady=1;
    NitroPort_Log("[gx3d] the outlines drawn by the GPU (PORT_GPU_EDGE=1)");
    return 1;
}

static void ed_envs_clear(void)
{
    int i;
    for(i=0;i<6;i++)C3D_TexEnvInit(C3D_GetTexEnv(i));
}

/* Stage i: a saturating subtract or add of two sources, scaled. */
static C3D_TexEnv *ed_env(int i)
{
    C3D_TexEnv *env=C3D_GetTexEnv(i);
    C3D_TexEnvInit(env);
    return env;
}

/* (stages 1 and 2 of a flag: the previous doubled and made 4 times bigger,
 * twice, rgb and alpha: x 64 in all) */
static void ed_amplify(int first)
{
    int i;
    for(i=first;i<first+2;i++){
        C3D_TexEnv *env=ed_env(i);
        C3D_TexEnvSrc(env,C3D_Both,GPU_PREVIOUS,GPU_PREVIOUS,0);
        C3D_TexEnvFunc(env,C3D_Both,GPU_ADD);
        C3D_TexEnvScale(env,C3D_Both,GPU_TEVSCALE_4);
    }
}

static void ed_draw(C3D_RenderTarget *t,const NitroGx3dGpuVertex *quad)
{
    C3D_FrameDrawOn(t);
    NitroPort_PicaBindVertices(quad);
    C3D_DrawArrays(GPU_TRIANGLES,0,6);
}

/* (this thread, in the eye's frame after its polygons) The outlines into
 * sTarget. groups: the 8-ID groups the scene's opaque polygons have. */
/* The region the passes draw over: the DS's pixels x0..x1-1, y0..y1-1
 * (the polygons whose ID isn't the rear plane's, and 2 around: no outline
 * can be further out), as three quads: the effective IDs' (a pixel more
 * each way, the neighbours read), the passes', the 3D image's. */
static NitroGx3dGpuVertex *edge_region_quads(int x0,int y0,int x1,int y1)
{
    NitroGx3dGpuVertex *q=sEdQuad+12;
    int ex0=x0>0?x0-1:0,ey0=y0>0?y0-1:0,ex1=x1<GX3D_W?x1+1:GX3D_W,ey1=y1+1;
    /* (the textures' space: x the column, y the texel row 255 - the
     * picture's row, u v over 256) */
    edge_quad(q,(float)ex0,(float)(256-ey1),(float)ex1,(float)(256-ey0),ex0/256.0f,ex1/256.0f,
              (256-ey1)/256.0f,(256-ey0)/256.0f,0.5f);
    edge_quad(q+6,(float)x0,(float)(256-y1),(float)x1,(float)(256-y0),x0/256.0f,x1/256.0f,
              (256-y1)/256.0f,(256-y0)/256.0f,0.5f);
    /* (the 3D's clip space: x -1..1 over 256 pixels, y 1..-1 over 192) */
    edge_quad(q+12,x0/128.0f-1.0f,1.0f-y0/96.0f,x1/128.0f-1.0f,1.0f-y1/96.0f,x0/256.0f,x1/256.0f,
              1.0f-y0/256.0f,1.0f-y1/256.0f,-0.5f);
    pica_flush(q,18*sizeof(NitroGx3dGpuVertex));
    return q;
}

/* (the ID-writing draws) A batch's vertices into the box of the DS pixels
 * the GPU's outlines need (those not of the rear plane's ID). */
static void id_box_add(const NitroGx3dGpuVertex *v,u32 count,int box[4])
{
    u32 i;
    for(i=0;i<count;i++){
        float w=v[i].position[3],x,y;
        if(!(w>0.0f)){box[0]=0;box[1]=0;box[2]=GX3D_W;box[3]=GX3D_H;return;}
        x=(v[i].position[0]/w+1.0f)*128.0f;
        y=(1.0f-v[i].position[1]/w)*96.0f;
        if(x<(float)box[0])box[0]=(int)x;
        if(x+1.0f>(float)box[2])box[2]=(int)x+1;
        if(y<(float)box[1])box[1]=(int)y;
        if(y+1.0f>(float)box[3])box[3]=(int)y+1;
    }
}

/* The opaque pixels' polygon IDs written by their own draw (into the
 * stencil, 255 otherwise), not by a second draw of every opaque batch
 * after the translucent ones: that pass was ~5.3 ms of the GPU a scene in
 * the city, half its 272 draws. The one difference: under a translucent
 * pixel the stencil keeps the translucent polygon's ID (+ 64), not the
 * opaque one's. "idpass 1", a debug command: the second draw again. */
static volatile int sIdPass;
void NitroPort_PicaIdPass(int on)
{
    __atomic_store_n(&sIdPass,on!=0,__ATOMIC_RELAXED);
}

/* (the outlines' passes) The flags of the effective IDs here (unit 0)
 * against the neighbour's (unit 1, at the shift of the vertex shader's
 * tcshift), greater into Gt and lesser into Lt, over the quad. */
static void ed_compare(const NitroGx3dGpuVertex *quad)
{
    int k;
    for(k=0;k<2;k++){
        /* k 0: neighbour above here (unit 1 minus unit 0); k 1: here
         * above the neighbour */
        C3D_TexEnv *env;
        ed_envs_clear();
        C3D_TexBind(0,&sEdEff);
        C3D_TexBind(1,&sEdEff);
        env=ed_env(0);
        C3D_TexEnvSrc(env,C3D_Both,k?GPU_TEXTURE0:GPU_TEXTURE1,k?GPU_TEXTURE1:GPU_TEXTURE0,0);
        C3D_TexEnvFunc(env,C3D_Both,GPU_SUBTRACT);
        C3D_TexEnvScale(env,C3D_Both,GPU_TEVSCALE_4);
        ed_amplify(1);
        ed_draw(k?sEdLtT:sEdGtT,quad);
    }
}

/* (the outlines' passes) One direction's outlines into Behind over the
 * quad, from its flags (gt: the neighbour farther byte by byte, lt:
 * nearer) and the neighbour's colour (unit 1, at the tcshift); the first
 * direction to outline a pixel stays, the first pass writing all. */
static void ed_outline(C3D_Tex *gt,C3D_Tex *lt,C3D_Tex *col,const NitroGx3dGpuVertex *quad,int first)
{
    /* the outline: unit 0 the greater flags, unit 2 the lesser
     * (both here), unit 1 the neighbour's colour */
    C3D_TexEnv *env;
    ed_envs_clear();
    C3D_TexBind(0,gt);
    C3D_TexBind(1,col);
    C3D_TexBind(2,lt);
    /* rgb: each byte the same (1 - greater - lesser), kept in
     * the combiners' buffer for stage 2; alpha: another ID
     * (greater + lesser, on R) */
    env=ed_env(0);
    C3D_TexEnvSrc(env,C3D_RGB,GPU_TEXTURE0,GPU_TEXTURE2,0);
    C3D_TexEnvOpRgb(env,GPU_TEVOP_RGB_ONE_MINUS_SRC_COLOR,GPU_TEVOP_RGB_SRC_COLOR,0);
    C3D_TexEnvFunc(env,C3D_RGB,GPU_SUBTRACT);
    C3D_TexEnvSrc(env,C3D_Alpha,GPU_TEXTURE0,GPU_TEXTURE2,0);
    C3D_TexEnvOpAlpha(env,GPU_TEVOP_A_SRC_R,GPU_TEVOP_A_SRC_R,0);
    C3D_TexEnvFunc(env,C3D_Alpha,GPU_ADD);
    /* rgb: farther on the low two bytes (the depth's bits 15-0:
     * B, A) = middle the same x greater low + greater middle */
    env=ed_env(1);
    C3D_TexEnvSrc(env,C3D_RGB,GPU_PREVIOUS,GPU_TEXTURE0,GPU_TEXTURE0);
    C3D_TexEnvOpRgb(env,GPU_TEVOP_RGB_SRC_B,GPU_TEVOP_RGB_SRC_ALPHA,GPU_TEVOP_RGB_SRC_B);
    C3D_TexEnvFunc(env,C3D_RGB,GPU_MULTIPLY_ADD);
    C3D_TexEnvSrc(env,C3D_Alpha,GPU_PREVIOUS,0,0);
    C3D_TexEnvFunc(env,C3D_Alpha,GPU_REPLACE);
    /* rgb: farther on all 24 = top the same (stage 0's, from the
     * buffer) x that + greater top */
    env=ed_env(2);
    C3D_TexEnvSrc(env,C3D_RGB,GPU_PREVIOUS_BUFFER,GPU_PREVIOUS,GPU_TEXTURE0);
    C3D_TexEnvOpRgb(env,GPU_TEVOP_RGB_SRC_G,GPU_TEVOP_RGB_SRC_R,GPU_TEVOP_RGB_SRC_G);
    C3D_TexEnvFunc(env,C3D_RGB,GPU_MULTIPLY_ADD);
    C3D_TexEnvSrc(env,C3D_Alpha,GPU_PREVIOUS,0,0);
    C3D_TexEnvFunc(env,C3D_Alpha,GPU_REPLACE);
    /* (the buffer: stage 0's output) */
    C3D_TexEnvBufUpdate(C3D_RGB,1);   /* (bit k: stage k's output, read from stage k + 2) */
    /* the outline: farther and another ID, rgb and alpha */
    env=ed_env(3);
    C3D_TexEnvSrc(env,C3D_RGB,GPU_PREVIOUS,GPU_PREVIOUS,0);
    C3D_TexEnvOpRgb(env,GPU_TEVOP_RGB_SRC_COLOR,GPU_TEVOP_RGB_SRC_ALPHA,0);
    C3D_TexEnvFunc(env,C3D_RGB,GPU_MODULATE);
    C3D_TexEnvSrc(env,C3D_Alpha,GPU_PREVIOUS,GPU_PREVIOUS,0);
    C3D_TexEnvOpAlpha(env,GPU_TEVOP_A_SRC_R,GPU_TEVOP_A_SRC_ALPHA,0);
    C3D_TexEnvFunc(env,C3D_Alpha,GPU_MODULATE);
    /* rgb: the neighbour's colour where outlined */
    env=ed_env(4);
    C3D_TexEnvSrc(env,C3D_RGB,GPU_TEXTURE1,GPU_PREVIOUS,0);
    C3D_TexEnvFunc(env,C3D_RGB,GPU_MODULATE);
    C3D_TexEnvSrc(env,C3D_Alpha,GPU_PREVIOUS,0,0);
    C3D_TexEnvFunc(env,C3D_Alpha,GPU_REPLACE);
    /* (the first direction to outline a pixel stays) */
    /* (the first direction's written as it is: no clearing fill) */
    if(first)C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ZERO,GPU_ONE,GPU_ZERO);
    else C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE_MINUS_DST_ALPHA,GPU_ONE,GPU_ONE_MINUS_DST_ALPHA,
                        GPU_ONE);
    ed_draw(sEdBehindT,quad);
    C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ZERO,GPU_ONE,GPU_ZERO);
    C3D_TexEnvBufUpdate(C3D_Both,0);
}

/* (the outlines' passes) The quads of the shifted directions and of the
 * picture's edges (region: x0 y0 x1 y1, the DS's pixels), in the passes'
 * texture space (x the column, y 255 - the picture's row, u v over 256):
 *  +0  left from the right compare: the region, read a pixel to the left;
 *  +6  the left column's compare: written along the texel row 0 (x the
 *      picture's row), reading the column 0 (u 0..1/256);
 *  +12 the left column's outline: the column 0, reading that row back;
 *  +18 above from the below compare: the region, read a row up;
 *  +24 the top row's compare: written into the texel row 1, reading the
 *      picture's row 0;
 *  +30 the top row's outline: the row 0, reading the texel row 1. */
static NitroGx3dGpuVertex *edge_fix_quads(int x0,int y0,int x1,int y1)
{
    NitroGx3dGpuVertex *q=sEdQuad+30;
    int i;
    edge_quad(q,(float)x0,(float)(256-y1),(float)x1,(float)(256-y0),(x0-1)/256.0f,(x1-1)/256.0f,
              (256-y1)/256.0f,(256-y0)/256.0f,0.5f);
    /* (transposed: x the row r at u 0..1/256 across y, v (256 - r)/256) */
    edge_quad(q+6,(float)y0,0.0f,(float)y1,1.0f,0.0f,0.0f,(256-y0)/256.0f,(256-y1)/256.0f,0.5f);
    for(i=0;i<6;i++){
        /* (u across y: 0 at y 0, 1/256 at y 1; v along x, the row r at
         * (256 - r)/256: edge_quad's v follows y) */
        q[6+i].uv[0]=q[6+i].position[1]/256.0f;
        q[6+i].uv[1]=(256.0f-q[6+i].position[0])/256.0f;
    }
    /* (back: the column 0 over the region's rows; at y = 256 - r the texel
     * x r of the row 0: u (256 - y)/256, v across x 0..1/256) */
    edge_quad(q+12,0.0f,(float)(256-y1),1.0f,(float)(256-y0),0.0f,0.0f,0.0f,0.0f,0.5f);
    for(i=0;i<6;i++){
        q[12+i].uv[0]=(256.0f-q[12+i].position[1])/256.0f;
        q[12+i].uv[1]=q[12+i].position[0]/256.0f;
    }
    edge_quad(q+18,(float)x0,(float)(256-y1),(float)x1,(float)(256-y0),x0/256.0f,x1/256.0f,
              (256-y1+1)/256.0f,(256-y0+1)/256.0f,0.5f);
    /* (the row 0 is y 255..256; written at y 1..2) */
    edge_quad(q+24,(float)x0,1.0f,(float)x1,2.0f,x0/256.0f,x1/256.0f,255.0f/256.0f,1.0f,0.5f);
    edge_quad(q+30,(float)x0,255.0f,(float)x1,256.0f,x0/256.0f,x1/256.0f,1.0f/256.0f,2.0f/256.0f,0.5f);
    pica_flush(q,36*sizeof(NitroGx3dGpuVertex));
    return q;
}

/* (the 3D drawn into a ring texture at the DS's size: its colour and
 * depth/stencil buffers read where they are, as textures, the same tiled
 * layout; no copies or fills: each, in the frame, split the GPU's command
 * list and went through the GSP service, ~2.9 ms of 10 a scene) */
static C3D_Tex sEdDidView,sEdColView;
static volatile int sEdInPlace=3;   /* ("edinplace N", a debug command: bit 0 the depth, 1 the colour read in place) */
void NitroPort_PicaEdgeInPlace(int on)
{
    __atomic_store_n(&sEdInPlace,on,__ATOMIC_RELAXED);
}

static void gpu_edges(C3D_RenderTarget *target,int inPlace,const NitroGx3dEdgeSetup *e,u32 groups,const int region[4])
{
    C3D_Tex *did=&sEdDid,*col=&sEdCol;
    NitroGx3dGpuVertex *rq=edge_region_quads(region[0],region[1],region[2],region[3]);
    C3D_Mtx ortho;
    u32 rearDepthId=((u32)e->clearId<<24)|0xFFFFFFu;
    u32 r=widen5(e->clearColor&31u),g=widen5((e->clearColor>>5)&31u),b=widen5((e->clearColor>>10)&31u);
    u32 a=widen5(e->clearAlpha);
    /* (premultiplied, as the image: the colour buffer's word R G B A) */
    u32 rearWord=((r*a/255u)<<24)|((g*a/255u)<<16)|((b*a/255u)<<8)|a;
    int k;
    C3D_Mtx viewBefore=sViewMtx;
    float stereoBefore=sViewStereo,convBefore=sViewConvergence;

    /* the copies, and the rows past the picture the rear plane's */
    if(inPlace&1){
        /* (the rows past the picture: the clear's, an ID of 255 and the
         * farthest depth, as the fill's) */
        sEdDidView=sEdDid;
        sEdDidView.data=target->frameBuf.depthBuf;
        did=&sEdDidView;
    }else{
        C3D_SyncTextureCopy((u32*)target->frameBuf.depthBuf,GX_BUFFER_DIM(ED_COPY_BYTES/16u,0),(u32*)sEdDid.data,
                            GX_BUFFER_DIM(ED_COPY_BYTES/16u,0),ED_COPY_BYTES,8);
        C3D_SyncMemoryFill((u32*)((u8*)sEdDid.data+ED_COPY_BYTES),rearDepthId,(u32*)((u8*)sEdDid.data+ED_TEX_BYTES),
                           GX_FILL_TRIGGER|GX_FILL_32BIT_DEPTH,NULL,0,NULL,0);
    }
    if(inPlace&2){
        /* (the rows past the picture: the clear's, the rear plane's colour) */
        sEdColView=sEdCol;
        sEdColView.data=target->frameBuf.colorBuf;
        col=&sEdColView;
    }else{
        C3D_SyncTextureCopy((u32*)target->frameBuf.colorBuf,GX_BUFFER_DIM(ED_COPY_BYTES/16u,0),(u32*)sEdCol.data,
                            GX_BUFFER_DIM(ED_COPY_BYTES/16u,0),ED_COPY_BYTES,8);
        C3D_SyncMemoryFill((u32*)((u8*)sEdCol.data+ED_COPY_BYTES),rearWord,(u32*)((u8*)sEdCol.data+ED_TEX_BYTES),
                           GX_FILL_TRIGGER|GX_FILL_32BIT_DEPTH,NULL,0,NULL,0);
    }
    /* (off the texture: the rear plane; the border colour R G B A from the
     * low byte) */
    sEdEff.border=(u32)e->clearId|0xFFFFFF00u;
    col->border=(rearWord>>24)|((rearWord>>8)&0xFF00u)|((rearWord<<8)&0xFF0000u)|(rearWord<<24);

    /* the passes' state: no depth, stencil, alpha test, blending or fog */
    fog_mode(0);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthTest(false,GPU_ALWAYS,GPU_WRITE_COLOR);
    C3D_StencilTest(false,GPU_ALWAYS,0,0xFF,0x00);
    C3D_AlphaTest(false,GPU_ALWAYS,0);
    C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ZERO,GPU_ONE,GPU_ZERO);
    Mtx_Ortho(&ortho,0.0f,256.0f,0.0f,256.0f,0.0f,1.0f,true);
    NitroPort_PicaSetView(&ortho,0.0f,1.0f);
    C3D_FVUnifSet(GPU_VERTEX_SHADER,sUnifTcShift,0.0f,0.0f,0.0f,0.0f);

    /* the effective IDs: the copy's depth with its ID, or the rear plane's
     * for 64 and up (64 and up: S - 63/255, x 64, is 1) */
    ed_envs_clear();
    C3D_TexBind(0,did);
    {
        C3D_TexEnv *env=ed_env(0);
        C3D_TexEnvSrc(env,C3D_Both,GPU_TEXTURE0,GPU_CONSTANT,0);
        C3D_TexEnvOpRgb(env,GPU_TEVOP_RGB_SRC_R,GPU_TEVOP_RGB_SRC_COLOR,0);
        C3D_TexEnvFunc(env,C3D_Both,GPU_SUBTRACT);
        C3D_TexEnvScale(env,C3D_Both,GPU_TEVSCALE_4);
        C3D_TexEnvColor(env,0x3F3F3F3Fu);
        ed_amplify(1);
        /* (the rear plane's ID where the flag is 1, else the copy's,
         * with subtractions alone, exact (an interpolation rounded every
         * ID 1 down): rgb (ID - flag), alpha (flag - (1 - rear ID)),
         * both saturated, then added) */
        env=ed_env(3);
        C3D_TexEnvSrc(env,C3D_RGB,GPU_TEXTURE0,GPU_PREVIOUS,0);
        C3D_TexEnvOpRgb(env,GPU_TEVOP_RGB_SRC_R,GPU_TEVOP_RGB_SRC_R,0);
        C3D_TexEnvFunc(env,C3D_RGB,GPU_SUBTRACT);
        C3D_TexEnvSrc(env,C3D_Alpha,GPU_PREVIOUS,GPU_CONSTANT,0);
        C3D_TexEnvOpAlpha(env,GPU_TEVOP_A_SRC_R,GPU_TEVOP_A_SRC_ALPHA,0);
        C3D_TexEnvFunc(env,C3D_Alpha,GPU_SUBTRACT);
        C3D_TexEnvColor(env,(u32)(255u-e->clearId)<<24);
        env=ed_env(4);
        C3D_TexEnvSrc(env,C3D_RGB,GPU_PREVIOUS,GPU_PREVIOUS,0);
        C3D_TexEnvOpRgb(env,GPU_TEVOP_RGB_SRC_COLOR,GPU_TEVOP_RGB_SRC_ALPHA,0);
        C3D_TexEnvFunc(env,C3D_RGB,GPU_ADD);
    }
    /* (then the copy's depth bytes, G B A, kept: only R written; the rest
     * from the copy itself, copied whole first) */
    if(inPlace&1){
        /* (a draw of it whole, its region, then the IDs on R) */
        C3D_TexEnv *env;
        C3D_TexEnv saved[5];
        int i;
        for(i=0;i<5;i++)saved[i]=*C3D_GetTexEnv(i);
        ed_envs_clear();
        env=ed_env(0);
        C3D_TexEnvSrc(env,C3D_Both,GPU_TEXTURE0,0,0);
        C3D_TexEnvFunc(env,C3D_Both,GPU_REPLACE);
        ed_draw(sEdEffT,rq);
        for(i=0;i<5;i++)*C3D_GetTexEnv(i)=saved[i];
        C3D_DirtyTexEnv(C3D_GetTexEnv(0));
        for(i=1;i<5;i++)C3D_DirtyTexEnv(C3D_GetTexEnv(i));
    }else{
        C3D_SyncTextureCopy((u32*)sEdDid.data,GX_BUFFER_DIM(ED_TEX_BYTES/16u,0),(u32*)sEdEff.data,
                        GX_BUFFER_DIM(ED_TEX_BYTES/16u,0),ED_TEX_BYTES,8);
    }
    prof_mark(10,"e-copies");
    C3D_DepthTest(false,GPU_ALWAYS,GPU_WRITE_RED);
    ed_draw(sEdEffT,rq);
    C3D_DepthTest(false,GPU_ALWAYS,GPU_WRITE_COLOR);
    prof_mark(11,"e-ids");

    /* Each direction's flags from those of its opposite, a pixel over:
     * the neighbour to the left's greater is the right compare's lesser
     * at x - 1 (and the same for above and below). So two compares, not
     * four, all four directions in the DS's order (left, right, above,
     * below: the first to outline a pixel gives its colour). Where the
     * neighbour is off the picture (the left column, the top row) the
     * shifted flags are off their texture, the border's none: those get
     * their own compare, into the rows past the picture, and outline. */
    {
        NitroGx3dGpuVertex *fq=edge_fix_quads(region[0],region[1],region[2],region[3]);
        /* right: the flags, then left from them a pixel over, then right */
        C3D_FVUnifSet(GPU_VERTEX_SHADER,sUnifTcShift,1.0f/256.0f,0.0f,0.0f,0.0f);
        ed_compare(rq);
        prof_mark(12,"e-compare(1 of 2)");
        C3D_FVUnifSet(GPU_VERTEX_SHADER,sUnifTcShift,0.0f,0.0f,0.0f,0.0f);
        ed_outline(&sEdLt,&sEdGt,col,fq,1);
        if(region[0]==0){
            /* (the left column: its own flags, against the rear plane off
             * the texture, into the texel row 0, read transposed) */
            C3D_FVUnifSet(GPU_VERTEX_SHADER,sUnifTcShift,-1.0f/256.0f,0.0f,0.0f,0.0f);
            ed_compare(fq+6);
            C3D_FVUnifSet(GPU_VERTEX_SHADER,sUnifTcShift,-1.0f,0.0f,0.0f,0.0f);
            ed_outline(&sEdGt,&sEdLt,col,fq+12,0);
        }
        C3D_FVUnifSet(GPU_VERTEX_SHADER,sUnifTcShift,1.0f/256.0f,0.0f,0.0f,0.0f);
        ed_outline(&sEdGt,&sEdLt,col,rq+6,0);
        prof_mark(13,"e-outline(2 of 4)");
        /* below: the flags, then above from them, then below */
        C3D_FVUnifSet(GPU_VERTEX_SHADER,sUnifTcShift,0.0f,-1.0f/256.0f,0.0f,0.0f);
        ed_compare(rq);
        prof_mark(12,"e-compare(1 of 2)");
        C3D_FVUnifSet(GPU_VERTEX_SHADER,sUnifTcShift,0.0f,0.0f,0.0f,0.0f);
        ed_outline(&sEdLt,&sEdGt,col,fq+18,0);
        if(region[1]==0){
            /* (the top row: its own flags into the texel row 1) */
            C3D_FVUnifSet(GPU_VERTEX_SHADER,sUnifTcShift,0.0f,1.0f/256.0f,0.0f,0.0f);
            ed_compare(fq+24);
            C3D_FVUnifSet(GPU_VERTEX_SHADER,sUnifTcShift,0.0f,-1.0f,0.0f,0.0f);
            ed_outline(&sEdGt,&sEdLt,col,fq+30,0);
        }
        C3D_FVUnifSet(GPU_VERTEX_SHADER,sUnifTcShift,0.0f,-1.0f/256.0f,0.0f,0.0f);
        ed_outline(&sEdGt,&sEdLt,col,rq+6,0);
        prof_mark(13,"e-outline(2 of 4)");
    }
    C3D_FVUnifSet(GPU_VERTEX_SHADER,sUnifTcShift,0.0f,0.0f,0.0f,0.0f);

    /* the edge colours into the 3D's image, a group of 8 IDs at a time,
     * where the stencil has them (an opaque polygon's) and an outline is */
    /* (the scene's own view, without the eyes' shift: the identity, or a
     * ring texture's placement of the picture) */
    NitroPort_PicaSetView(&viewBefore,0.0f,1.0f);
    ed_envs_clear();
    C3D_TexBind(0,&sEdBehind);
    /* (units 1 and 2 away from the colour read in place, the target now:
     * citro3d takes no NULL) */
    C3D_TexBind(1,&sEdLt);
    C3D_TexBind(2,&sEdLt);
    C3D_AlphaTest(true,GPU_GREATER,0);
    C3D_DepthTest(false,GPU_ALWAYS,GPU_WRITE_RED|GPU_WRITE_GREEN|GPU_WRITE_BLUE);
    C3D_StencilOp(GPU_STENCIL_KEEP,GPU_STENCIL_KEEP,GPU_STENCIL_KEEP);
    for(k=0;k<8;k++){
        C3D_TexEnv *env;
        u32 c=e->colors[k],col;
        if(!(groups&(1u<<k)))continue;
        col=widen5(c&31u)|(widen5((c>>5)&31u)<<8)|(widen5((c>>10)&31u)<<16);
        env=ed_env(0);
        if(e->antialias){
            /* 17/32 of the edge colour, 15/32 the neighbour's (what's behind) */
            C3D_TexEnvSrc(env,C3D_RGB,GPU_CONSTANT,GPU_TEXTURE0,GPU_CONSTANT);
            C3D_TexEnvOpRgb(env,GPU_TEVOP_RGB_SRC_COLOR,GPU_TEVOP_RGB_SRC_COLOR,GPU_TEVOP_RGB_SRC_ALPHA);
            C3D_TexEnvFunc(env,C3D_RGB,GPU_INTERPOLATE);
            C3D_TexEnvColor(env,col|(136u<<24));
        }else{
            C3D_TexEnvSrc(env,C3D_RGB,GPU_CONSTANT,0,0);
            C3D_TexEnvFunc(env,C3D_RGB,GPU_REPLACE);
            C3D_TexEnvColor(env,col|0xFF000000u);
        }
        C3D_TexEnvSrc(env,C3D_Alpha,GPU_TEXTURE0,0,0);
        C3D_TexEnvFunc(env,C3D_Alpha,GPU_REPLACE);
        C3D_StencilTest(true,GPU_EQUAL,(int)(k<<3),0xF8,0x00);
        ed_draw(target,rq+12);
    }
    C3D_StencilTest(false,GPU_ALWAYS,0,0xFF,0x00);
    C3D_AlphaTest(true,GPU_GREATER,0);
    C3D_DepthTest(true,GPU_LESS,GPU_WRITE_ALL);
    ed_envs_clear();
    NitroPort_PicaSetView(&viewBefore,stereoBefore,convBefore);
    NitroPort_PicaGpuEdgeScenes++;
}


/* (an experiment, off: "qread 1", a debug command) The read-backs queued
 * in the frame. On the console a read-back of the render target queued in
 * the frame hung the GPU's queue from the first scene (presented 0; the
 * emulator ran it), as a GPU-queued screenshot copy did: read the targets
 * back outside the frame. */
static volatile int sQueuedReadback=0;
/* (DrawScene) The first eye's commands recorded before its frame begins:
 * into sPreBuf while the GPU still draws the present before (C3D_FrameBegin
 * waits for it), then copied into the frame once it has begun, as the
 * second eye's are (the last batch drawn through citro3d after them). The
 * recording begins with what citro3d puts out for the scene's state (the
 * program, the view, the vertices, the fog), the difference from the
 * present's, which the GPU has by then; the frame's target is bound before
 * the copy. Without it this thread waited for the GPU, then made the
 * commands (~2.5 ms a scene) while the GPU waited for them. "prerec 0/1",
 * a debug command. */
#define PRE_WORDS (64u*1024u)
static u32 *sPreBuf;
static volatile int sPreRecord=1;
static u32 sPreScenes;
void NitroPort_PicaSetPreRecord(int on)
{
    __atomic_store_n(&sPreRecord,on!=0,__ATOMIC_RELAXED);
}
/* (DrawScene: both eyes in one frame; the scenes drawn so) */
static volatile int sEyeMerge=1;
static u32 sEyeMerged;
void NitroPort_PicaSetEyeMerge(int on)
{
    __atomic_store_n(&sEyeMerge,on!=0,__ATOMIC_RELAXED);
}
u32 NitroPort_PicaEyeMerged(void)
{
    return sEyeMerged;
}
void NitroPort_PicaSetQueuedReadback(int on)
{
    __atomic_store_n(&sQueuedReadback,on!=0,__ATOMIC_RELAXED);
}

/* (the batches' loop) The fragment state set only when it changes. Each
 * citro3d setter marks the whole block changed, and the draw after it sent
 * every register again (~100 command words a draw: the effect block and a
 * combiner stage each time); a write of the fragment registers makes the
 * PICA finish the draws before it, most of a scene's ~25 us a draw.
 * fx_reset at the loop's start: its first draw sets all. "fxcache 0", a
 * debug command: every setter called, as before. */
static struct {
    int on;
    int st[5],stSet;
    int sop[3],sopSet;
    int at[3],atSet;
    int bl[6],blSet;
    int dt[3],dtSet;
    C3D_TexEnv env;
    int envSet;
} sFx;
static volatile int sFxCacheOn=1;
u32 NitroPort_PicaFxSkipped;
void NitroPort_PicaSetFxCache(int on)
{
    __atomic_store_n(&sFxCacheOn,on!=0,__ATOMIC_RELAXED);
}
static void fx_reset(void)
{
    memset(&sFx,0,sizeof(sFx));
    sFx.on=__atomic_load_n(&sFxCacheOn,__ATOMIC_RELAXED);
}
/* (whether v is what was set last; remembered when not) */
static int fx_same(int *last,int *set,const int *v,int n)
{
    if(sFx.on && *set && !memcmp(last,v,(size_t)n*sizeof(int))){
        NitroPort_PicaFxSkipped++;
        return 1;
    }
    memcpy(last,v,(size_t)n*sizeof(int));
    *set=1;
    return 0;
}
static void fx_stencil_test(bool en,GPU_TESTFUNC f,int ref,int mask,int wmask)
{
    const int v[5]={en,(int)f,ref,mask,wmask};
    if(!fx_same(sFx.st,&sFx.stSet,v,5)){int ok=sFx.on && direct_fx_ok();C3D_StencilTest(en,f,ref,mask,wmask);direct_fx(ok,0);}
}
static void fx_stencil_op(GPU_STENCILOP a,GPU_STENCILOP b,GPU_STENCILOP c)
{
    const int v[3]={(int)a,(int)b,(int)c};
    if(!fx_same(sFx.sop,&sFx.sopSet,v,3)){int ok=sFx.on && direct_fx_ok();C3D_StencilOp(a,b,c);direct_fx(ok,0);}
}
static void fx_alpha_test(bool en,GPU_TESTFUNC f,int ref)
{
    const int v[3]={en,(int)f,ref};
    if(!fx_same(sFx.at,&sFx.atSet,v,3)){int ok=sFx.on && direct_fx_ok();C3D_AlphaTest(en,f,ref);direct_fx(ok,0);}
}
static void fx_alpha_blend(GPU_BLENDEQUATION ce,GPU_BLENDEQUATION ae,GPU_BLENDFACTOR cs,GPU_BLENDFACTOR cd,
                           GPU_BLENDFACTOR as,GPU_BLENDFACTOR ad)
{
    const int v[6]={(int)ce,(int)ae,(int)cs,(int)cd,(int)as,(int)ad};
    if(!fx_same(sFx.bl,&sFx.blSet,v,6)){int ok=sFx.on && direct_fx_ok();C3D_AlphaBlend(ce,ae,cs,cd,as,ad);direct_fx(ok,1);}
}
static void fx_depth_test(bool en,GPU_TESTFUNC f,GPU_WRITEMASK m)
{
    const int v[3]={en,(int)f,(int)m};
    if(!fx_same(sFx.dt,&sFx.dtSet,v,3)){int ok=sFx.on && direct_fx_ok();C3D_DepthTest(en,f,m);direct_fx(ok,0);}
}
/* (stage 0 built apart and handed to citro3d only when it differs:
 * C3D_GetTexEnv marks the stage changed by itself) */
static void fx_combiner(uint32_t attr,int textured)
{
    C3D_TexEnv env;
    polygon_combiner(&env,attr,textured,GPU_TEXTURE0);
    if(sFx.on && sFx.envSet && !memcmp(&env,&sFx.env,sizeof(env))){
        NitroPort_PicaFxSkipped++;
        return;
    }
    *C3D_GetTexEnv(0)=env;
    sFx.env=env;
    sFx.envSet=1;
}

static volatile int sSceneScissor;
void NitroPort_PicaSetSceneScissor(int n)
{
    __atomic_store_n(&sSceneScissor,n,__ATOMIC_RELAXED);
}

/* ("texearly 0", a debug command: the textures converted in the batches'
 * loop, after the wait for the GPU, as before) */
static volatile int sTexEarly=1;
u64 sTexEarlyTicks;
void NitroPort_PicaSetTexEarly(int on)
{
    __atomic_store_n(&sTexEarly,on!=0,__ATOMIC_RELAXED);
}

/* (the second eye's batches: the first's commands, copied) */
#define REPLAY_WORDS (64u*1024u)
static u32 sReplay[REPLAY_WORDS];
static volatile int sReplayOn=1;
void NitroPort_PicaSetReplay(int on)
{
    __atomic_store_n(&sReplayOn,on!=0,__ATOMIC_RELAXED);
}
extern void C3Di_UpdateContext(void);

/* A scene prepared ahead of its NitroPort_PicaRender (NitroPort_PicaPrepare,
 * between an in-between scene and the present after it): its vertices in
 * sVertices[slot], its batches in sBatches, its depths, fog and texture
 * banks, as the render's own preparing leaves them. Taken by the render of
 * the same scene next; anything drawn between those two must not touch
 * sBatches nor the scene's state (the present doesn't). */
static struct {
    const NitroGx3dScene *scene;
    uint32_t serial;
    int valid,slot;
    size_t count,nbatches;
    unsigned lost;
} sPrep;
static int sPrepOnly;
/* (0 by default: with frames in flight the present needn't wait for the
 * GPU, and preparing the scene before it only made it later: 49.9 against
 * 53.6 frames a second, 2026-11-28) */
static volatile int sPrepOn=0;
static u32 sPrepUsed;
void NitroPort_PicaSetPrepare(int on)
{
    __atomic_store_n(&sPrepOn,on,__ATOMIC_RELAXED);
}
/* The scene prepared on a thread of its own on core 1 (2026-11-28), while
 * this thread prepares and draws the in-between scene before it and the
 * present after that: its vertices built (no helpers: they're this thread's
 * build's, which runs meanwhile), its depths spread (normalize_depth_into,
 * into the job), into a vertex buffer of its own. The render of that scene
 * takes them (async_take). Its own plan arrays, batches and depths: the two
 * builds at once share nothing but the nitro build's colour tables, written
 * the same. Only one at a time; anything else is prepared here as before. */
typedef struct AsyncPrep {
    const NitroGx3dScene *scene;
    uint32_t serial;
    int slot;
    size_t count,nbatches;
    unsigned lost;
    DepthOut dout;
    u64 ticks;
    volatile int state;   /* 0 none, 1 asked, 2 done */
    NitroGx3dBatch batches[MAX_BATCHES];
    float depth[NITRO_GX3D_PICA_MAX_VERTICES];
    uint16_t order[NITRO_GX3D_MAX_TRIANGLES],scratch[NITRO_GX3D_MAX_TRIANGLES];
    int32_t at[NITRO_GX3D_MAX_TRIANGLES];
} AsyncPrep;
static AsyncPrep sAsync;
static Thread sAsyncThread;
static LightEvent sAsyncGo,sAsyncDone;
static u32 sAsyncUsed,sAsyncWaits;
static u64 sAsyncWaitTicks,sAsyncWorkTicks;
static void async_main(void *arg)
{
    (void)arg;
    __atomic_fetch_add(&sHelpLive,1,__ATOMIC_SEQ_CST);
    for(;;){
        AsyncPrep *j=&sAsync;
        LightEvent_Wait(&sAsyncGo);
        if(__atomic_load_n(&sHelpQuit,__ATOMIC_SEQ_CST)){
            __atomic_fetch_sub(&sHelpLive,1,__ATOMIC_SEQ_CST);
            return;
        }
        if(__atomic_load_n(&j->state,__ATOMIC_ACQUIRE)!=1)continue;
        {
            const NitroGx3dScene *scene=j->scene;
            NitroGx3dGpuVertex *verts=sVertices[j->slot];
            size_t n;
            u64 t0=svcGetSystemTick();
            int exact=((scene->swap_param&2u)!=0) &&
                       (!(scene->disp3dcnt&0x80u) || (scene->disp3dcnt&0x40u));
            j->count=NitroPort_Gx3dBuildPlan(scene,NITRO_GX3D_PICA_MAX_VERTICES,j->batches,MAX_BATCHES,&j->nbatches,
                                             &j->lost,j->order,j->scratch,j->at,&n);
            NitroPort_Gx3dBuildRange(scene,j->order,j->at,0,n,verts,j->depth,0);
            j->dout.a=0.0f;j->dout.k=1.0f;j->dout.cap=0.0f;j->dout.capOn=0;
            normalize_depth_into(verts,j->count,0,exact?(scene->swap_param&~2u):scene->swap_param,scene->screen_height,1,0,
                                 j->depth,scene->disp3dcnt,NULL,&j->dout);
            /* (from the core that wrote them) */
            if(j->count)pica_flush(verts,(u32)(j->count*sizeof(NitroGx3dGpuVertex)));
            j->ticks=svcGetSystemTick()-t0;
        }
        __atomic_store_n(&j->state,2,__ATOMIC_RELEASE);
        LightEvent_Signal(&sAsyncDone);
    }
}
/* (on the console, core 1's share of time made a scene there in ~19 ms
 * against ~6.5 here with the helpers, and this thread waited for it: no
 * faster, 2026-11-28. "prepare 1": the scene prepared here between the in-between scene and
 * its present (NitroPort_PicaPrepareAfter); "prepare 2": on core 1;
 * "prepare 0", the default: neither) */
void NitroPort_PicaPrepareAfter(const NitroGx3dScene *scene)
{
    unsigned dropped;
    if(!scene || __atomic_load_n(&sPrepOn,__ATOMIC_RELAXED)!=1)return;
    sPrepOnly=1;
    (void)NitroPort_PicaRender(scene,&dropped);
    sPrepOnly=0;
}
void NitroPort_PicaPrepare(const NitroGx3dScene *scene)
{
    if(!scene || __atomic_load_n(&sPrepOn,__ATOMIC_RELAXED)!=2 || sAsync.state!=0)return;
    if(!sAsyncThread){
        static int tried;
        if(tried)return;
        tried=1;
        LightEvent_Init(&sAsyncGo,RESET_ONESHOT);
        LightEvent_Init(&sAsyncDone,RESET_ONESHOT);
        sAsyncThread=threadCreate(async_main,NULL,16*1024,0x3E,1,true);
        NitroPort_Log("[pica] scenes prepared on core 1 beside the in-between scenes: %s (\"prepare 0\": off)",
                      sAsyncThread?"yes":"no (as before, on this thread)");
        if(!sAsyncThread)return;
    }
    sAsync.scene=scene;
    sAsync.serial=scene->serial;
    sAsync.slot=sBuffer;
    sBuffer=(sBuffer+1)%VERT_BUFS;
    __atomic_store_n(&sAsync.state,1,__ATOMIC_RELEASE);
    LightEvent_Signal(&sAsyncGo);
}
/* ------------------------------------------- the GPU path (an Old 3DS)
 * docs/gpu-vertex-plan.md. The scene's polygons the geometry left to the
 * GPU's own clipping (NitroGx3dScene.gpu_draws): in view, facing a drawn
 * side, nothing past the near or far plane, opaque and plain. Each vertex
 * once (port_gx3d_vertex.c: the position and depth the CPU path's
 * triangle corners get, the same functions), after the CPU's in the
 * scene's vertex buffer, their depths with theirs (normalize_depth spreads
 * them all alike); their triangles in an index buffer of the slot's own.
 * Drawn before the batches: all opaque. */
static u16 *sGpuIdx[VERT_BUFS];
static int sGpuIdxFailed;
typedef struct GpuPathDraw { uint32_t attr,tex,pltt,ifirst,icount; } GpuPathDraw;
static GpuPathDraw sGpuPath[NITRO_GX3D_GPU_DRAWS];
static unsigned sGpuPathN;
static u32 sGpuPathIdxN;   /* (the prepared scene's indices: ds_rows_farthest's) */
static int sGpuPathSlot=-1;
static uint32_t sGpuPathSerial;
/* (the [gpupath] line: scenes with GPU draws, their draws and triangles,
 * and those left out: no room, or a W-buffered scene) */
static u32 sGpuPathScenes,sGpuPathDraws,sGpuPathTris,sGpuPathLeftOut;
/* (R+SELECT, debug builds: the GPU path's polygons tinted red) */
volatile int NitroPort_PicaGpuTint;

/* Whether the scene's GPU draws are drawn: some, a Z-buffered scene (the
 * geometry starts the GPU path a scene after a W-buffered one; the first
 * W-buffered scene still has them, left out: its exact depths aren't
 * these), and an index buffer. */
static int gpu_path_wanted(const NitroGx3dScene *scene,int slot)
{
    if(!scene->gpu_dcount)return 0;
    {
        extern int NitroPort_Gx3dGpuWBuffer;
        if((scene->swap_param&2u) && !NitroPort_Gx3dGpuWBuffer){sGpuPathLeftOut++;return 0;}
    }
    if(!sGpuIdx[slot] && !sGpuIdxFailed){
        sGpuIdx[slot]=linearAlloc(NITRO_GX3D_GPU_INDICES*sizeof(u16));
        if(!sGpuIdx[slot]){
            sGpuIdxFailed=1;
            NitroPort_Log("[gpupath] no linear memory for the index buffers: the GPU path's draws left out");
        }
    }
    return sGpuIdx[slot]!=NULL;
}
/* ---------------------------------------- the GPU path's vertices, shared
 * (an Old 3DS) The GPU path's map vertices, each one's screen position and
 * depth as the CPU path's (NitroPort_Gx3dGpuPathVerticesRange): 1.3-2.3 ms
 * of a field scene on this thread, the VFP's (three divisions a vertex),
 * while core 1 had room since the draw groups' cache. In chunks of
 * GPV_CHUNK vertices, taken by this thread and a helper on core 1 from one
 * counter (gpv_main): the same vertices, each chunk's own depth range,
 * put together after. PORT_GPV_HELP=0 (debug builds): this thread alone. */
#define GPV_CHUNK 32u
#define GPV_CHUNKS 1024u
typedef struct GpvChunk {
    const NitroGx3dGpuDraw *g;
    NitroGx3dGpuVertex *out;
    float *depth;
    uint32_t i0,i1;
    float lo,hi;
} GpvChunk;
static GpvChunk sGpvChunk[GPV_CHUNKS];
static const NitroGx3dScene *volatile sGpvScene;
/* (sGpvNext: the job's number << 16 | the next chunk: a chunk taken from
 * a job already done, by a helper woken late, is no chunk of the next) */
static volatile uint32_t sGpvNext,sGpvCount,sGpvDone,sGpvJob;
static Thread sGpvThread;
static LightEvent sGpvGo;
static int sGpvTried;
uint32_t NitroPort_PicaGpvStats[4];   /* (chunks here, chunks the helper's, waits for it, ticks waited) */
static void gpv_chunk(uint32_t k)
{
    GpvChunk *c=&sGpvChunk[k];
    float lo=3.0e38f,hi=-3.0e38f;
    NitroPort_Gx3dGpuPathVerticesRange(sGpvScene,c->g,c->out,c->depth,c->i0,c->i1,&lo,&hi);
    c->lo=lo;c->hi=hi;
    __atomic_add_fetch(&sGpvDone,1u,__ATOMIC_RELEASE);
}
/* (both threads) Chunks taken until none is left: how many this one did. */
static uint32_t gpv_take(void)
{
    uint32_t n=0;
    for(;;){
        uint32_t v=__atomic_fetch_add(&sGpvNext,1u,__ATOMIC_ACQ_REL),k=v&0xFFFFu;
        if((v>>16)!=__atomic_load_n(&sGpvJob,__ATOMIC_ACQUIRE) || k>=__atomic_load_n(&sGpvCount,__ATOMIC_ACQUIRE))
            break;
        gpv_chunk(k);
        n++;
    }
    return n;
}
static void gpv_main(void *arg)
{
    (void)arg;
    __atomic_fetch_add(&sHelpLive,1,__ATOMIC_SEQ_CST);
    for(;;){
        LightEvent_Wait(&sGpvGo);
        if(__atomic_load_n(&sHelpQuit,__ATOMIC_SEQ_CST)){
            __atomic_fetch_sub(&sHelpLive,1,__ATOMIC_SEQ_CST);
            return;
        }
        NitroPort_PicaGpvStats[1]+=gpv_take();
    }
}
/* (the first GPU path scene) The helper, beside the build's on core 1. */
static void gpv_start(void)
{
    const char *v=getenv("PORT_GPV_HELP");
    sGpvTried=1;
    if(!sHelpOn || !sHelpCore1 || (v!=NULL && atoi(v)==0)){
        NitroPort_Log("[gpupath] its vertices on the 3D's drawing thread alone%s",
                      v!=NULL && atoi(v)==0?" (PORT_GPV_HELP=0)":"");
        return;
    }
    LightEvent_Init(&sGpvGo,RESET_ONESHOT);
    sGpvThread=threadCreate(gpv_main,NULL,16*1024,sHelpO3dsPrio,1,true);
    NitroPort_Log("[gpupath] its vertices shared with a helper on core 1: %s",sGpvThread?"yes":"no");
}
/* (before normalize_depth) The draws' vertices after the CPU's count in
 * verts, their depths after the CPU's in depth, the range widened (lo, hi:
 * the CPU's pieces', when known); their indices in the slot's buffer.
 * Returns the vertices added. */
static size_t gpu_path_prepare(const NitroGx3dScene *scene,int slot,NitroGx3dGpuVertex *verts,size_t count,
                               float *depth,float *lo,float *hi)
{
    u16 *idx=sGpuIdx[slot];
    size_t at=count,room=NITRO_GX3D_PICA_MAX_VERTICES>count?NITRO_GX3D_PICA_MAX_VERTICES-count:0;
    u32 ii=0,d,tris=0,nc=0,k;
    int tint=__atomic_load_n(&NitroPort_PicaGpuTint,__ATOMIC_RELAXED);
    sGpuPathN=0;
    if(!sGpvTried)gpv_start();
    /* Where each draw's vertices go, its indices, and its chunks. */
    for(d=0;d<scene->gpu_dcount;d++){
        const NitroGx3dGpuDraw *g=&scene->gpu_draws[d];
        GpuPathDraw *o;
        u32 j;
        if(g->vcount>room-(at-count) || ii+g->icount>NITRO_GX3D_GPU_INDICES ||
           nc+(g->vcount+GPV_CHUNK-1u)/GPV_CHUNK>GPV_CHUNKS){sGpuPathLeftOut++;break;}
        if(!g->icount)continue;
        for(j=0;j<g->vcount;j+=GPV_CHUNK){
            GpvChunk *c=&sGpvChunk[nc++];
            c->g=g;c->out=verts+at;c->depth=depth+at;
            c->i0=j;c->i1=j+GPV_CHUNK<g->vcount?j+GPV_CHUNK:g->vcount;
        }
        for(j=0;j<g->icount;j++)idx[ii+j]=(u16)(scene->gpu_indices[g->ifirst+j]-g->vfirst+at);
        o=&sGpuPath[sGpuPathN++];
        o->attr=g->polygon_attr;o->tex=g->texture_param;o->pltt=g->palette_base;
        o->ifirst=ii;o->icount=g->icount;
        at+=g->vcount;
        ii+=g->icount;
        tris+=g->icount/3u;
    }
    /* The vertices: the chunks shared (the colour tables made first, here). */
    NitroPort_Gx3dGpuPathColors();
    sGpvScene=scene;
    {
        uint32_t job=(__atomic_load_n(&sGpvJob,__ATOMIC_RELAXED)+1u)&0xFFFFu;
        __atomic_store_n(&sGpvDone,0u,__ATOMIC_RELAXED);
        __atomic_store_n(&sGpvCount,nc,__ATOMIC_RELEASE);
        __atomic_store_n(&sGpvJob,job,__ATOMIC_RELEASE);
        __atomic_store_n(&sGpvNext,job<<16,__ATOMIC_RELEASE);
    }
    if(sGpvThread && nc>1u)LightEvent_Signal(&sGpvGo);
    NitroPort_PicaGpvStats[0]+=gpv_take();
    if(__atomic_load_n(&sGpvDone,__ATOMIC_ACQUIRE)<nc){
        /* (the helper's last chunks: each a moment, GPV_CHUNK vertices) */
        u64 w0=svcGetSystemTick();
        NitroPort_PicaGpvStats[2]++;
        while(__atomic_load_n(&sGpvDone,__ATOMIC_ACQUIRE)<nc){
            if(svcGetSystemTick()-w0>SYSCLOCK_ARM11/5000u)svcSleepThread(50000);
        }
        NitroPort_PicaGpvStats[3]+=svcGetSystemTick()-w0;
    }
    /* (no chunk is taken past the count now: the next scene's set anew) */
    __atomic_store_n(&sGpvCount,0u,__ATOMIC_RELEASE);
    for(k=0;k<nc;k++){
        if(sGpvChunk[k].lo<*lo)*lo=sGpvChunk[k].lo;
        if(sGpvChunk[k].hi>*hi)*hi=sGpvChunk[k].hi;
    }
    if(tint){
        for(k=count;k<at;k++){verts[k].color[1]>>=2;verts[k].color[2]>>=2;}
    }
    if(ii)pica_flush(idx,ii*(u32)sizeof(u16));
    sGpuPathIdxN=ii;
    sGpuPathSlot=slot;
    sGpuPathSerial=scene->serial;
    sGpuPathScenes++;
    sGpuPathDraws+=sGpuPathN;
    sGpuPathTris+=tris;
    return at-count;
}
/* (pica_render, each eye, before the batches) The GPU path's draws, in the
 * opaque batches' state (their texture, combiner, the eye's shift, fog; no
 * polygon ID for the outlines yet). */
static void gpu_path_draw(const NitroGx3dScene *scene)
{
    u32 d;
    if(!sGpuPathN || sGpuPathSerial!=scene->serial || sGpuPathSlot<0 || !sGpuIdx[sGpuPathSlot])return;
    /* (the fragment state's cache emptied first, as the batches' loop does:
     * it held the frame before's, and what the presents set since went
     * unseen, the draws taking whatever combiner and tests were left: a
     * cliff and a sign lighter and darker from one scene to the next,
     * 2026-12-11) */
    fx_reset();
    sBoundTexKnown=0;
    sDirectHeld=1;
    for(d=0;d<sGpuPathN;d++){
        const GpuPathDraw *g=&sGpuPath[d];
        uint32_t attr=g->attr;
        int textured=g->tex!=0 && !__atomic_load_n(&sNoTex,__ATOMIC_RELAXED);
        GPU_TESTFUNC depthFunc=(attr&(1u<<14))?GPU_LEQUAL:(sDepthMapExact?GPU_LEQUAL:GPU_LESS);
        if(textured){
            C3D_Tex *tex=get_texture(g->tex,g->pltt);
            if(!tex)textured=0;
            else bind_tex(tex);
        }
        if(sFx.on)fx_combiner(attr,textured);
        else set_combiner(attr,textured);
        batch_stereo(attr);
        batch_fog(attr);
        fx_stencil_test(true,GPU_ALWAYS,0xFF,0xFF,0xFF);
        fx_stencil_op(GPU_STENCIL_KEEP,GPU_STENCIL_KEEP,GPU_STENCIL_REPLACE);
        fx_alpha_test(true,GPU_GREATER,0);
        fx_alpha_blend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ZERO,GPU_ONE,GPU_ZERO);
        fx_depth_test(true,depthFunc,GPU_WRITE_ALL);
        if(!room_for_draw())break;
        draw_elements((int)g->icount,sGpuIdx[sGpuPathSlot]+g->ifirst);
    }
    batch_stereo(0);
    C3Di_UpdateContext();
    sDirectHeld=0;
}

static int pica_render(const NitroGx3dScene *scene, unsigned *dropped);
int NitroPort_PicaRender(const NitroGx3dScene *scene, unsigned *dropped)
{
    u64 t0=svcGetSystemTick();
    int r=pica_render(scene,dropped);
    sRenderTicks+=svcGetSystemTick()-t0;
    return r;
}
static int pica_render(const NitroGx3dScene *scene, unsigned *dropped)
{
    if(!sPrepOnly)flight_apply();
    u64 t0=svcGetSystemTick(),t1=0,t2;
    size_t count,nbatches=0,b;
    unsigned lost=0;
    C3D_BufInfo *buffers;
    int slot,image,blend,edging;
    NitroGx3dGpuVertex *verts;
    unsigned idBatches=0; /* opaque batches drawn again for their IDs */
    u32 idGroups=0;       /* their IDs' groups of 8 */
    C3D_RenderTarget *drawTarget;   /* sTarget, or this eye's 2x texture */
    int r2x=-1;
    int idBox[4]={1<<20,1<<20,-(1<<20),-(1<<20)};   /* and the DS pixels of those not the rear plane's ID: x0 y0 x1 y1 */
    int idPassOn;         /* the IDs drawn by a second pass ("idpass 1") */
    int gpuEdging;        /* the outlines drawn by the GPU (gpu_edges), not the CPU */
    u32 clear,clearColor;
    NitroGx3dEdgeSetup edges;
    static unsigned sLogged;
    /* PORT_GPU_PROFILE: the preparation's steps timed, every 64 scenes
     * ([pprep]/[pprep2] lines). */
    static int sProfile=-1;
    static u64 sPrT0,sPrT1,sPrT2,sPrT3,sPrTb,sPrTn;
    /* (the profiled scene at the highest priority: its own, to go back to;
     * put back here too, should a scene end before the [pprep2] line) */
    static s32 sProfPrio;
    static int sProfBoosted;
    if(sProfBoosted){
        svcSetThreadPriority(CUR_THREAD_HANDLE,sProfPrio);
        sProfBoosted=0;
    }
    /* (=0 turns it off: it was on whenever the line was there, =0 too) */
    if(sProfile<0)sProfile=getenv("PORT_GPU_PROFILE")!=NULL && atoi(getenv("PORT_GPU_PROFILE"))!=0;
    if(dropped)*dropped=scene ? scene->dropped : 0;
    if(!scene)return -1;
    if((sLogged++&0x3Fu)==0){
        NitroPort_Log("[pica] scene %u tris, %u batches, %u dropped", scene->count,
                      (unsigned)(scene->count ? 1 : 0), scene->dropped);
        NitroPort_Log("[pica] vramcnt %02lx%02lx%02lx%02lx %02lx%02lx%02lx %02lx%02lx%02lx%02lx",
                      (unsigned long)NitroPort_IoReg[0x240],(unsigned long)NitroPort_IoReg[0x241],
                      (unsigned long)NitroPort_IoReg[0x242],(unsigned long)NitroPort_IoReg[0x243],
                      (unsigned long)NitroPort_IoReg[0x244],(unsigned long)NitroPort_IoReg[0x245],
                      (unsigned long)NitroPort_IoReg[0x246],(unsigned long)NitroPort_IoReg[0x247],
                      (unsigned long)NitroPort_IoReg[0x248],(unsigned long)NitroPort_IoReg[0x249],
                      (unsigned long)NitroPort_IoReg[0x24A],(unsigned long)NitroPort_IoReg[0x24B]);
    }
    scene_registers(scene);
    /* (the DS's size target only when it's drawn into: with the 3D at
     * twice the size there was no VRAM left for it, and no 3D at all) */
    if(!sTarget && !(sScene2xCount && __atomic_load_n(&sScene2xOn,__ATOMIC_RELAXED))){
        static int failed;
        if(failed)return -1;
        sTarget=C3D_RenderTargetCreate(GX3D_W,GX3D_H,GPU_RB_RGBA8,GPU_RB_DEPTH24_STENCIL8);
        if(!sTarget){
            failed=1;
            NitroPort_Log("[gx3d] no VRAM for the classic display's render target: no 3D");
            return -1;
        }
        /* (self-test, once) the clear colour's byte order: clear to a known
         * colour, read a pixel back, log it. */
        {
            static int tested;
            if(!tested && sScale3d==1){
                u32 probe=0x80FF0000u;   /* 0xRRGGBBAA: R 0x80, G 0xFF, B 0, A 0 */
                tested=1;
                if(C3D_FrameBegin(0) && C3D_FrameDrawOn(sTarget)){
                    C3D_RenderTargetClear(sTarget,C3D_CLEAR_ALL,probe,0xFFFFFFFFu);
                    C3D_FrameEnd(GX_CMDLIST_FLUSH);
                    pica_flush(sImages[0],(u32)IMAGE_BYTES);
                    C3D_SyncDisplayTransfer((u32*)sTarget->frameBuf.colorBuf,
                         GX_BUFFER_DIM(GX3D_W,GX3D_H),sImages[0],
                         GX_BUFFER_DIM(GX3D_W,GX3D_H),GX3D_TRANSFER_FLAGS);
                    pica_invalidate(sImages[0],(u32)IMAGE_BYTES);
                    NitroPort_Log("[gx3d] clear probe %08lx read back %08lx %08lx",
                                  (unsigned long)probe,(unsigned long)sImages[0][0],
                                  (unsigned long)sImages[0][1]);
                }
            }
        }
        /* (self-test, once) the PICA's depth pipeline: three triangles with
         * known z/w and w, drawn in Z-buffer mode with the viewport scale
         * +1 and offset +1, their stored depths read back and logged as
         * [gx3d] ztest lines. The pattern tells what the depth buffer holds
         * for a known z' = z/w + 1 (z' * 2^24, or (z' + 1) / 2 * 2^24), and
         * whether z/w is interpolated linearly or perspective-corrected:
         * T1 has w constant (z/w = -0.25; both interpolations agree), T2
         * z/w constant -0.5 with w varying (both agree again), T3 z
         * constant -1 with w varying (they disagree: linearly z' = 1 -
         * I(1/w), perspective-correct z' = 1 - 1/I(w)). The CPU-matching
         * depth mapping (the W-buffer scenes' integer iz cells) is built on
         * what this shows. */
        {
            static int tested;
            if(!tested && sVertices[0] && sScale3d==1){
                /* (in linear memory, as all the GPU reads must be: from a
                 * static array the console's GPU fetched from address 0 and
                 * hung, and with it this thread and every scene after;
                 * Azahar doesn't mind. The first scene's buffer, unused yet.) */
                NitroGx3dGpuVertex *v=sVertices[0];
                static const float t1[3][4]={{8,8,-1,4},{16,8,-1,4},{8,16,-1,4}};
                static const float t2[3][4]={{20,20,-1,2},{28,20,-2,4},{20,28,-4,8}};
                static const float t3[3][4]={{30,30,-1,2},{38,30,-1,4},{30,38,-1,8}};
                unsigned i;
                tested=1;
                for(i=0;i<9;i++){
                    const float *p=i<3?t1[i]:i<6?t2[i-3]:t3[i-6];
                    float w=p[3];
                    memset(&v[i],0,sizeof(v[i]));
                    v[i].position[0]=(p[0]/128.0f-1.0f)*w;
                    v[i].position[1]=(1.0f-p[1]/96.0f)*w;
                    v[i].position[2]=p[2];
                    v[i].position[3]=w;
                    v[i].color[0]=v[i].color[1]=v[i].color[2]=v[i].color[3]=255;
                }
                if(C3D_FrameBegin(0) && C3D_FrameDrawOn(sTarget)){
                    C3D_Mtx identity;
                    Mtx_Identity(&identity);
                    NitroPort_PicaSetView(&identity,0.0f,1.0f);
                    C3D_DepthMap(true,1.0f,1.0f);
                    C3D_BindProgram(&sProgram);
                    NitroPort_PicaBindVertices(v);
                    pica_flush(v,(u32)(9u*sizeof(*v)));
                    C3D_CullFace(GPU_CULL_NONE);
                    C3D_AlphaTest(true,GPU_GREATER,0);
                    C3D_AlphaBlend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ZERO,
                                   GPU_ONE,GPU_ZERO);
                    C3D_DepthTest(true,GPU_ALWAYS,GPU_WRITE_ALL);
                    C3D_RenderTargetClear(sTarget,C3D_CLEAR_ALL,0xFF000000u,0xFFFFFFFFu);
                    draw_arrays(0,9);
                    C3D_FrameEnd(GX_CMDLIST_FLUSH);
                    pica_flush(sDepthIds[0],(u32)IMAGE_BYTES);
                    C3D_SyncDisplayTransfer((u32*)sTarget->frameBuf.depthBuf,
                         GX_BUFFER_DIM(GX3D_W,GX3D_H),sDepthIds[0],
                         GX_BUFFER_DIM(GX3D_W,GX3D_H),GX3D_TRANSFER_FLAGS);
                    pica_invalidate(sDepthIds[0],(u32)IMAGE_BYTES);
                    pica_flush(sImages[0],(u32)IMAGE_BYTES);
                    C3D_SyncDisplayTransfer((u32*)sTarget->frameBuf.colorBuf,
                         GX_BUFFER_DIM(GX3D_W,GX3D_H),sImages[0],
                         GX_BUFFER_DIM(GX3D_W,GX3D_H),GX3D_TRANSFER_FLAGS);
                    pica_invalidate(sImages[0],(u32)IMAGE_BYTES);
                    {
                        u32 depths=0,colors=0,i;
                        for(i=0;i<GX3D_W*GX3D_H;i++){
                            depths+=((sDepthIds[0][i]&0xFFFFFFu)!=0xFFFFFFu);
                            colors+=((sImages[0][i]&0xFFFFFF00u)!=0);
                        }
                        NitroPort_Log("[gx3d] ztest 10,10=%08lx 20,20=%08lx 30,30=%08lx (clear %08lx), %u depth, %u colour pixels",
                                      (unsigned long)(sDepthIds[0][10*GX3D_W+10]&0xFFFFFFu),
                                      (unsigned long)(sDepthIds[0][20*GX3D_W+20]&0xFFFFFFu),
                                      (unsigned long)(sDepthIds[0][30*GX3D_W+30]&0xFFFFFFu),
                                      (unsigned long)(sDepthIds[0][0]&0xFFFFFFu),depths,colors);
                    }
                }
            }
        }
    }
    if(!sPrepOnly && sPrep.valid && sPrep.scene==scene && sPrep.serial==scene->serial){
        /* (prepared already: NitroPort_PicaPrepare) */
        slot=sPrep.slot;
        verts=sVertices[slot];
        count=sPrep.count;
        nbatches=sPrep.nbatches;
        lost=sPrep.lost;
        if(dropped)*dropped+=lost;
        sPrep.valid=0;
        sPrepUsed++;
        sPrT1=svcGetSystemTick();   /* (the [gpuprep] setup from here; its build and depths the prepare's) */
        goto prepared;
    }
    if(sAsync.state!=0 && sAsync.scene==scene && sAsync.serial==scene->serial){
        /* (prepared on core 1: NitroPort_PicaPrepare) */
        u64 w0=svcGetSystemTick();
        while(__atomic_load_n(&sAsync.state,__ATOMIC_ACQUIRE)!=2)LightEvent_Wait(&sAsyncDone);
        if(svcGetSystemTick()-w0>SYSCLOCK_ARM11/20000u){
            sAsyncWaits++;
            sAsyncWaitTicks+=svcGetSystemTick()-w0;
        }
        sAsyncWorkTicks+=sAsync.ticks;
        slot=sAsync.slot;
        verts=sVertices[slot];
        count=sAsync.count;
        nbatches=sAsync.nbatches;
        lost=sAsync.lost;
        if(dropped)*dropped+=lost;
        memcpy(sBatches,sAsync.batches,nbatches*sizeof(sBatches[0]));
        sDepthA=sAsync.dout.a;
        sDepthK=sAsync.dout.k;
        sFogCapOn=sAsync.dout.capOn;
        if(sAsync.dout.capOn)sFogCap=sAsync.dout.cap;
        sDepthMapExact=0;
        sFrame++;
        __atomic_store_n(&sAsync.state,0,__ATOMIC_RELEASE);
        sAsyncUsed++;
        sPrT0=sPrTb=sPrTn=svcGetSystemTick();
        sPrep.valid=0;
        goto async_prepared;
    }
    sPrep.valid=0;
    slot=sBuffer;
    sBuffer=(sBuffer+1)%VERT_BUFS;
    sFrame++;
    {
        if(sProfile && (sFrame&63u)==0){
            uint64_t t[7];
            const u64 us=SYSCLOCK_ARM11/1000000;

            /* (this scene's preparing, up to the [pprep2] line, at the
             * program's highest priority: on its own CPU time, not the
             * waits behind the game's and the geometry's threads that its
             * own priority has it in, which made a step 1.5 ms one scene
             * and 83 the next as an Old 3DS, 2026-12-11) */
            if(!sProfBoosted && R_SUCCEEDED(svcGetThreadPriority(&sProfPrio,CUR_THREAD_HANDLE)) &&
               R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE,0x18)))
                sProfBoosted=1;
            NitroPort_Gx3dProfileBatches(scene,sVertices[slot],NITRO_GX3D_PICA_MAX_VERTICES,
                                         svcGetSystemTick,t);
            /* (integers: a double first in a log line prints garbage on a
             * stack 4 mod 8) */
            NitroPort_Log("[pprep] %u tris, us: order %lu, states %lu, sprites %lu, edges %lu, vertices %lu; "
                          "plan %lu, the whole build here %lu (%s)",
                          (unsigned)scene->count,(unsigned long)(t[0]/us),(unsigned long)(t[1]/us),
                          (unsigned long)(t[2]/us),(unsigned long)(t[3]/us),(unsigned long)(t[4]/us),
                          (unsigned long)(t[5]/us),(unsigned long)(t[6]/us),
                          sProfBoosted?"at the highest priority":"at its own priority");
        }
    }
    sPrT0=svcGetSystemTick();
    {
        u64 h0=svcGetSystemTick();
        verts=sVertices[slot];
        count=build_scene(scene,verts,sVertexDepth,sBatches,MAX_BATCHES,&nbatches,&lost);
        if((sFrame&63u)==1u){
            /* (how many of the opaque batches share their state with one
             * before: the draws a reorder of them would save) */
            size_t i,j,opaque=0,distinct=0,trans=0;
            for(i=0;i<nbatches;i++){
                const NitroGx3dBatch *bi=&sBatches[i];
                if(bi->translucent){trans++;continue;}
                opaque++;
                for(j=0;j<i;j++){
                    const NitroGx3dBatch *bj=&sBatches[j];
                    if(!bj->translucent && bj->texture_param==bi->texture_param && bj->palette_base==bi->palette_base &&
                       bj->polygon_attr==bi->polygon_attr)break;
                }
                if(j==i)distinct++;
            }
            if(sGpuPathScenes){
                extern uint32_t NitroPort_Gx3dGpuStats[4];
                NitroPort_Log("[gpupath] scenes with the GPU's own transform %lu, %lu draws, %lu triangles in all "
                              "(this scene's %u draws); left out %lu; the geometry's runs on it %lu, not %lu, "
                              "its vertices %lu",
                              (unsigned long)sGpuPathScenes,(unsigned long)sGpuPathDraws,(unsigned long)sGpuPathTris,
                              sGpuPathN,(unsigned long)sGpuPathLeftOut,(unsigned long)NitroPort_Gx3dGpuStats[0],
                              (unsigned long)NitroPort_Gx3dGpuStats[1],(unsigned long)NitroPort_Gx3dGpuStats[2]);
            }
            NitroPort_Log("[batches] %u triangles: %u opaque batches (%u states), %u translucent; composes %lu, "
                          "with the front 2D %lu; textures in VRAM %lu bytes (%lu made; copies %lu waited for, "
                          "%lu queued), %lu bytes in all, VRAM free %lu; scenes recorded before their frame %lu, prepared ahead %lu; on core 1 %lu (waited for %lu "
                          "times, %lu us; its work %lu us a scene)",
                          (unsigned)scene->count,(unsigned)opaque,(unsigned)distinct,(unsigned)trans,
                          (unsigned long)sComposeEyes,(unsigned long)sComposeOverPasses,(unsigned long)sTexVramBytes,
                          (unsigned long)sTexVramMade,(unsigned long)sTexCopiesSync,(unsigned long)sTexCopiesQueued,
                          (unsigned long)sTextureBytes,(unsigned long)vramSpaceFree(),(unsigned long)sPreScenes,
                          (unsigned long)sPrepUsed,(unsigned long)sAsyncUsed,(unsigned long)sAsyncWaits,
                          (unsigned long)(sAsyncWaitTicks/(SYSCLOCK_ARM11/1000000u)),
                          (unsigned long)(sAsyncUsed?sAsyncWorkTicks/sAsyncUsed/(SYSCLOCK_ARM11/1000000u):0u));
        }
        NitroPort_PicaHereTicks+=svcGetSystemTick()-h0;
        NitroPort_PicaHereTris+=scene->count;
    }
    if(dropped)*dropped+=lost;
    present_poll();
    sPrTb=svcGetSystemTick();
    {
        int exact=((scene->swap_param&2u)!=0) &&
                   (!(scene->disp3dcnt&0x80u) || (scene->disp3dcnt&0x40u));

        /* The unfogged W-buffered scenes' depth is -1/W evaluated as a
         * screen plane (the batch build): affine in screen space like a
         * Z-buffer's z/w, so it takes the Z-buffer mapping below and the
         * LESS test, the first-drawn polygon keeping a tie as on the DS.
         * (Their depth was the CPU rasterizer's integer iz, 1/W x 2^18:
         * at the title's W of ~20000 a dozen levels for all of Kyurem,
         * and the body overwrote the ice plates in front of it.) */
        size_t extra=0;

        /* (the GPU path's vertices after the CPU's, their depths with them:
         * spread over the scene's range as theirs are) */
        sGpuPathN=0;
        if(gpu_path_wanted(scene,slot)){
            float lo=sBuildRangeOk?sBuildLo:3.0e38f,hi=sBuildRangeOk?sBuildHi:-3.0e38f;
            extra=gpu_path_prepare(scene,slot,verts,count,sVertexDepth,&lo,&hi);
            if(sBuildRangeOk){sBuildLo=lo;sBuildHi=hi;}
        }
        {
            u64 ta=svcGetSystemTick(),tb,tc;
            sPrepDepthPart[0]+=ta-sPrTb;   /* (the GPU path's vertices) */
            if(extra){sRowsIdx=sGpuIdx[slot];sRowsIdxN=sGpuPathIdxN;}
            sRowsTicks=0;
            normalize_depth(verts,count,extra,exact?(scene->swap_param&~2u):scene->swap_param,
                            scene->screen_height,1,0);
            tb=svcGetSystemTick();
            sPrepDepthPart[1]+=sRowsTicks;          /* (the taller view's fog cap: ds_rows_farthest) */
            sPrepDepthPart[2]+=tb-ta-sRowsTicks;    /* (the depths spread) */
            sRowsIdx=NULL;
            sDepthMapExact=0;
            if(extra)pica_flush(verts+count,(u32)(extra*sizeof(*verts)));
            tc=svcGetSystemTick();
            sPrepDepthPart[3]+=tc-tb;               /* (the GPU path's vertices flushed) */
        }
    }
    sPrTn=svcGetSystemTick();

async_prepared:
    setup_fog();
    NitroPort_Gx3dMapTextureBanks(&sBanks);
    present_poll();
    sPrT1=svcGetSystemTick();
    if(sPrepOnly){
        sPrep.scene=scene;
        sPrep.serial=scene->serial;
        sPrep.slot=slot;
        sPrep.count=count;
        sPrep.nbatches=nbatches;
        sPrep.lost=lost;
        sPrep.valid=1;
        return 0;
    }
prepared:
    /* PORT_GPU_BATCHLOG: each new scene's batches logged, 24 scenes at
     * most. */
    if(sBatchLog && sBatchLogScenes<24u && scene->serial!=sBatchLogSerial){
        sBatchLogSerial=scene->serial;
        sBatchLogScenes++;
        log_batches(scene->serial,verts,sBatches,nbatches,scene->disp3dcnt);
    }
    /* CLEAR_COLOR: RGB555, alpha in bits 16-20 (alpha 0 leaves BG0
     * see-through where nothing is drawn). CLEAR_DEPTH is nearly always
     * the far plane; the target clears to the maximum depth. */
    clear=io32(0x350);
    clearColor=(widen5(clear&31u)<<24)|(widen5((clear>>5)&31u)<<16)|
               (widen5((clear>>10)&31u)<<8)|widen5((clear>>16)&31u);
    /* A see-through background clears to black: translucent polygons
     * blended onto it come out premultiplied, which publishing undoes
     * (the DS writes their colour unblended where alpha is 0). */
    if(!((clear>>16)&31u))clearColor=0;
    else{
        uint16_t c=fog_rear((uint16_t)(clear&0x7FFFu));
        clearColor=(widen5(c&31u)<<24)|(widen5((c>>5)&31u)<<16)|
                   (widen5((c>>10)&31u)<<8)|widen5((clear>>16)&31u);
    }
    /* DISP3DCNT bit 3: alpha blending. */
    blend=(sDisp3d&8u)!=0;
    /* Bit 5: edge marking. The rear plane is at the depth this target is
     * cleared to, the farthest. */
    scene_edge_setup(&edges);
    edges.clearDepth=0xFFFFFFu;
    edging=edges.enabled && sEdgeMarking && sScale3d==1;
    gpuEdging=edging && gpu_edges_init() && __atomic_load_n(&sGpuEdges,__ATOMIC_RELAXED);
    /* Waits for the GPU to finish the previous frame (it has: this thread
     * waited for its transfer). No SYNCDRAW: that waits for a V-blank of
     * both screens, and this image isn't shown by itself; the 2D drawer
     * shows it at its own pace. */
    {
    /* (both eyes with the slider up: the same commands drawn twice, each
     * eye's shift in the vertex shader, into images of their own) */
    const int eyes=sEyeStrength!=0.0f?2:1;
    /* (the 3D into the screens: the scene recorded, not drawn; while the
     * GPU composes, without outlines) */
    const int dmode=__atomic_load_n(&sDirectOn,__ATOMIC_RELAXED) && !edging && !gpuEdging && sScene2xCount &&
                    sRingSize==256 && !sProfOn && !__atomic_load_n(&sReadBackWanted,__ATOMIC_RELAXED) && !sAbDepthRead;
    D3dRec *rec=NULL;
    int eye,eyeImage[2]={-1,-1},queued,unread=0,allUnread=1;
    u32 replayWords=0;
    int replayFrom=0;
    u64 eyeT=0;
    /* (both eyes in one citro3d frame: the second eye's commands recorded
     * while the GPU still draws the first's, not after a wait for it at
     * its own C3D_FrameBegin, ~5 ms a stereo scene. Each eye has its own
     * ring target, drawn on in turn (C3D_FrameDrawOn; its clear queued
     * before the frame's commands, as the first's). Only when neither eye
     * is read back: a transfer reading a target inside a frame hung the
     * console's GPU. "eyemerge 0", a debug command: a frame an eye) */
    const int merge=eyes==2 && !dmode && __atomic_load_n(&sEyeMerge,__ATOMIC_RELAXED) && !edging && !gpuEdging &&
                    !sAbDepthRead && !sProfOn && sScene2xCount &&
                    __atomic_load_n(&sScene2xOn,__ATOMIC_RELAXED) &&
                    !__atomic_load_n(&sQueuedReadback,__ATOMIC_RELAXED) &&
                    !__atomic_load_n(&sReadBackWanted,__ATOMIC_RELAXED);
    if(merge)sEyeMerged++;
    if(!sPreBuf)sPreBuf=malloc(PRE_WORDS*sizeof(u32));
    /* (frames in flight: this scene's own frames, begun before its textures
     * are made; not for the debug paths, which use citro3d's) */
    const int flightScene=sFlight && !dmode && !edging && !gpuEdging && !sProfOn && !sAbDepthRead &&
                          !__atomic_load_n(&sQueuedReadback,__ATOMIC_RELAXED);
    const int pre=!sFlight && sPreBuf && __atomic_load_n(&sPreRecord,__ATOMIC_RELAXED) && !dmode && !edging && !gpuEdging &&
                  !sProfOn && nbatches>=2 && !__atomic_load_n(&sSceneScissor,__ATOMIC_RELAXED) &&
                  !__atomic_load_n(&sIdPass,__ATOMIC_RELAXED) && sGpuExp==0;
    int preOpened=0;
    if(pre)sPreScenes++;
    if(flightScene){
        u64 fb0=svcGetSystemTick(),d;
        flight_begin();
        sSceneFrameOpen=1;
        d=svcGetSystemTick()-fb0;
        sEyeT[0][0]+=d;
        NitroPort_SceneBeginTicks+=d;
        NitroPort_SceneBegins++;
        if(d>NitroPort_SceneBeginMax)NitroPort_SceneBeginMax=d;
    }
    sSetupMark[0]=svcGetSystemTick();   /* (the [gpuprep] line's setup parts: the textures from here) */
    if(__atomic_load_n(&sTexEarly,__ATOMIC_RELAXED)){
        /* The scene's textures converted (or found unchanged) now, before
         * the wait for the GPU, not in the batches' loop after it: while the
         * GPU still draws the frame before (a present, which reads none of
         * them). The loop then finds each made this scene. */
        u64 te=svcGetSystemTick();
        for(b=0;b<nbatches;b++){
            const NitroGx3dBatch *batch=&sBatches[b];
            if(batch->texture_param && !(sSkipTex && batch->texture_param==sSkipTex))
                (void)get_texture(batch->texture_param,batch->palette_base);
        }
        /* (and the GPU path's draws': theirs made in their draw, after the
         * frame began, were used before their copy to VRAM had gone through,
         * the texture as it was before: a cliff and a sign lighter and
         * darker from one scene to the next, 2026-12-11) */
        if(sGpuPathSerial==scene->serial){
            unsigned d;
            for(d=0;d<sGpuPathN;d++){
                if(sGpuPath[d].tex && !(sSkipTex && sGpuPath[d].tex==sSkipTex))
                    (void)get_texture(sGpuPath[d].tex,sGpuPath[d].pltt);
            }
        }
        sTexEarlyTicks+=svcGetSystemTick()-te;
    }
    sSetupMark[1]=svcGetSystemTick();   /* (the frame's begin from here) */
    if(dmode){
        rec=&sD3d[sD3dNext];
        sD3dNext=(sD3dNext+1)%D3D_RECS;
        rec->count=0;
        rec->tag[0]=rec->tag[1]=NULL;
        if(!rec->words)rec->words=malloc(REPLAY_WORDS*sizeof(u32));
        rec->verts=verts;
        rec->fogOn=sFogOn;
        rec->fogLut=sFogLut;
        rec->fogColor=sFogColor;
        rec->clearColor=clearColor;
        rec->eyes=eyes;
        rec->strength=sEyeStrength;
        rec->convergence=sEyeConvergence;
    }
    for(eye=0;eye<eyes;eye++){
    if(dmode && eye==1 && rec && rec->count){
        /* (the right eye: the same recording, its own tag and ring slot) */
        r2x=scene2x_next_slot();
        for(image=0;image<IMAGE_SLOTS-1;image++)
            if(!NitroPort_Gx3dRawInUse(sImages[image]) && image!=eyeImage[0])break;
        sScene2xImage[r2x]=sImages[image];
        sScene2xWide[r2x]=(u16)(scene->screen_width>256u?scene->screen_width:0u);
        sScene2xDrawn[r2x]=0;
        sScene2xSeq[r2x]=++sScene2xSeqNext;
        sScene2xEye[r2x]=1;
        rec->tag[1]=sImages[image];
        sLastImage=sImages[image];
        eyeImage[1]=image;
        continue;
    }
    NITRO_WHERE(3,"gpu: C3D_FrameBegin");
    if(merge && eye==1)eyeT=svcGetSystemTick();   /* (in the first's frame) */
    else if(pre && eye==0){
        /* (recorded aside; the frame begun before its last batch) */
        GPUCMD_SetBuffer(sPreBuf,PRE_WORDS,0);
        eyeT=svcGetSystemTick();
    }else if(flightScene){
        /* (the first eye's frame begun above; the second's, not merged,
         * its own) */
        if(eye==1){
            flight_begin();
            sSceneFrameOpen=1;
        }
        eyeT=svcGetSystemTick();
    }else{
        /* (the scene's wait for the GPU: the present queued before it) */
        u64 fb0=svcGetSystemTick();
        int began=C3D_FrameBegin(0);
        if(began){
            gpu_time_note(0);
            tex_staging_reset();
            sSceneFrameOpen=1;
        }
        u64 d=svcGetSystemTick()-fb0;
        sEyeT[eye][0]+=d;
        eyeT=svcGetSystemTick();
        NitroPort_SceneBeginTicks+=d;
        NitroPort_SceneBegins++;
        if(d>NitroPort_SceneBeginMax)NitroPort_SceneBeginMax=d;
        if(!began)return -1;
    }
    NITRO_WHERE(3,"gpu: building the frame");
    if(eye==0)sSetupMark[2]=svcGetSystemTick();   /* (the frame's building from here) */
    /* Schedule the framebuffer's clear BEFORE drawing on it. */
    /* Depth24/stencil8 memory layout varies by byte packing; fill all
     * bits so the 24-bit depth is unambiguously the maximum (1.0). */
    if(sScene2xCount && __atomic_load_n(&sScene2xOn,__ATOMIC_RELAXED)){
        /* (this eye's 2x texture: not the tag of the image it had any more) */
        r2x=scene2x_next_slot();
        sScene2xImage[r2x]=NULL;
        drawTarget=sScene2xT[r2x];
    }else{
        r2x=-1;
        drawTarget=sTarget;
    }
    prof_begin(drawTarget);
    prof_mark(0,"empty");
    if(!(pre && eye==0)){
        C3D_RenderTargetClear(drawTarget,C3D_CLEAR_ALL,clearColor,0xFFFFFFFFu);
        if(!frame_draw_on(drawTarget)){
            C3D_FrameEnd(0);
            sSceneFrameOpen=0;
            return -1;
        }
    }
    prof_mark(1,"clear");
    C3D_BindProgram(&sProgram);
    fog_begin();
    sBoundTexKnown=0;
    {
        /* The DS's clip space is the whole target (a 2x texture's first 384
         * rows: y to 0.75 y + 0.25 w, the top at the memory's start) */
        C3D_Mtx identity;
        Mtx_Identity(&identity);
        if(r2x>=0){
            identity.r[1].y=sRingViewFrac;
            identity.r[1].w=1.0f-sRingViewFrac;
        }
        NitroPort_PicaSetView(&identity,eyes==2?(eye?sEyeStrength:-sEyeStrength):0.0f,
                              eyes==2?sEyeConvergence:1.0f);
    }
    NitroPort_PicaBindVertices(verts);
    buffers=C3D_GetBufInfo();
    (void)buffers;
    C3D_CullFace(GPU_CULL_NONE);
    /* One depth map for every scene class: normalize_depth() spreads each
       W-buffer over its own range now, so plain -z/w puts larger W farther back,
       matching both the DS's own ordering and the CPU rasterizer's reference.
       See its comment for why keeping raw "exact iz" cells broke distant shots
       such as this title screen's Kyurem layer ordering. */
    C3D_DepthMap(true, sDepthMapExact ? 1.0f : -1.0f, sDepthMapExact ? 1.0f : 0.0f);
    /* Texels and polygons with alpha 0 are never drawn on the DS. */
    C3D_AlphaTest(true,GPU_GREATER,0);
    if(count && !(eye==1 && eyeImage[0]>=0)){
        /* (once a scene: the second eye's are the first's, flushed) */
        pica_flush(verts,
                        (u32)(count*sizeof(NitroGx3dGpuVertex)));
    }
    sPrT2=svcGetSystemTick();
    if(eye==0){
        if(sSetupMark[0]>=sPrT1 && sSetupMark[1]>=sSetupMark[0] && sSetupMark[2]>=sSetupMark[1] && sPrT2>=sSetupMark[2]){
            sPrepSetupPart[0]+=sSetupMark[0]-sPrT1;
            sPrepSetupPart[1]+=sSetupMark[1]-sSetupMark[0];
            sPrepSetupPart[2]+=sSetupMark[2]-sSetupMark[1];
            sPrepSetupPart[3]+=sPrT2-sSetupMark[2];
            sPrepSetupN++;
        }
        sPrepSum[0]+=sPrTb-sPrT0;
        sPrepSum[1]+=sPrTn-sPrTb;
        sPrepSum[2]+=sPrT1-sPrTn;
        sPrepSum[3]+=sPrT2-sPrT1;
        sPrepN++;
    }
    if(!(eye==1 && replayWords)){
        /* (the second eye replayed: the first's, the batches the same) */
        idBatches=0;
        idGroups=0;
        idBox[0]=idBox[1]=1<<20;idBox[2]=idBox[3]=-(1<<20);
    }
    idPassOn=__atomic_load_n(&sIdPass,__ATOMIC_RELAXED);
    /* Both eyes draw the same commands, the stereo shift in a uniform set
     * before them: the second eye's are the first's, copied into its frame
     * (replay), not built again (~2.5 ms of this thread a scene, slider up).
     * Everything pending (the target, the view and its shift) is put in the
     * command list first, so the copy has only the batches' own. A command
     * list split during the first (a transfer in the frame) builds the
     * second as before. "replay 0", a debug command: built twice. */
    /* ("scenescissor N", a debug command: the scene's draws cut to an N x N
     * corner: what its pixels cost against its draws) */
    if(__atomic_load_n(&sSceneScissor,__ATOMIC_RELAXED))
        C3D_SetScissor(GPU_SCISSOR_NORMAL,0,0,(u32)sSceneScissor,(u32)sSceneScissor);
    C3Di_UpdateContext();
    /* (an Old 3DS: the GPU path's draws first; not recorded for the
     * presents, the direct mode's: never on there) */
    if(!dmode)gpu_path_draw(scene);
    u64 bpT0=svcGetSystemTick();   /* (the batches' parts: the GPU path's draws before here) */
    {
    int bFrom=0;
    u32 *recBuf,recAt,lastAt=0;
    int flatSeen=0;   /* (a batch drawn without the eyes' shift, batch_stereo) */
    if(eye==1 && replayWords){
        /* (all but the last batch copied; the last drawn through citro3d,
         * so its frame has a draw of its own: with none, the console's GPU
         * hung at the first such scene, its queue waited for forever, and
         * the hang outlived the program; the emulator didn't mind) */
        GPUCMD_AddRawCommands(sReplay,replayWords);
        sReplays++;
        bFrom=replayFrom;
        sBoundTexKnown=0;
        sFogMode=-1;
    }
    recBuf=gpuCmdBuf;
    recAt=gpuCmdBufOffset;
    fx_reset();
    u64 restAt=0;
    for(b=bFrom;b<=nbatches;b++){
        if(pre && eye==0 && !preOpened && (b==nbatches-1 || b==nbatches)){
            /* (the frame begun, its target bound, the recording copied in;
             * then the last batch, all its state put out again) */
            u32 preWords=gpuCmdBufOffset;
            u64 fb0=svcGetSystemTick(),d;
            int began;
            sEyeT[0][1]+=fb0-eyeT;
            lastAt=preWords;
            preOpened=1;
            began=C3D_FrameBegin(0);
            if(began){
                gpu_time_note(0);
                tex_staging_reset();
                sSceneFrameOpen=1;
            }
            d=svcGetSystemTick()-fb0;
            sEyeT[0][0]+=d;
            eyeT=svcGetSystemTick();
            NitroPort_SceneBeginTicks+=d;
            NitroPort_SceneBegins++;
            if(d>NitroPort_SceneBeginMax)NitroPort_SceneBeginMax=d;
            if(!began)return -1;
            C3D_RenderTargetClear(drawTarget,C3D_CLEAR_ALL,clearColor,0xFFFFFFFFu);
            if(!C3D_FrameDrawOn(drawTarget)){
                C3D_FrameEnd(0);
                sSceneFrameOpen=0;
                return -1;
            }
            C3Di_UpdateContext();
            {
                u64 pc0=svcGetSystemTick();
                GPUCMD_AddRawCommands(sPreBuf,preWords);
                sBatchPreCopy+=svcGetSystemTick()-pc0;
                sBatchPreWords+=preWords;
            }
            sBoundTexKnown=0;
            sFogMode=-1;
            fx_reset();
        }
        if(restAt){sBatchRest+=svcGetSystemTick()-restAt;sBatchRestN++;restAt=0;}
        if(b==nbatches)break;
        /* (the last batch through citro3d's own draw, always: a frame of
         * replayed draws alone hung the console's GPU, 2026-11-27) */
        sRawDrawOk=b<nbatches-1;
        if(b==nbatches-1 && !(pre && eye==0))lastAt=gpuCmdBufOffset;
        if(sGpuExp==2 && b>0 && b<nbatches-1)continue;   /* (the last drawn whole, below) */
        const NitroGx3dBatch *batch=&sBatches[b];
        int textured=batch->texture_param!=0 && !__atomic_load_n(&sNoTex,__ATOMIC_RELAXED);
        uint32_t attr=batch->polygon_attr;
        /* PORT_GPU_SKIPTEX: leave this texture's batches out. */
        if(sSkipTex && batch->texture_param==sSkipTex)continue;
        /* Attribute bit 14: draw where the depth is equal (decals on a
         * surface). The DS allows a small tolerance; LEQUAL is closest. */
        /* The exact-iz scenes' depths are the DS's own integer cells, of
         * which a whole scene holds only a few dozen: ties are common, and
         * the DS breaks them for the front-facing polygon (its w-buffer's
         * tolerance). The game draws front to back, so LEQUAL -- the later
         * (nearer) polygon wins the tie -- is the same break. */
        GPU_TESTFUNC depthFunc=(attr&(1u<<14))?GPU_LEQUAL:(sDepthMapExact?GPU_LEQUAL:GPU_LESS);
        u64 bt0=svcGetSystemTick(),bt1,bt2;
        if(textured){
            C3D_Tex *tex=get_texture(batch->texture_param,batch->palette_base);
            if(!tex){
                /* No memory for it: draw in vertex colour rather than
                 * with whatever texture was bound last. */
                textured=0;
            }else{
                bind_tex(tex);
            }
        }
        bt1=svcGetSystemTick();
        if(sGpuExp==4 && b>0){}
        else if(sFx.on)fx_combiner(attr,textured);
        else set_combiner(attr,textured);
        canopy_scale(batch);
        /* (not in the direct mode: its recording is replayed for each eye
         * with that eye's strength, and a flat batch's restore would carry
         * this eye's into the other's) */
        if(!dmode)batch_stereo(attr);
        flatSeen|=(attr&NITRO_GX3D_ATTR_STEREO_FLAT)!=0;
        if(!(sGpuExp==4 && b>0))batch_fog(attr);
        bt2=svcGetSystemTick();
        sBatchTex+=bt1-bt0;
        sBatchState+=bt2-bt1;
        if(eye==0)restAt=bt2;   /* (the batch's rest: from here to the next's start) */
        sLoopTexT+=bt1-bt0;
        sLoopStateT+=bt2-bt1;
        if(!room_for_draw()){
            if(pre && eye==0 && !preOpened){b=nbatches-1;continue;}   /* (the frame begun, the rest left out) */
            break;
        }
        u64 tailT0=svcGetSystemTick();
        /* The stencil buffer keeps the polygon ID of each pixel's last
         * translucent draw, plus 64 (edge marking puts opaque IDs, 0-63,
         * there afterwards), 0xFF after an opaque one (and cleared to
         * it): the DS doesn't draw a translucent pixel over a translucent
         * one of the same polygon ID. Opaque pixels set it to 0xFF. */
        {
            /* (its opaque pixels' ID, when the outlines want them and
             * the second draw doesn't write them) */
            u32 oid=sEdgeTest?((b*7u+1u)&63u):((attr>>24)&63u);
            int inl=edging && !idPassOn && (!batch->translucent || ((attr>>16)&31u)==31u);
            fx_stencil_test(true,GPU_ALWAYS,inl?(int)oid:0xFF,0xFF,0xFF);
            if(inl){
                idBatches++;
                idGroups|=1u<<(oid>>3);
                if(gpuEdging && oid!=edges.clearId)id_box_add(verts+batch->first,batch->count,idBox);
            }
        }
        fx_stencil_op(GPU_STENCIL_KEEP,GPU_STENCIL_KEEP,GPU_STENCIL_REPLACE);
        if(eye==0)sBatchTail[0]+=svcGetSystemTick()-tailT0;
        if(!batch->translucent){
            fx_alpha_test(true,GPU_GREATER,0);
            fx_alpha_blend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ZERO,
                           GPU_ONE,GPU_ZERO);
            fx_depth_test(true,depthFunc,GPU_WRITE_ALL);
            {
                u64 dt0=svcGetSystemTick();
                draw_arrays(sGpuExp==2 && b==0?0:(int)batch->first,sGpuExp==2 && b==0?(int)count:(int)batch->count);
                if(eye==0){sBatchTail[2]+=svcGetSystemTick()-dt0;sBatchTail[1]+=dt0-tailT0;}
            }
            continue;
        }
        /* Translucent pass. A pixel that ends up with alpha 31 counts as
         * opaque on the DS: drawn as is, and it writes depth. A polygon
         * of alpha 31 here is only translucent through its texture, so
         * draw its fully opaque texels first, like opaque polygons ... */
        u64 trT0=svcGetSystemTick(),trD=0;
        if(((attr>>16)&31u)==31u){
            fx_alpha_test(true,GPU_GREATER,254);
            fx_alpha_blend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ZERO,
                           GPU_ONE,GPU_ZERO);
            fx_depth_test(true,depthFunc,GPU_WRITE_ALL);
            {
                u64 d0=svcGetSystemTick();
                draw_arrays(sGpuExp==2 && b==0?0:(int)batch->first,sGpuExp==2 && b==0?(int)count:(int)batch->count);
                trD+=svcGetSystemTick()-d0;
            }
        }
        /* Alpha-0 texels aren't drawn at all (nor change the stencil). The
         * opaque texels drawn above fail the depth test this time. */
        fx_alpha_test(true,GPU_GREATER,0);
        fx_stencil_test(true,GPU_NOTEQUAL,(int)(64u|((attr>>24)&63u)),0xFF,0xFF);
        /* ... then the partly transparent ones. They blend when DISP3DCNT
         * says so, otherwise replace what's there, and write depth only
         * with polygon attribute bit 11. (Alpha-0 texels also reach this
         * second draw; blending leaves the pixel as it was.) */
        if(blend){
            fx_alpha_blend(GPU_BLEND_ADD,GPU_BLEND_ADD,
                           GPU_SRC_ALPHA,GPU_ONE_MINUS_SRC_ALPHA,
                           GPU_ONE,GPU_ONE_MINUS_SRC_ALPHA);
        }else{
            fx_alpha_blend(GPU_BLEND_ADD,GPU_BLEND_ADD,GPU_ONE,GPU_ZERO,
                           GPU_ONE,GPU_ZERO);
        }
        fx_depth_test(true,depthFunc,
                      (attr&(1u<<11))?GPU_WRITE_ALL:GPU_WRITE_COLOR);
        {
            u64 d0=svcGetSystemTick();
            draw_arrays(sGpuExp==2 && b==0?0:(int)batch->first,sGpuExp==2 && b==0?(int)count:(int)batch->count);
            trD+=svcGetSystemTick()-d0;
        }
        if(eye==0){sBatchTail[3]+=svcGetSystemTick()-trT0;sBatchTail[4]+=trD;sBatchTrN++;}
    }
    if(restAt){sBatchRest+=svcGetSystemTick()-restAt;sBatchRestN++;}
    batch_stereo(0);
    sRawDrawOk=0;
    if(dmode && rec){
        /* (recorded, and taken out of this frame: drawn by the presents) */
        if(gpuCmdBuf==recBuf && gpuCmdBufOffset>recAt && gpuCmdBufOffset-recAt<=REPLAY_WORDS && rec->words){
            rec->count=gpuCmdBufOffset-recAt;
            memcpy(rec->words,recBuf+recAt,rec->count*sizeof(u32));
            gpuCmdBufOffset=recAt;
            NitroPort_PicaDirectRecorded++;
        }
        d3d_dummy_draw();
    }
    if(!dmode && eyes==2 && eye==0 && __atomic_load_n(&sReplayOn,__ATOMIC_RELAXED) && (gpuCmdBuf==recBuf || preOpened) &&
       nbatches>=2 && !flatSeen &&   /* (a flat batch's strength 0 then this eye's again, in the words) */
       lastAt>recAt && lastAt-recAt<=REPLAY_WORDS && !idPassOn){
        replayWords=lastAt-recAt;
        replayFrom=(int)nbatches-1;
        memcpy(sReplay,recBuf+recAt,replayWords*sizeof(u32));
        sReplayWordSum+=replayWords;
        sReplayDraws+=(u32)nbatches-1u;
        {
            /* (once: the first draws' commands, to see what a draw costs
             * in words) */
            static int dumped;
            if(!dumped && replayWords>=256){
                char line[600];
                u32 k,w;
                dumped=1;
                for(k=0;k<256;k+=32){
                    size_t at=0;
                    for(w=k;w<k+32;w++)at+=(size_t)snprintf(line+at,sizeof(line)-at," %08lx",(unsigned long)sReplay[w]);
                    NitroPort_Log("[cmdwords] %3lu:%s",(unsigned long)k,line);
                }
            }
        }
    }
    }
    if(__atomic_load_n(&sSceneScissor,__ATOMIC_RELAXED))C3D_SetScissor(GPU_SCISSOR_DISABLE,0,0,0,0);
    u64 bpT1=svcGetSystemTick();   /* (the batches) */
    prof_mark(2,"draw");
    /* Edge marking needs each pixel's opaque polygon ID: the opaque
     * pixels drawn again (the same alpha tests), only where they're what
     * is in front (depth equal), writing their polygon ID to the stencil
     * buffer and nothing else. Under a translucent pixel the opaque one's
     * ID goes in too, as on the DS. */
    fog_mode(0);
    if(edging && idPassOn){
        for(b=0;b<nbatches;b++){
            const NitroGx3dBatch *batch=&sBatches[b];
            int textured=batch->texture_param!=0;
            uint32_t attr=batch->polygon_attr;
            /* Translucent batches have opaque pixels only at alpha 31:
             * their fully opaque texels. */
            if(batch->translucent && ((attr>>16)&31u)!=31u)continue;
            if(sSkipTex && batch->texture_param==sSkipTex)continue;
            if(!room_for_draw())break;
            idBatches++;
            {
                /* (the region the GPU's outlines need: around the polygons
                 * not of the rear plane's ID) */
                u32 id=(sEdgeTest?(((b*7u+1u)&63u)):((attr>>24)&63u));
                if(gpuEdging && id!=edges.clearId){
                    const NitroGx3dGpuVertex *v=verts+batch->first;
                    u32 i;
                    for(i=0;i<batch->count;i++){
                        float w=v[i].position[3],x,y;
                        if(!(w>0.0f)){idBox[0]=0;idBox[1]=0;idBox[2]=GX3D_W;idBox[3]=GX3D_H;break;}
                        x=(v[i].position[0]/w+1.0f)*128.0f;
                        y=(1.0f-v[i].position[1]/w)*96.0f;
                        if(x<(float)idBox[0])idBox[0]=(int)x;
                        if(x+1.0f>(float)idBox[2])idBox[2]=(int)x+1;
                        if(y<(float)idBox[1])idBox[1]=(int)y;
                        if(y+1.0f>(float)idBox[3])idBox[3]=(int)y+1;
                    }
                }
            }
            /* (PORT_EDGE_TEST=1, debug builds: each batch an ID of its
             * own, so that the outlines are everywhere: the GPU's and the
             * CPU's compared over a whole picture) */
            if(sEdgeTest)attr=(attr&~(63u<<24))|(((b*7u+1u)&63u)<<24);
            idGroups|=1u<<(((attr>>24)&63u)>>3);
            if(textured){
                C3D_Tex *tex=get_texture(batch->texture_param,batch->palette_base);
                if(!tex)textured=0;
                else bind_tex(tex);
            }
            set_combiner(attr,textured);
            canopy_scale(batch);
            batch_stereo(attr);   /* (the same places as drawn: depth equal) */
            C3D_AlphaTest(true,GPU_GREATER,batch->translucent?254:0);
            C3D_DepthTest(true,GPU_EQUAL,0);
            C3D_StencilTest(true,GPU_ALWAYS,(int)((attr>>24)&63u),0xFF,0xFF);
            C3D_StencilOp(GPU_STENCIL_KEEP,GPU_STENCIL_KEEP,GPU_STENCIL_REPLACE);
            if(sEdgeTest && (sFrame%120u)==0 && b<4)
                NitroPort_Log("[edgetest] ID pass batch %u: ID %lu, %lu vertices",(unsigned)b,
                              (unsigned long)((attr>>24)&63u),(unsigned long)batch->count);
            draw_arrays((int)batch->first,(int)batch->count);
        }
    }
    batch_stereo(0);
    u64 bpT2=svcGetSystemTick();   /* (the ID pass) */
    prof_mark(3,"ids");
    /* The outlines drawn by the GPU, into this image (see gpu_edges) */
    if(gpuEdging && idBatches && idBox[2]>idBox[0]){
        /* (2 more each way; the whole width with the slider up: each eye's
         * polygons moved sideways) */
        int region[4];
        region[0]=eyes==2?0:idBox[0]-2;region[1]=idBox[1]-2;
        region[2]=eyes==2?GX3D_W:idBox[2]+2;region[3]=idBox[3]+2;
        if(region[0]<0)region[0]=0;
        if(region[1]<0)region[1]=0;
        if(region[2]>GX3D_W)region[2]=GX3D_W;
        if(region[3]>GX3D_H)region[3]=GX3D_H;
        if(region[2]>region[0] && region[3]>region[1]){
            gpu_edges(drawTarget,r2x>=0 && sRingSize==256?__atomic_load_n(&sEdInPlace,__ATOMIC_RELAXED):0,&edges,
                      idGroups,region);
            NitroPort_PicaGpuEdgeArea+=(u64)(region[2]-region[0])*(u64)(region[3]-region[1]);
        }
    }else if(gpuEdging){
        NitroPort_PicaGpuEdgeNone++;
    }
    if(gpuEdging)prof_mark(4,"edges");
    sPrT3=svcGetSystemTick();
    if(eye==0){
        sBatchPart[0]+=bpT0-sPrT2;
        sBatchPart[1]+=bpT1-bpT0;
        sBatchPart[2]+=bpT2-bpT1;
        sBatchPart[3]+=sPrT3-bpT2;
        sBatchPartIds+=idBatches;
    }
    if(eye==0 && sPrT3>=sPrT2){sPrepBatchTicks+=sPrT3-sPrT2;sPrepBatchN++;}
    if(sProfile && (sFrame&63u)==0){
        /* (integers: a double first in a log line prints garbage on a
         * stack 4 mod 8) */
        const u64 us=SYSCLOCK_ARM11/1000000;

        NitroPort_Log("[pprep2] %u tris, us: build %lu normalize %lu fog+banks %lu, setup %lu, batches %lu "
                      "(%u; textures %lu, states %lu, draws %lu in 64 scenes)",
                      (unsigned)scene->count,
                      (unsigned long)((sPrTb-sPrT0)/us),(unsigned long)((sPrTn-sPrTb)/us),
                      (unsigned long)((sPrT1-sPrTn)/us),(unsigned long)((sPrT2-sPrT1)/us),
                      (unsigned long)((sPrT3-sPrT2)/us),nbatches,(unsigned long)(sBatchTex/us),
                      (unsigned long)(sBatchState/us),(unsigned long)(sBatchDraw/us));
    }
    if(sProfBoosted){
        svcSetThreadPriority(CUR_THREAD_HANDLE,sProfPrio);
        sProfBoosted=0;
    }
    if((sFrame&63u)==0){
        sBatchTex=sBatchState=sBatchDraw=0;
    }
    /* GX_CMDLIST_FLUSH: flush only the command list. Without it citro3d
     * flushes the CPU cache over all of linear memory every frame; what
     * the GPU reads here is flushed already (vertices above, textures in
     * get_texture). No C3D_FrameSync either: it waits for a V-blank. */
    {
        static u32 drawsBefore,texBefore;
        u32 lastFirst=__atomic_load_n(&sLastDrawFirst,__ATOMIC_RELAXED);
        u32 lastCount=__atomic_load_n(&sLastDrawCount,__ATOMIC_RELAXED);
        snprintf(sHangNote,sizeof(sHangNote),
                 "pica frame %lu, %u tris, %u batches, %lu draws (last %lu at %lu, buffer %u), command list %.0f%% used, "
                 "%lu textures made (%lu bytes cached), fog %d",
                 (unsigned long)sFrame,(unsigned)scene->count,(unsigned)nbatches,
                 (unsigned long)(sDrawsMade-drawsBefore),(unsigned long)lastCount,(unsigned long)lastFirst,
                 (unsigned)NITRO_GX3D_PICA_MAX_VERTICES,
                 (double)(1.0f-(float)(gpuCmdBufSize-gpuCmdBufOffset)/(float)gpuCmdBufSize)*100.0,
                 (unsigned long)(sTexConverted-texBefore),(unsigned long)sTextureBytes,
                 (int)((NitroPort_IoReg[0x60]>>7)&1u));
        drawsBefore=sDrawsMade;
        texBefore=sTexConverted;
    }
    /* An image buffer not waiting to be converted nor being converted:
     * with three, there always is one. */
    for(image=0;image<IMAGE_SLOTS-1;image++)
        if(!NitroPort_Gx3dRawInUse(sImages[image]) && image!=eyeImage[0])break;
    /* Off-screen target isn't bound to a 3DS LCD. Copy its tiles to
     * ordinary linear memory: this waits for the drawing to finish, then
     * for the copy (PPF), then the CPU cache is invalidated. */
    /* (no flush: the CPU never writes these after the start, so no
     * line of them is dirty; the invalidate after the read-back is all,
     * ~0.35 ms a buffer saved, four a scene with the slider up) */
    queued=!merge && __atomic_load_n(&sQueuedReadback,__ATOMIC_RELAXED) && !sProfOn && r2x>=0 && sRingSize==256;
    if(queued){
        /* (the read-backs queued in the frame, after its draws, and waited
         * for once with it: out of it, citro3d waited for each, a GSP
         * round trip apiece, before the next eye could begin) */
        C3D_SyncDisplayTransfer((u32*)drawTarget->frameBuf.colorBuf,GX_BUFFER_DIM(GX3D_W,GX3D_H),sImages[image],
                                GX_BUFFER_DIM(GX3D_W,GX3D_H),GX3D_TRANSFER_FLAGS);
        if((edging && !gpuEdging)||sAbDepthRead){
            pica_flush(sDepthIds[image],(u32)IMAGE_BYTES);
            C3D_SyncDisplayTransfer((u32*)drawTarget->frameBuf.depthBuf,GX_BUFFER_DIM(GX3D_W,GX3D_H),sDepthIds[image],
                                    GX_BUFFER_DIM(GX3D_W,GX3D_H),GX3D_TRANSFER_FLAGS);
        }
    }
    NITRO_WHERE(3,"gpu: C3D_FrameEnd");
    sEyeT[eye][1]+=svcGetSystemTick()-eyeT;
    eyeT=svcGetSystemTick();
    if(!(merge && eye==0)){
        if(flightScene)flight_end();
        else C3D_FrameEnd(GX_CMDLIST_FLUSH);
        sSceneFrameOpen=0;
    }
    NITRO_WHERE(3,"gpu: after C3D_FrameEnd");
    /* (no present here: a present between a scene's frame end and its
     * read-back, even after its second eye, left presents with the eyes of
     * two scenes, the 3D shaking with the slider up: the user, 2026-12-04;
     * 0 of 5633 stereo presents without it, 576 with it) */
    NitroPort_PicaNoteCmdUse();
    t1=svcGetSystemTick();
    sEyeT[eye][2]+=t1-eyeT;
    eyeT=t1;
    if(queued)C3Di_RenderQueueWaitDone();
    NITRO_WHERE(3,"gpu: C3D_SyncDisplayTransfer (color)");
    /* (at the 3DS's resolution too: read back each eye there, ~6.5 ms of
     * this thread an eye, the battles with the slider up ~45 presents a
     * second, 2026-12-09; asked for when needed, NitroPort_PicaReadBackImage) */
    unread=merge || (!queued && !edging && !sAbDepthRead && r2x>=0 && !sProfOn &&
                     !__atomic_load_n(&sReadBackWanted,__ATOMIC_RELAXED));
    if(unread)NitroPort_PicaReadBacksSkipped++;
    allUnread&=unread;
    if(!queued && !unread){
    u64 rb0=svcGetSystemTick();
    if(r2x>=0 && sRingSize==512){
        ring_read_back(r2x,sImages[image]);
    }else if(r2x>=0){
        /* (its first 192 rows) */
        C3D_SyncDisplayTransfer((u32*)drawTarget->frameBuf.colorBuf,GX_BUFFER_DIM(GX3D_W,GX3D_H),sImages[image],
                                GX_BUFFER_DIM(GX3D_W,GX3D_H),GX3D_TRANSFER_FLAGS);
    }else{
        C3D_SyncDisplayTransfer((u32*)sTarget->frameBuf.colorBuf,
                     GX_BUFFER_DIM(GX3D_W,GX3D_H),sImages[image],
                     GX_BUFFER_DIM(GX3D_W,GX3D_H),GX3D_TRANSFER_FLAGS);
    }
    prof_add(5,"readback",rb0);
    }
    NITRO_WHERE(3,"gpu: after the color transfer");
    sEyeT[eye][3]+=svcGetSystemTick()-eyeT;
    eyeT=svcGetSystemTick();
    if(!unread)pica_invalidate(sImages[image],(u32)IMAGE_BYTES);
    sEyeT[eye][8]+=svcGetSystemTick()-eyeT;
    sLastImage=sImages[image];
    if(r2x>=0){
        sScene2xImage[r2x]=sImages[image];
        sScene2xWide[r2x]=(u16)(scene->screen_width>256u?scene->screen_width:0u);
        /* (recorded: the slot drawn into when needed) */
        sScene2xDrawn[r2x]=!(dmode && rec && rec->count);
        sScene2xSeq[r2x]=++sScene2xSeqNext;
        sScene2xEye[r2x]=(u8)eye;
        if(dmode && rec && rec->count)rec->tag[eye]=sImages[image];
    }
    if((edging && !gpuEdging)||sAbDepthRead){
        /* The depth/stencil buffer the same way: D24S8, a 32-bit word a
         * pixel, the depth in its low 24 bits and the stencil above. */
        u64 db0=svcGetSystemTick();
        if(!queued){
            u64 q0=svcGetSystemTick(),q1;
            q1=svcGetSystemTick();
            sEyeT[eye][5]+=q1-q0;
            C3D_SyncDisplayTransfer((u32*)drawTarget->frameBuf.depthBuf,
                         GX_BUFFER_DIM(GX3D_W,GX3D_H),sDepthIds[image],
                         GX_BUFFER_DIM(GX3D_W,GX3D_H),GX3D_TRANSFER_FLAGS);
            sEyeT[eye][6]+=svcGetSystemTick()-q1;
            prof_add(6,"depthback",db0);
        }
        {
            u64 q0=svcGetSystemTick();
            pica_invalidate(sDepthIds[image],(u32)IMAGE_BYTES);
            sEyeT[eye][7]+=svcGetSystemTick()-q0;
        }
        sLastDepthIds=sDepthIds[image];
        /* Every stencil value must be an ID, an ID + 64 or 255; anything
         * else means the buffer isn't laid out as above. And where opaque
         * polygons were drawn, their IDs must be there: otherwise the ID
         * pass doesn't reach the stencil buffer. Checked on the first
         * scenes with opaque polygons: if either fails, edge marking stays
         * off rather than draw outlines in the wrong places (or spend the
         * time drawing none). */
        if(sEdgeTest && (sFrame%120u)==0){
            /* (PORT_EDGE_TEST: which IDs the buffer read back has, and its
             * depths' spread) */
            unsigned n[256],i,kinds=0;
            u32 lo=0xFFFFFFu,hi=0;
            char line[160];
            size_t at=0;
            memset(n,0,sizeof(n));
            for(i=0;i<GX3D_W*GX3D_H;i++){
                u32 w=sDepthIds[image][i];
                n[w>>24]++;
                if((w&0xFFFFFFu)<lo)lo=w&0xFFFFFFu;
                if((w&0xFFFFFFu)>hi)hi=w&0xFFFFFFu;
            }
            for(i=0;i<256 && at<sizeof(line)-16;i++)if(n[i]){
                kinds++;
                at+=(size_t)snprintf(line+at,sizeof(line)-at," %u:%u",i,n[i]);
            }
            NitroPort_Log("[edgetest] %u IDs:%s; depths %06lx-%06lx",kinds,line,(unsigned long)lo,(unsigned long)hi);
        }
        if(sEdgeChecks>0 && idBatches>0 && !gpuEdging){
            unsigned odd=NitroPort_Gx3dEdgeIdsUnexpected(sDepthIds[image]),i,ids=0;
            for(i=0;i<GX3D_W*GX3D_H;i++)ids+=(sDepthIds[image][i]>>24)<=63u;
            sEdgeChecks--;
            if(ids)sEdgeScenesWithIds++;
            if(odd){
                sEdgeMarking=0;
                edging=0;
                NitroPort_Log("[gx3d] edge marking off: %u pixels of the depth/stencil buffer read back unexpected (first word %08lx)",
                              odd,(unsigned long)sDepthIds[image][0]);
            }else if(sEdgeChecks==0 && !sEdgeScenesWithIds){
                sEdgeMarking=0;
                edging=0;
                NitroPort_Log("[gx3d] edge marking off: no opaque polygon's ID in the depth/stencil buffer read back, in 60 scenes with opaque polygons (first word %08lx)",
                              (unsigned long)sDepthIds[image][0]);
            }else if(sEdgeChecks==0){
                NitroPort_Log("[gx3d] edge marking on: depth/stencil buffer as expected (%u of 60 scenes with opaque polygons had their IDs in it; the last, %u of %u pixels)",
                              sEdgeScenesWithIds,ids,(unsigned)(GX3D_W*GX3D_H));
            }
        }
    }
    eyeImage[eye]=image;
    sEyeT[eye][4]+=svcGetSystemTick()-eyeT;
    sEyeN[eye]++;
    }
    t2=svcGetSystemTick();
    /* Handed over as it is: the 3D screen's drawer converts it (and
     * outlines it) when it draws, on its own core, not this thread on the
     * game's (port_gx3d_image.c). */
    prof_end_scene();
    /* (outlined already when the GPU drew them: the CPU's not asked to) */
    if(gpuEdging)edging=0;
    /* (not read back: the image is the ring texture's tag alone) */
    NitroPort_Gx3dSetNextUnread(allUnread);
    if(eyes==2){
        NitroPort_Gx3dSubmitRGBA8Stereo(sImages[eyeImage[0]],edging?sDepthIds[eyeImage[0]]:NULL,edging?&edges:NULL,
                                        sImages[eyeImage[1]],edging?sDepthIds[eyeImage[1]]:NULL);
    }else{
        NitroPort_Gx3dSubmitRGBA8(sImages[image],edging?sDepthIds[image]:NULL,edging?&edges:NULL);
    }
    }
    sBuildTicks+=t1-t0;
    sWaitTicks+=t2-t1;
    sPublishTicks+=svcGetSystemTick()-t2;
    if((sLogged&0x3Fu)==0){
        NitroPort_Log("[pica] drawn: %u verts, %u batches, %u dropped", (unsigned)count,
                      (unsigned)nbatches, lost);
    }
    return (int)(count/3);
}

/* ------------------------------------------------------- the compose path */

void NitroPort_PicaViewMatrix(C3D_Mtx *m,int screenWidth,int screenHeight,const PicaRect *rect)
{
    /* A 3DS framebuffer is stored in columns (the screen turned a quarter
     * turn): a render target of 240 x screenWidth, where target x runs
     * down the screen and target y along it (citro3d's Mtx_OrthoTilt).
     * Screen pixel (px, py) is at target NDC (1 - 2 py / H, 1 - 2 px / W).
     * A DS clip-space vertex (x, y, z, w), x and y in -w..w over the DS's
     * screen with y up, goes to px * w = x (x1 - x0) / 2 + w (x0 + x1) / 2
     * and py * w = -y (y1 - y0) / 2 + w (y0 + y1) / 2; z is kept (the
     * depth mapping is C3D_DepthMap's). */
    float W=(float)screenWidth,H=(float)screenHeight;
    Mtx_Zeros(m);
    m->r[0].y=(rect->y1-rect->y0)/H;
    m->r[0].w=1.0f-(rect->y0+rect->y1)/H;
    m->r[1].x=-(rect->x1-rect->x0)/W;
    m->r[1].w=1.0f-(rect->x0+rect->x1)/W;
    m->r[2].z=1.0f;
    m->r[3].w=1.0f;
}

void NitroPort_PicaPixelMatrix(C3D_Mtx *m,int screenWidth,int screenHeight)
{
    Mtx_Zeros(m);
    m->r[0].y=-2.0f/(float)screenHeight;
    m->r[0].w=1.0f;
    m->r[1].x=-2.0f/(float)screenWidth;
    m->r[1].w=1.0f;
    m->r[2].z=1.0f;
    m->r[3].w=1.0f;
}

void NitroPort_PicaSetView(const C3D_Mtx *m,float strength,float convergence)
{
    sViewMtx=*m;
    sViewStereo=strength;
    sViewConvergence=convergence;
    sBatchFlat=0;
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER,sUnifMtx,m);
    C3D_FVUnifSet(GPU_VERTEX_SHADER,sUnifStereo,strength,convergence,NITRO_GX3D_STEREO_LIMIT,0.0f);
}

void NitroPort_PicaBindVertices(const void *vertices)
{
    C3D_BufInfo *buffers=C3D_GetBufInfo();
    BufInfo_Init(buffers);
    BufInfo_Add(buffers,vertices,sizeof(NitroGx3dGpuVertex),3,0x210u);
}

/* The shadow matrices and bias, all finite (NitroPort_ShadowSetup and
 * NitroPort_ShadowReach divide by extents and ranges). */
/* (the last prepared scene's time, for the [hitch] lines: the triangles
 * into batches, their depths, the cache flushed; its triangles, batches) */
static u64 sPrepTicks[3];
static unsigned sPrepTriangles,sPrepBatches;
/* (the program's close, the 3D's drawing thread parked: no job is running)
 * The helpers and the async preparer ended; how many are left after
 * waiting up to timeoutMs. */
int NitroPort_PicaStopHelpers(int timeoutMs)
{
    int i,waited;
    __atomic_store_n(&sHelpQuit,1,__ATOMIC_SEQ_CST);
    for(waited=0;;waited++){
        for(i=0;i<2;i++)if(sHelpCtx[i].go)LightEvent_Signal(sHelpCtx[i].go);
        if(sAsyncThread)LightEvent_Signal(&sAsyncGo);
        if(sGpvThread)LightEvent_Signal(&sGpvGo);
        if(__atomic_load_n(&sHelpLive,__ATOMIC_SEQ_CST)<=0 || waited>=timeoutMs)break;
        svcSleepThread(1000000LL);
    }
    return __atomic_load_n(&sHelpLive,__ATOMIC_SEQ_CST);
}
#endif /* __3DS__ */
