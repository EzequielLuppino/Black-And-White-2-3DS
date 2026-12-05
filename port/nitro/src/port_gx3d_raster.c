/*
 * PC reference rasterizer for DS scene triangles (not a 3DS GPU backend).
 * Perspective-correct texture coordinates, z-buffer, the DS texture formats,
 * and palettes from VRAM bank slots, including 4x4 compressed textures.
 *
 * Edge marking: port_gx3d_edge.c, after the scene is drawn.
 * Unimplemented DS-specific postprocessing: toon/highlight, fog,
 * antialiasing and shadow stencil. Translucent faces
 * are drawn after opaque faces, but full DS alpha-sort modes, per-pixel
 * translucent polygon IDs, and translucency sorting by depth remain TODO.
 * Geometry capture
 * and the scene data format are independent of all rasterizer choices.
 */
#include <nitro_port_gx3d.h>
#include <nitro_port_gx3d_texture.h>
#include <nitro_port_gx3d_vertex.h>
#include <nitro.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

extern unsigned char NitroPort_IoReg[];
#define W NITRO_GX3D_WIDTH
#define H NITRO_GX3D_HEIGHT

typedef NitroGx3dTexel Texel;
static NitroGx3dTexBanks sBanks;
static uint32_t sDepth[W*H];
static uint8_t sAlpha[W*H];   /* each pixel's 3D alpha, 0-31 */
/* The scene's DISP3DCNT and toon table (its 32 RGB555 entries at
 * regs3d[0x60-0x9F], the game's at its SWAP_BUFFERS): toon and highlight
 * shading, and whether the edges are anti-aliased. */
static uint32_t sDisp3dCnt;
static const uint8_t *sToonTable;
/* The polygon ID of the translucent pixel drawn last at each pixel, or
 * NO_TRANSLUCENT after an opaque one (or none). The DS doesn't draw a
 * translucent pixel over a translucent one of the same polygon ID: a
 * model's overlapping translucent parts don't add up. */
#define NO_TRANSLUCENT 0xFFu
static uint8_t sTranslucentId[W*H];
/* The polygon ID of the opaque pixel drawn last at each pixel, 0xFF for
 * none (translucent pixels leave it): edge marking's. */
static uint8_t sOpaqueId[W*H];
static uint32_t sDepthId[W*H];
static int sWBuffer;   /* the scene uses W-buffering (SWAP_BUFFERS bit 1) */

/* Why the pixels of the scene's triangles were not drawn (counted per
 * scene, reported with the [swrast] line): the field's "black with a few
 * polygons" and the title's look are told apart by these. */
struct SkipStats {
    uint32_t outside, depth, alpha, transparent, tested;
};
static struct SkipStats sSkips;

static void skips_clear(void)
{
    memset(&sSkips, 0, sizeof(sSkips));
}

static uint16_t rd16(const unsigned char *p)
{
    return (uint16_t)(p[0]|((unsigned)p[1]<<8));
}
static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)rd16(p)|((uint32_t)rd16(p+2)<<16);
}
static int restrict_int(int x,int lo,int hi)
{
    return x<lo?lo:x>hi?hi:x;
}
static uint16_t color_mix(uint16_t a,uint16_t b,int aw,int bw,int denom)
{
    int r=((a&31)*aw+(b&31)*bw)/denom;
    int g=(((a>>5)&31)*aw+((b>>5)&31)*bw)/denom;
    int bl=(((a>>10)&31)*aw+((b>>10)&31)*bw)/denom;
    return (uint16_t)(r|(g<<5)|(bl<<10));
}
/* The texel decoder is shared with the 3DS GPU path (port_gx3d_texture.c). */
static Texel sample_texture(uint32_t param,uint32_t base,int s,int t)
{
    return NitroPort_Gx3dSampleTexel(&sBanks,param,base,s,t);
}
/* The rasterizer's fixed-point scales: screen coordinates are the
 * vertices' 16.8, the barycentrics 29 fractional bits (the biggest that
 * can't overflow the 64-bit products), the perspective terms 18. */
#define BARY 29
static uint16_t modulate(uint16_t tex,uint16_t vertex)
{
    int r=((tex&31)*(vertex&31)+15)/31;
    int g=(((tex>>5)&31)*((vertex>>5)&31)+15)/31;
    int b=(((tex>>10)&31)*((vertex>>10)&31)+15)/31;
    return (uint16_t)(r|(g<<5)|(b<<10));
}
/* PORT_GPU_AB's pixel probe (NitroPort_Gx3dRasterProbe): the last triangle
 * drawn at the probed pixel, and what it drew there. The rasterizer is
 * host-testable, so the probe only records; the harness reads it. */
static int sProbeX=-1,sProbeY=-1;
static unsigned sProbeTri=0xFFFFu;
static uint16_t sProbeRgb,sProbeVcol,sProbeTexel;
static uint32_t sProbeParam,sProbeBase;
static uint32_t sProbeDepth;
static unsigned sProbeAlpha;
void NitroPort_Gx3dRasterProbe(int x,int y)
{
    sProbeX=x;sProbeY=y;sProbeTri=0xFFFFu;
}
void NitroPort_Gx3dRasterProbeRead(unsigned *tri,uint16_t *rgb,uint16_t *vcol,
                                   uint16_t *texel,uint32_t *depth,unsigned *alpha)
{
    if(tri)*tri=sProbeTri;
    if(rgb)*rgb=sProbeRgb;
    if(vcol)*vcol=sProbeVcol;
    if(texel)*texel=sProbeTexel;
    if(depth)*depth=sProbeDepth;
    if(alpha)*alpha=sProbeAlpha;
}
void NitroPort_Gx3dRasterProbeTexture(uint32_t *texture_param,uint32_t *palette_base)
{
    if(texture_param)*texture_param=sProbeParam;
    if(palette_base)*palette_base=sProbeBase;
}
/* The convergence distance the eyes are drawn with: the geometric middle of
 * the depths most of the scene's perspective vertices (w > 1) are at, the
 * 5th and 95th percentile of their w (a histogram of 1/16 octaves, from the
 * float's bits), so the scene's middle is at the screen; 0 for a scene with
 * none. Followed a tenth of the way (in octaves) each new scene, so it moves
 * smoothly with the camera; forgotten after a few flat scenes, and 1 (no
 * shift) for them. */
/* (scene_convergence's last 5th and 95th percentiles, for the stereo fit) */
static float sConvNear, sConvFar;
#define CONV_BINS 256
#define CONV_FOLLOW 0.1f
#define CONV_FORGET 15u
static float scene_convergence(const NitroGx3dScene *scene)
{
    static uint32_t hist[CONV_BINS];
    uint32_t i,total=0,seen,lo=0,hi=0;
    int b;

    memset(hist,0,sizeof(hist));
    for(i=0;i<scene->count;i++){
        int k;
        for(k=0;k<3;k++){
            union{float f;uint32_t u;}w;
            int32_t bin;
            w.f=(float)scene->triangles[i].v[k].clip[3]/4096.0f;
            if(!(w.f>1.0001f))continue;
            bin=(int32_t)(w.u>>19)-(127<<4);
            hist[bin<0?0:bin>=CONV_BINS?CONV_BINS-1:bin]++;
            total++;
        }
    }
    if(total==0)return 0.0f;
    for(b=0,seen=0;b<CONV_BINS;b++){
        if(seen<=total/20u&&seen+hist[b]>total/20u)lo=(uint32_t)b;
        if(seen<=total-total/20u-1u&&seen+hist[b]>total-total/20u-1u)hi=(uint32_t)b;
        seen+=hist[b];
    }
    /* (each bin's middle: 2 to the (bin + 0.5) / 16) */
    sConvNear=exp2f(((float)lo+0.5f)/16.0f);
    sConvFar=exp2f(((float)hi+0.5f)/16.0f);
    return exp2f(((float)(lo+hi)*0.5f+0.5f)/16.0f);
}
static float sConvFollowed;          /* (0: none yet) */
static uint32_t sConvFlatScenes;
static float follow_convergence(const NitroGx3dScene *scene)
{
    float target=scene_convergence(scene);

    if(target<=0.0f){
        if(++sConvFlatScenes>=CONV_FORGET)sConvFollowed=0.0f;
        return 1.0f;
    }
    sConvFlatScenes=0;
    if(sConvFollowed<=0.0f)sConvFollowed=target;
    else sConvFollowed*=powf(target/sConvFollowed,CONV_FOLLOW);
    return sConvFollowed;
}
/* The eye's stereo shift of a vertex, in screen pixels: nothing at the
 * convergence distance, to the right further away and to the left nearer,
 * never more than the strength to the left; flat (orthographic) vertices
 * (w <= 1) stay at the screen's depth. */
static float sStereo;        /* (0: the scene drawn once, flat) */
static float sConvergence;   /* (the followed convergence distance) */
static inline float stereo_shift(int32_t clip_w)
{
    float w=(float)clip_w/4096.0f,d;

    if(!(w>1.0001f))return 0.0f;
    d=w-sConvergence;
    if(d<-w)d=-w;
    return sStereo*d/w*128.0f;
}
static inline int widen5(int v)
{
    return (v<<1)|(v!=0);
}
static inline int toon_entry6(uint16_t c,int shift)
{
    return widen5((c>>shift)&31);
}
/* A toon or highlight polygon's vertex colour (DS RGB555), as the toon
 * table has it, in 6-bit channels: toon mode replaces the vertex colour
 * with the table's entry for its red; highlight keeps the red for all
 * three and has the table's entry added after the texture. */
static inline void toon_vertex(uint16_t rgb5,int highlight,int v6[3],int add6[3])
{
    v6[0]=widen5((rgb5>>10)&31);
    v6[1]=widen5((rgb5>>5)&31);
    v6[2]=widen5(rgb5&31);
    if(!highlight){
        uint16_t tc=rd16(sToonTable+(v6[0]>>1)*2);

        v6[0]=toon_entry6(tc,10);
        v6[1]=toon_entry6(tc,5);
        v6[2]=toon_entry6(tc,0);
        add6[0]=add6[1]=add6[2]=0;
    }else{
        uint16_t tc;

        v6[1]=v6[0];
        v6[2]=v6[0];
        tc=rd16(sToonTable+(v6[0]>>1)*2);
        add6[0]=toon_entry6(tc,10);
        add6[1]=toon_entry6(tc,5);
        add6[2]=toon_entry6(tc,0);
    }
}
/* A texel and a toon vertex colour, modulated as the DS does in 6-bit
 * space: R = ((Rt + 1) * (Rs + 1) - 1) / 64; the highlight's table is
 * added after, clamped to 63. */
static inline uint16_t toon_modulate(uint16_t tex5,const int v6[3],const int add6[3])
{
    int t[3],r[3],i;

    t[0]=widen5(tex5&31);
    t[1]=widen5((tex5>>5)&31);
    t[2]=widen5((tex5>>10)&31);
    for(i=0;i<3;i++){
        r[i]=((t[i]+1)*(v6[i]+1)-1)>>6;
        r[i]+=add6[i];
        if(r[i]>63)r[i]=63;
    }
    return (uint16_t)((r[0]>>1)|((r[1]>>1)<<5)|((r[2]>>1)<<10));
}
/* The same without a texture: the vertex colour, the highlight's table
 * added. */
static inline uint16_t toon_plain(const int v6[3],const int add6[3])
{
    int r[3],i;

    for(i=0;i<3;i++){
        r[i]=v6[i]+add6[i];
        if(r[i]>63)r[i]=63;
    }
    return (uint16_t)((r[0]>>1)|((r[1]>>1)<<5)|((r[2]>>1)<<10));
}
static void raster_triangle(const NitroGx3dTriangle *tri,uint16_t tri_index,uint16_t *out)
{
    int64_t X[3],Y[3];
    int64_t area,invScale;
    int64_t E0x,E1x,E2x,E0y,E1y,E2y;   /* the edge functions' steps */
    int64_t dux,dvx,dwx,duy,dvy,dwy;   /* the barycentrics' steps, 2^29 */
    int64_t u0,v0,w0;                  /* the first pixel's barycentrics */
    int64_t suDx,tvDx,izDx;            /* s/w, t/w, 1/w steps (exact numerators) */
    int64_t SW0,SW1,SW2,TW0,TW1,TW2,W0,W1,W2;  /* s/w, t/w, 1/w at the vertices, 2^18 */
    int32_t d0,d1,d2;
    int x0,y0,x1,y1,xp,yp,i,alpha;
    int64_t epsU;
    unsigned fmt=(tri->texture_param>>26)&7;
    {
        /* Edges a tenth of a pixel further out, as the GPU path draws them.
         * The fixed-point parts are once a triangle; the float expansion is
         * the same computation the GPU path uses. */
        float fx[3],fy[3],dx[3],dy[3],sh[3];
        for(i=0;i<3;i++){sh[i]=stereo_shift(tri->v[i].clip[3]);fx[i]=tri->v[i].x/256.0f+sh[i];fy[i]=tri->v[i].y/256.0f;}
        NitroPort_Gx3dExpandTriangle(fx,fy,dx,dy);
        for(i=0;i<3;i++){X[i]=tri->v[i].x+(int64_t)((dx[i]+sh[i])*256.0f);Y[i]=tri->v[i].y+(int64_t)(dy[i]*256.0f);}
    }
    area=(X[1]-X[0])*(Y[2]-Y[0])-(Y[1]-Y[0])*(X[2]-X[0]);
    if(area>-65536&&area<65536)return;
    {
        /* The edge functions sum to -area (e0+e1+e2 = -area), so the true
         * barycentrics are -e/area: the u, v, w below are them, 2^29 their
         * sum, positive inside for both windings (the DS draws both when
         * culling is off). */
        const NitroGx3dVertex *V0=&tri->v[0],*V1=&tri->v[1],*V2=&tri->v[2];

        /* u, v, w are the barycentrics scaled by 2^29. invScale is
         * 2^37/area; a pixel's step is 256 sub-pixels * 2^29/area, which
         * is invScale times the edge's per-sub-pixel delta. */
        invScale=((int64_t)1<<(BARY+8))/area;
        epsU=(int64_t)1<<(BARY-10);        /* the 2^-10 barycentric sliver */
        x0=restrict_int((int)((X[0]<X[1]?X[0]:X[1])<X[2]?(X[0]<X[1]?X[0]:X[1]):X[2])>>8,0,W-1);
        x1=restrict_int((int)(((X[0]>X[1]?X[0]:X[1])>X[2]?(X[0]>X[1]?X[0]:X[1]):X[2])+255)>>8,0,W-1);
        y0=restrict_int((int)((Y[0]<Y[1]?Y[0]:Y[1])<Y[2]?(Y[0]<Y[1]?Y[0]:Y[1]):Y[2])>>8,0,H-1);
        y1=restrict_int((int)(((Y[0]>Y[1]?Y[0]:Y[1])>Y[2]?(Y[0]>Y[1]?Y[0]:Y[1]):Y[2])+255)>>8,0,H-1);
        alpha=(tri->polygon_attr>>16)&31;
        if(!alpha)return;
        /* The edge steps and their values at the first pixel's centre. */
        E0x=Y[2]-Y[1]; E0y=X[1]-X[2];
        E1x=Y[0]-Y[2]; E1y=X[2]-X[0];
        E2x=Y[1]-Y[0]; E2y=X[0]-X[1];
        {
            int64_t px=((int64_t)x0<<8)+128,py=((int64_t)y0<<8)+128;
            int64_t e0=(px-X[1])*(Y[2]-Y[1])-(py-Y[1])*(X[2]-X[1]);
            int64_t e1=(px-X[2])*(Y[0]-Y[2])-(py-Y[2])*(X[0]-X[2]);
            dux=-(E0x*invScale); dvx=-(E1x*invScale); dwx=-dux-dvx;
            duy=-(E0y*invScale); dvy=-(E1y*invScale); dwy=-duy-dvy;
            u0=-((e0*invScale)>>8);
            v0=-((e1*invScale)>>8);
            w0=((int64_t)1<<BARY)-u0-v0;
        }
        /* The perspective terms, in 2^18 (s fits 2^30 in the worst case). */
        SW0=(int64_t)((double)V0->s*V0->inv_w*262144.0); SW1=(int64_t)((double)V1->s*V1->inv_w*262144.0); SW2=(int64_t)((double)V2->s*V2->inv_w*262144.0);
        TW0=(int64_t)((double)V0->t*V0->inv_w*262144.0); TW1=(int64_t)((double)V1->t*V1->inv_w*262144.0); TW2=(int64_t)((double)V2->t*V2->inv_w*262144.0);
        W0=(int64_t)(V0->inv_w*262144.0); W1=(int64_t)(V1->inv_w*262144.0); W2=(int64_t)(V2->inv_w*262144.0);
        /* The exact per-pixel steps of the interpolated numerators (not
         * truncated per pixel: the DS's interpolation keeps the fraction;
         * truncating each step to its integer part made the depth and the
         * texture coordinates drift across a large triangle, 2026-11-14). */
        suDx=dux*SW0+dvx*SW1+dwx*SW2;
        tvDx=dux*TW0+dvx*TW1+dwx*TW2;
        izDx=dux*W0+dvx*W1+dwx*W2;
        d0=V0->depth; d1=V1->depth; d2=V2->depth;
        {
        /* The depth and colour planes' steps (linear in the screen). */
        int64_t dDx=dux*d0+dvx*d1+dwx*d2;
        int64_t rDx=dux*(V0->color&31)+dvx*(V1->color&31)+dwx*(V2->color&31);
        int64_t gDx=dux*((V0->color>>5)&31)+dvx*((V1->color>>5)&31)+dwx*((V2->color>>5)&31);
        int64_t bDx=dux*((V0->color>>10)&31)+dvx*((V1->color>>10)&31)+dwx*((V2->color>>10)&31);
        for(yp=y0;yp<=y1;yp++){
            int64_t u=u0,v=v0,w=w0;
            int64_t nsu=u*SW0+v*SW1+w*SW2;
            int64_t ntv=u*TW0+v*TW1+w*TW2;
            int64_t niz=u*W0+v*W1+w*W2;
            int64_t dAcc=u*d0+v*d1+w*d2;
            int64_t rAcc=u*(V0->color&31)+v*(V1->color&31)+w*(V2->color&31);
            int64_t gAcc=u*((V0->color>>5)&31)+v*((V1->color>>5)&31)+w*((V2->color>>5)&31);
            int64_t bAcc=u*((V0->color>>10)&31)+v*((V1->color>>10)&31)+w*((V2->color>>10)&31);
            int32_t ssBase=0,ttBase=0,ssNext=0,ttNext=0,suNext=0,tvNext=0,izNext=1;
            int32_t s8=0,t8=0,sStep=0,tStep=0;
            for(xp=x0;xp<=x1;xp++){
                unsigned index=(unsigned)yp*W+(unsigned)xp;
                uint32_t depth;
                uint16_t rgb;
                uint16_t vcol5=0,texel5=0;   /* (the pixel probe's) */
                int pixelAlpha = alpha, storedAlpha;
                int32_t su=(int32_t)(nsu>>BARY);
                int32_t tv=(int32_t)(ntv>>BARY);
                int32_t iz=(int32_t)(niz>>BARY);
                if(u<-epsU||v<-epsU||w<-epsU){sSkips.outside++;goto next_pixel;}
                if(sWBuffer){
                    /* W-buffer: the depth is the W itself, interpolated
                     * perspective-correct (iz = 2^18 / W_20.12; 2^18 over
                     * it gives W_20.12 back). The LESS test makes the
                     * smaller W nearer, the larger W farther: the far
                     * plane is the scene's largest W. */
                    if(iz<=0)goto next_pixel;
                    depth=(uint32_t)(((int64_t)1<<18)/iz);
                    if(depth>16777215u)depth=16777215u;
                }else{
                    depth=(uint32_t)(dAcc>>BARY);
                }
                if(depth>=sDepth[index] && !(tri->polygon_attr&(1u<<14))){sSkips.depth++;goto next_pixel;}
                if((tri->polygon_attr&(1u<<14)) &&
                   (depth>sDepth[index]+0x200 || depth+0x200<sDepth[index])){sSkips.depth++;goto next_pixel;}
                rgb=(uint16_t)(restrict_int((int)((rAcc+(1u<<(BARY-1)))>>BARY),0,31)|
                               restrict_int((int)((gAcc+(1u<<(BARY-1)))>>BARY),0,31)<<5|
                               restrict_int((int)((bAcc+(1u<<(BARY-1)))>>BARY),0,31)<<10);
                vcol5=rgb;
                {
                    /* (POLYGON_ATTR's polygon mode 2: toon shading, or with
                     * DISP3DCNT bit 1, highlight shading) */
                    int toon=((tri->polygon_attr>>4)&3)==2;

                    if(fmt){
                        Texel tex;
                        if(iz<=0)goto next_pixel;
                        /* The perspective divisions every 8 pixels, the DS
                         * hardware's own rate; between, the linear lerp steps
                         * the texture coordinate by an add a pixel. The
                         * anchors keep the division's fraction (1/8 texels),
                         * as the DS's does: floor-then-lerp of whole texels
                         * lost the fraction and the sampled texel came out
                         * the next row along wherever the smooth coordinate
                         * crossed a boundary (2026-11-14). */
                        if(((xp-x0)&7)==0){
                            ssBase=(int32_t)(((int64_t)su*8)/iz);
                            ttBase=(int32_t)(((int64_t)tv*8)/iz);
                            suNext=(int32_t)((nsu+suDx*8)>>BARY);
                            tvNext=(int32_t)((ntv+tvDx*8)>>BARY);
                            izNext=(int32_t)((niz+izDx*8)>>BARY);
                            if(izNext>0){ssNext=(int32_t)(((int64_t)suNext*8)/izNext); ttNext=(int32_t)(((int64_t)tvNext*8)/izNext);}
                            else{ssNext=ssBase; ttNext=ttBase;}
                            s8=ssBase; t8=ttBase;
                            sStep=ssNext-ssBase; tStep=ttNext-ttBase;
                        }
                        tex=sample_texture(tri->texture_param,tri->palette_base,s8>>3,t8>>3);
                        texel5=tex.rgb;
                        pixelAlpha=(alpha*tex.alpha+15)/31;
                        if(pixelAlpha==0){sSkips.alpha++;goto next_pixel;}
                        if(toon){
                            int v6[3],add6[3];

                            toon_vertex(rgb,sDisp3dCnt&2,v6,add6);
                            rgb=toon_modulate(tex.rgb,v6,add6);
                        }else{
                            rgb=modulate(tex.rgb,rgb);
                        }
                    }else if(toon){
                        int v6[3],add6[3];

                        toon_vertex(rgb,sDisp3dCnt&2,v6,add6);
                        rgb=toon_plain(v6,add6);
                    }
                }
                /* DISP3DCNT bit 4: anti-aliasing. An opaque polygon's edge
                 * pixels (within the 2^-10 barycentric sliver the edges are
                 * expanded by) take the nearest edge's coverage as their
                 * alpha, which the blend below and the compositor then blend
                 * with what's behind them. */
                if((sDisp3dCnt&0x10) && pixelAlpha==31){
                    int64_t b=u<v?(u<w?u:w):(v<w?v:w);

                    if(b<epsU){
                        pixelAlpha=(int)((b*31)/epsU);
                        if(pixelAlpha<0)pixelAlpha=0;
                        if(pixelAlpha>31)pixelAlpha=31;
                        if(pixelAlpha==0){sSkips.alpha++;goto next_pixel;}
                    }
                }
            /* DISP3DCNT bit3 enables alpha blending with the 3D colour buffer.
             * When disabled, fractional alpha still controls coverage but the
             * source colour replaces the destination on a visible fragment. */
            if(pixelAlpha<31){
                unsigned id=(tri->polygon_attr>>24)&63u;
                if(sTranslucentId[index]==id){sSkips.transparent++;goto next_pixel;}
                sTranslucentId[index]=(uint8_t)id;
            }else{
                sTranslucentId[index]=NO_TRANSLUCENT;
                sOpaqueId[index]=(uint8_t)((tri->polygon_attr>>24)&63u);
            }
            storedAlpha=pixelAlpha;
            if(pixelAlpha<31 && (sDisp3dCnt&8u) &&
               (out[index]&0x8000)){
                uint16_t previous=out[index]&0x7fff;
                rgb=color_mix(rgb,previous,pixelAlpha,31-pixelAlpha,31);
                /* The DS keeps the larger of the two alphas. */
                if(sAlpha[index]>storedAlpha)storedAlpha=sAlpha[index];
            }
            out[index]=(uint16_t)(rgb|0x8000);
            sAlpha[index]=(uint8_t)storedAlpha;
            sSkips.tested++;
            /* The pixel probe's pixel: the last triangle drawn there (a
             * later one over it records again, so the probe ends with the
             * visible one). */
            if(sProbeX==xp && sProbeY==yp){
                sProbeTri=tri_index;
                sProbeRgb=(uint16_t)(rgb|0x8000);
                sProbeVcol=vcol5;
                sProbeTexel=texel5;
                sProbeParam=tri->texture_param;
                sProbeBase=tri->palette_base;
                sProbeDepth=depth;
                sProbeAlpha=(unsigned)pixelAlpha;
            }
            /* Depth: opaque pixels, and translucent ones only with attribute
             * bit 11. The pixel's own alpha decides, not the alpha kept above
             * (a translucent pixel over an opaque one isn't opaque). */
            if(pixelAlpha==31 || (tri->polygon_attr&(1u<<11)))sDepth[index]=depth;
        next_pixel:
            u+=dux;v+=dvx;w+=dwx;
            nsu+=suDx;ntv+=tvDx;niz+=izDx;
            dAcc+=dDx;rAcc+=rDx;gAcc+=gDx;bAcc+=bDx;
            s8+=sStep;t8+=tStep;
        }
        u0+=duy;v0+=dvy;w0+=dwy;
    }
    }
    }
}
void NitroPort_Gx3dSkipStats(uint32_t *outside, uint32_t *depth, uint32_t *alpha,
                             uint32_t *transparent, uint32_t *drawn)
{
    if (outside) *outside = sSkips.outside;
    if (depth) *depth = sSkips.depth;
    if (alpha) *alpha = sSkips.alpha;
    if (transparent) *transparent = sSkips.transparent;
    if (drawn) *drawn = sSkips.tested;
}
void NitroPort_Gx3dRasterizeScene(const NitroGx3dScene *scene,
                                  uint16_t *rgba555,uint32_t *depth_out)
{
    NitroPort_Gx3dRasterizeSceneAlpha(scene,rgba555,NULL,depth_out);
}
static void rasterize_scene(const NitroGx3dScene *scene,uint16_t *rgba555,
                            uint8_t *alpha_out,uint32_t *depth_out);
void NitroPort_Gx3dRasterizeSceneAlpha(const NitroGx3dScene *scene,uint16_t *rgba555,
                                       uint8_t *alpha_out,uint32_t *depth_out)
{
    sStereo=0.0f;
    sConvergence=0.0f;
    rasterize_scene(scene,rgba555,alpha_out,depth_out);
}
/* The scene drawn for both eyes of a stereo screen: the left eye's picture
 * into left, the right's into right, shifted apart by strength (the 3D
 * slider) around the scene's followed convergence distance. */
float NitroPort_Gx3dFollowConvergence(const NitroGx3dScene *scene)
{
    return follow_convergence(scene);
}
float NitroPort_Gx3dStereoFit(const NitroGx3dScene *scene,float slider,float *convergence)
{
    static float sFitted;   /* (the strength at the full slider, followed) */
    float c=follow_convergence(scene),target;

    if(convergence)*convergence=c;
    if(sConvFlatScenes!=0 || !(sConvFar>sConvNear*1.001f)){
        /* (no perspective vertices: nothing to fit; the last one kept) */
        target=sFitted;
    }else{
        /* the shift is s * 128 * (1 - c / w) pixels: from near to far,
         * s * 128 * c * (1 / near - 1 / far) */
        target=NITRO_GX3D_STEREO_SPAN/(128.0f*c*(1.0f/sConvNear-1.0f/sConvFar));
        if(target>2.0f)target=2.0f;
    }
    if(sFitted<=0.0f)sFitted=target;
    else sFitted+=(target-sFitted)*CONV_FOLLOW;
    return sFitted*slider;
}
void NitroPort_Gx3dRasterizeSceneStereo(const NitroGx3dScene *scene,float strength,
                                        uint16_t *left,uint8_t *leftAlpha,
                                        uint16_t *right,uint8_t *rightAlpha)
{
    if(!scene||!left||!leftAlpha||!right||!rightAlpha)return;
    sConvergence=follow_convergence(scene);
    sStereo=-strength;
    rasterize_scene(scene,left,leftAlpha,NULL);
    sStereo=strength;
    rasterize_scene(scene,right,rightAlpha,NULL);
    sStereo=0.0f;
}
static void rasterize_scene(const NitroGx3dScene *scene,uint16_t *rgba555,
                            uint8_t *alpha_out,uint32_t *depth_out)
{
    uint32_t clear,depth;
    size_t i;
    if(!rgba555 || !scene)return;
    clear=rd32(scene->regs3d+0x30);   /* (CLEAR_COLOR, 0x4000350) */
    depth=rd16(scene->regs3d+0x34)&0x7fff;   /* (CLEAR_DEPTH, 0x4000354) */
    /* CLEAR_DEPTH 15-bit maps to 24-bit Z; clear alpha 0 keeps BG0 transparent. */
    for(i=0;i<W*H;i++){
        sDepth[i]=depth*0x200u;
        rgba555[i]=(uint16_t)((clear&0x7fff)|(((clear>>16)&31)?0x8000:0));
        sAlpha[i]=(uint8_t)((clear>>16)&31);
        sTranslucentId[i]=NO_TRANSLUCENT;
        sOpaqueId[i]=0xFF;
    }
    sWBuffer=(scene->swap_param&2u)!=0;
    sDisp3dCnt=scene->disp3dcnt;
    sToonTable=scene->regs3d+0x60;
    skips_clear();
    if(scene->count){
        /* The DS's order: opaque polygons, then translucent ones (sorted
         * by screen line unless the game sorts them itself). */
        static uint16_t order[NITRO_GX3D_MAX_TRIANGLES],scratch[NITRO_GX3D_MAX_TRIANGLES];
        size_t n=NitroPort_Gx3dDrawOrder(scene,order,scratch);
        NitroPort_Gx3dMapTextureBanks(&sBanks);
        for(i=0;i<n;i++)raster_triangle(&scene->triangles[order[i]],order[i],rgba555);
    }
    {
        NitroGx3dEdgeSetup edges;
        NitroPort_Gx3dEdgeSetup(&edges);
        if(edges.enabled){
            for(i=0;i<W*H;i++)
                sDepthId[i]=(sDepth[i]&0xFFFFFFu)|((uint32_t)sOpaqueId[i]<<24);
            NitroPort_Gx3dMarkEdges(rgba555,sAlpha,sDepthId,&edges,NULL);
        }
    }
    if(depth_out)memcpy(depth_out,sDepth,sizeof(sDepth));
    if(alpha_out)memcpy(alpha_out,sAlpha,sizeof(sAlpha));
}

/* Compatibility wrapper for original Stage 1 callers; GPU worker should
 * always use AcquireScene/ReleaseScene directly, never this shortcut. */
void NitroPort_Gx3dRasterize(uint16_t *rgba555,uint32_t *depth_out)
{
    uint32_t serial=0;
    const NitroGx3dScene *scene=NitroPort_Gx3dAcquireScene(&serial);
    if(scene){
        NitroPort_Gx3dRasterizeScene(scene,rgba555,depth_out);
        NitroPort_Gx3dReleaseScene(scene);
    }else{
        /* No SWAP yet; preserve the original clear-only result. */
        NitroPort_Gx3dRasterizeScene(NitroPort_Gx3dScene(),rgba555,depth_out);
    }
}
