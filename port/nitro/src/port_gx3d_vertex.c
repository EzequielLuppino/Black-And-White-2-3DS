#include <nitro_port_gx3d_vertex.h>
#include <string.h>
#include <math.h>
/* The 5-bit to 8-bit expansion for vertex colours before the PICA
 * interpolates them (NitroPort_Gx3dSetColorExpand): 0 = v<<3, 1 =
 * (v<<3)|(v>>2) (the default, bit replication), 2 = round(v*255/31).
 * The choice shifts every interpolated value by up to four levels and so
 * moves where the iso-lines cross; it is a measurement switch. */
static int sColorExpand = 1;
void NitroPort_Gx3dSetColorExpand(int mode)
{
    sColorExpand = mode;
}
static uint8_t color8(unsigned v)
{
    unsigned w;

    if (sColorExpand == 0) {
        w = v << 3;
    } else if (sColorExpand == 2) {
        w = (v * 255u + 15u) / 31u;
    } else {
        w = (v << 3) | (v >> 2);
    }
    if (w > 255u) {
        w = 255u;
    }
    return (uint8_t)w;
}
/* The DS's TOON table maps a vertex colour to its stylised shade: the red
 * channel indexes an entry of the 32-entry table (RGB555), whose three
 * channels replace the vertex colour's. port_gx3d_raster.c does this per
 * pixel in 6-bit space; doing it here instead, once a vertex and with the
 * same arithmetic, leaves both renderers agreeing on what is shaded, and
 * lets the PICA's combiner modulate the texel exactly as the DS does. */
static unsigned widen5_toon(unsigned v)
{
    return (v<<1)|(v!=0);
}
/* One channel of a TOON_TABLE entry, in 6 bits. */
static unsigned toon_entry6(uint16_t c,int shift)
{
    return widen5_toon(((unsigned)c>>shift)&31u);
}
/* A vertex colour (COLOR's RGB555) through the scene's TOON table: what
 * replaces it under toon shading (POLYGON_ATTR mode 2, DISP3DCNT bit 1 off),
 * repacked as RGB555 for the combiner. The entry is picked by the red as
 * port_gx3d_raster.c's toon_vertex does. Highlight shading (bit 1 on, which
 * adds its entry after the texture instead) isn't modelled: no scene drawn
 * here asks for it yet. */
static uint16_t toon_shade_color(const uint8_t *table,uint16_t rgb5)
{
    unsigned index=widen5_toon(((unsigned)rgb5>>10)&31u);
    const uint8_t *entry=&table[(index>>1)*2];
    uint16_t tc=(uint16_t)(entry[0]|((uint16_t)entry[1]<<8));

    return (uint16_t)((toon_entry6(tc,10)>>1)|((toon_entry6(tc,5)>>1)<<5)|
                      ((toon_entry6(tc,0)>>1)<<10));
}

/* The TOON_TABLE entries of the scene being built (its regs3d + 0x60),
 * and whether the current polygon asks for toon shading (POLYGON_ATTR mode
 * 2 with DISP3DCNT bit 1 clear): GBATEK replaces a vertex colour with the
 * table entry its red channel indexes, which is what makes the title's pale
 * pre-lit whites come out dark blue as on the DS. */
static const uint8_t *sToonTable;
static int sToonPolygon;
/* NitroPort_Gx3dSetColorSwap (the vswap debug command): photograph the
 * other red/blue order on a held title frame. The correct order is the
 * default; this flips it. */
static int sColorOther;

void NitroPort_Gx3dSetColorSwap(int on)
{
    sColorOther=on!=0;
}

/* The four colour bytes for a vertex's RGB555 colour and alpha. The
 * attribute's bytes are red first (RGBA), while the DS's RGB555 keeps red
 * in its low five bits and blue in bits 10-14: red goes in the first byte.
 * Writing blue first swapped red and blue in every vertex colour. The
 * title's crystals, strongly tinted, had that undone by the published
 * buffer's own swap (port_gx3d_image.c), but Kyurem's white vertex colour
 * left only its texture, which came out brown (2026-11-24). */
/* The vertex colour quantised to the DS's 6-bit internal space after the
 * 5-to-8 widening (NitroPort_Gx3dSetVertex6): the PICA interpolates eight
 * bits, the DS six, so this coarsens the ramp the interpolator works on and
 * moves where the iso-lines cross. A measurement switch. */
static int sVertex6;
void NitroPort_Gx3dSetVertex6(int on)
{
    sVertex6 = on != 0;
}
static uint8_t quant6(uint8_t v)
{
    unsigned q;

    if (!sVertex6) {
        return v;
    }
    q = ((unsigned)v * 63u + 127u) / 255u;   /* to 6 bits */
    return (uint8_t)((q * 255u + 31u) / 63u); /* and back to 8 */
}
/* (each scene's, color_tables) quant6(color8(v)) and color8(v) for the 32
 * values of a channel, and whether red and blue trade places: the same
 * results as working them out each vertex, under the modes the scene is
 * built with, without the modes' tests and divisions four times a vertex */
static uint8_t sChannel8[32], sAlpha8[32];
static int sTablesOther;
/* (and each RGB555 colour's three bytes, as write_color stores them, in
 * a word's low three bytes: one lookup a vertex instead of three and the
 * modes' tests. Made again only when the channels' values or the order
 * changed.) */
static uint32_t sColor24[32768];
static uint8_t sColor24Of[33];
static int sColor24Made;
static void color_tables(void)
{
    /* (made again only when the modes it's made from changed: called for
     * each of the GPU path's draws, 13-18 a field scene, it was 46,000
     * instructions a scene doing the same each time, 2026-12-29) */
    static int sMade, sMadeExpand, sMadeVertex6, sMadeOther;
    unsigned v;
    if(sMade && sMadeExpand==sColorExpand && sMadeVertex6==sVertex6 && sMadeOther==sColorOther)return;
    sMade=1;sMadeExpand=sColorExpand;sMadeVertex6=sVertex6;sMadeOther=sColorOther;
    for(v=0;v<32u;v++){
        sChannel8[v]=quant6(color8(v));
        sAlpha8[v]=color8(v);
    }
    sTablesOther=sColorOther;
    if(!sColor24Made || sColor24Of[32]!=(uint8_t)(sTablesOther!=0) || memcmp(sColor24Of,sChannel8,32)!=0){
        unsigned c;
        for(c=0;c<32768u;c++){
            unsigned low=c&31u,high=(c>>10)&31u;
            sColor24[c]=(uint32_t)sChannel8[sTablesOther?high:low]|
                        ((uint32_t)sChannel8[(c>>5)&31u]<<8)|
                        ((uint32_t)sChannel8[sTablesOther?low:high]<<16);
        }
        memcpy(sColor24Of,sChannel8,32);
        sColor24Of[32]=(uint8_t)(sTablesOther!=0);
        sColor24Made=1;
    }
}
static void write_color(uint8_t color[4],uint16_t rgb5,uint8_t alpha)
{
    unsigned low=rgb5&31u;
    unsigned high=(rgb5>>10)&31u;

    color[0]=sChannel8[sTablesOther?high:low];
    color[1]=sChannel8[(rgb5>>5)&31u];
    color[2]=sChannel8[sTablesOther?low:high];
    color[3]=alpha;
}


/* PICA depth is mapped to 0 (near) ... 1 (far) by citro3d's
 * viewport mapping. With GPU_LESS and a maximum-depth clear, near wins. */
float NitroPort_Gx3dDepthValue(const NitroGx3dVertex *vertex,
                              uint32_t swap_param)
{
    float d;
    if (!vertex) return 1.0f;
    /* W-buffer (SWAP_BUFFERS bit 1): the DS stores W itself, 20.12 fixed
     * point in its 24-bit depth buffer (as melonDS does), so depth runs
     * to W = 4096.0. The title screen's Giratina is 300 units away. */
    d = (swap_param & 2u)
        ? ((float)vertex->clip[3] / 16777215.0f)
        : ((float)vertex->depth / 16777215.0f);
    return d < 0.0f ? 0.0f : d > 1.0f ? 1.0f : d;
}
/* The GPU's clip-space z for a vertex. Z-buffer scenes: depth * W, so the
 * PICA's z / W gives the DS depth (C3D_DepthMap(true, -1, 0)). W-buffer
 * scenes (SWAP_BUFFERS bit 1): the PICA is put in its own W-buffer mode
 * (C3D_DepthMap(false, -1, 0)), where the stored depth is z / W
 * interpolated across the screen times the perspective-correct W. Giving
 * z the depth itself makes that the perspective-correct DS W, as the DS
 * stores it. Interpolating W linearly instead (the Z-buffer mode with
 * z = depth * W) puts the middle of a big polygon too far away, and the
 * intro's tunnel and Giratina came out with holes and slivers. */
float NitroPort_Gx3dClipZ(const NitroGx3dVertex *vertex,uint32_t swap_param)
{
    float d=NitroPort_Gx3dDepthValue(vertex,swap_param);
    if(swap_param&2u)return -d;
    return -d*((float)vertex->clip[3]/4096.0f);
}
size_t NitroPort_Gx3dCountDroppedTriangles(const NitroGx3dScene *scene,
                                            size_t capacity)
{
    size_t i, eligible = 0, fits;
    if (!scene) return 0;
    if (capacity > NITRO_GX3D_PICA_MAX_VERTICES)
        capacity = NITRO_GX3D_PICA_MAX_VERTICES;
    for (i = 0; i < scene->count; i++) {
        if (((scene->triangles[i].polygon_attr >> 16) & 31u) == 31u)
            ++eligible;
    }
    fits = capacity / 3u;
    return eligible > fits ? eligible - fits : 0u;
}
size_t NitroPort_Gx3dBuildOpaqueVertices(const NitroGx3dScene *scene,
                                         NitroGx3dGpuVertex *out,
                                         size_t capacity)
{
    size_t i, count=0, k;
    if(!scene||!out)return 0;
    if(capacity>NITRO_GX3D_PICA_MAX_VERTICES)
        capacity=NITRO_GX3D_PICA_MAX_VERTICES;
    color_tables();
    for(i=0;i<scene->count && count+3<=capacity;i++){
        const NitroGx3dTriangle *tri=&scene->triangles[i];
        unsigned alpha=(tri->polygon_attr>>16)&31u;

        /* Polygon mode 2 is toon shading unless highlight is on. */
        sToonPolygon=(((tri->polygon_attr>>4)&3u)==2u)&&!(scene->disp3dcnt&2u);
        float tw=(float)(8u<<((tri->texture_param>>20)&7u));
        float th=(float)(8u<<((tri->texture_param>>23)&7u));
        /* PR1 renders every opaque polygon as untextured vertex colour,
         * INCLUDING polygons whose original material is textured. Dropping
         * them would hide almost all overworld model geometry. Texture
         * mapping and per-texel transparency follow in PR2/PR3. */
        if(alpha!=31u)continue;
        for(k=0;k<3;k++){
            const NitroGx3dVertex *v=&tri->v[k];
            NitroGx3dGpuVertex *dst=&out[count++];
            float w=v->clip[3]/4096.0f;
            float x=v->x/256.0f;
            float y=v->y/256.0f;
            /* Map final DS pixels into NDC without applying the DS viewport
             * twice. PICA uses 0 for near and -1 for far (reverse depth). */
            float ndc_x=x/128.0f-1.0f;
            float ndc_y=1.0f-y/96.0f;
            /* W scenes still approximate DS W depth. PICA's stored depth
             * increases with distance; GPU_LESS and a maximum clear ensure
             * a nearer triangle occludes one farther away. */
            dst->position[0]=ndc_x*w;
            dst->position[1]=ndc_y*w;
            dst->position[2]=NitroPort_Gx3dClipZ(v,scene->swap_param);
            dst->position[3]=w;
            {
                uint16_t rgb5=v->color;

                if(sToonPolygon&&sToonTable!=NULL){
                    rgb5=toon_shade_color(sToonTable,rgb5);
                }
                write_color(dst->color,rgb5,255);
            }
            dst->uv[0]=v->s/tw;
            dst->uv[1]=v->t/th;
        }
    }
    return count;
}

/* A translucent polygon, as the DS sorts them: alpha 1-30, or a texture
 * with alpha (A3I5, A5I3). Other textures' transparent texels (colour 0,
 * direct colour, compressed) are simply not drawn: those polygons draw
 * with the opaque ones. */
int NitroPort_Gx3dTriangleTranslucent(const NitroGx3dTriangle *tri)
{
    unsigned fmt=(tri->texture_param>>26)&7u;
    unsigned alpha=(tri->polygon_attr>>16)&31u;
    return (alpha>0u && alpha<31u) || fmt==1u || fmt==6u;
}

/* The order the DS draws a scene's triangles in: opaque polygons first,
 * then translucent ones, as submitted, except that with SWAP_BUFFERS
 * bit 0 clear (automatic sorting) translucent polygons go by their bottom
 * screen line, then their top line (a stable sort: ties keep their order).
 * Opaque polygons keep their order here: the depth test decides between
 * them. (melonDS sorts them by line too; only ties of equal depth could
 * tell the difference.) */
size_t NitroPort_Gx3dDrawOrder(const NitroGx3dScene *scene,uint16_t *order,uint16_t *scratch)
{
    size_t i,n=0,first,count=0,width;
    if(!scene)return 0;
    /* (each triangle looked at once: the opaque ones into order as they
     * come, the translucent ones into scratch, then after them. Two looks,
     * the scene's triangles read twice, were a tenth of a heavy scene's
     * preparing on the console, Amity Square's lake, 2026-11-09.) */
    for(i=0;i<scene->count;i++){
        if(NitroPort_Gx3dTriangleTranslucent(&scene->triangles[i]))scratch[count++]=(uint16_t)i;
        else order[n++]=(uint16_t)i;
    }
    first=n;
    memcpy(order+first,scratch,count*sizeof(*order));
    n+=count;
    if(scene->swap_param&1u || count<2)return n;
    /* Bottom-up merge sort of order[first..n): stable. */
    for(width=1;width<count;width*=2){
        uint16_t *src=order+first;
        size_t lo;
        for(lo=0;lo<count;lo+=2*width){
            size_t mid=lo+width<count?lo+width:count;
            size_t hi=lo+2*width<count?lo+2*width:count;
            size_t a=lo,b=mid,k=lo;
            while(a<mid && b<hi){
                if(scene->triangles[src[b]].sort_key<scene->triangles[src[a]].sort_key)
                    scratch[k++]=src[b++];
                else scratch[k++]=src[a++];
            }
            while(a<mid)scratch[k++]=src[a++];
            while(b<hi)scratch[k++]=src[b++];
        }
        memcpy(src,scratch,count*sizeof(*src));
    }
    return n;
}

/* Each edge of a screen-space triangle moved out by a tenth of a pixel
 * (corners by at most three times that). The DS's rasterizer covers the
 * pixels on a shared edge from both sides, so where two models' vertices
 * don't quite meet nothing shows through; the 3DS's GPU, which covers a
 * pixel only when its centre is inside, showed dots of background there. */
#define EXPAND_PX 0.1f
void NitroPort_Gx3dExpandTriangle(const float sx[3],const float sy[3],float dx[3],float dy[3])
{
    float nx[3],ny[3],area,side;
    int i;
    area=(sx[1]-sx[0])*(sy[2]-sy[0])-(sy[1]-sy[0])*(sx[2]-sx[0]);
    if(area>-1e-6f && area<1e-6f){
        for(i=0;i<3;i++)dx[i]=dy[i]=0.0f;
        return;
    }
    /* (one division an edge and one a corner, their results multiplied
     * in: half the divisions, which were most of this on the console's
     * VFP (a division ~19 cycles, the core waiting); the corners come out
     * the same to a few millionths of a tenth of a pixel) */
    side=area>0?1.0f:-1.0f;
    for(i=0;i<3;i++){
        int j=i==2?0:i+1;
        float ex=sx[j]-sx[i],ey=sy[j]-sy[i],len=sqrtf(ex*ex+ey*ey),inv;
        if(len<1e-6f){
            for(i=0;i<3;i++)dx[i]=dy[i]=0.0f;
            return;
        }
        /* Outward normal: right of the edge for one winding, left for the other. */
        inv=side/len;
        nx[i]= ey*inv;
        ny[i]=-ex*inv;
    }
    for(i=0;i<3;i++){
        int p=i==0?2:i-1;   /* the edge ending at vertex i */
        float denom=1.0f+nx[p]*nx[i]+ny[p]*ny[i];
        float mx,my,m2,f,limit=3.0f*EXPAND_PX;
        if(denom<1e-3f)denom=1e-3f;
        f=EXPAND_PX/denom;
        mx=(nx[p]+nx[i])*f;
        my=(ny[p]+ny[i])*f;
        m2=mx*mx+my*my;
        if(m2>limit*limit){float k=limit/sqrtf(m2);mx*=k;my*=k;}
        dx[i]=mx;dy[i]=my;
    }
}

/* NitroPort_Gx3dExpandTriangle for the GPU's vertex build, the same
 * offsets (to a few parts in ten million) for less of the console's VFP
 * time: its edges' length tests on the vertices' integer coordinates
 * (16.8: no edge under the float test's 1e-6 is longer than 0), whose
 * float tests each wait for the VFP's pipeline; and one division
 * for the three edges' 1/length and one for the three corners' factors,
 * by the product's reciprocal (a division ~19 cycles, the core waiting). */
static void expand_fixed(const NitroGx3dVertex *v,const float sx[3],const float sy[3],float dx[3],float dy[3])
{
    /* (the area as NitroPort_Gx3dExpandTriangle works it out, in floats:
     * a sliver's rounds to 0 there, and is left as it is) */
    float area=(sx[1]-sx[0])*(sy[2]-sy[0])-(sy[1]-sy[0])*(sx[2]-sx[0]);
    float nx[3],ny[3],len[3],den[3],r;
    int i;
    if((area>-1e-6f && area<1e-6f) || (v[1].x==v[0].x && v[1].y==v[0].y) || (v[2].x==v[1].x && v[2].y==v[1].y) ||
       (v[0].x==v[2].x && v[0].y==v[2].y)){
        for(i=0;i<3;i++)dx[i]=dy[i]=0.0f;
        return;
    }
    for(i=0;i<3;i++){
        int j=i==2?0:i+1;
        float ex=sx[j]-sx[i],ey=sy[j]-sy[i];
        nx[i]=ey;
        ny[i]=-ex;
        len[i]=sqrtf(ex*ex+ey*ey);
    }
    r=(area>0?1.0f:-1.0f)/(len[0]*len[1]*len[2]);
    {
        float inv0=len[1]*len[2]*r,inv1=len[0]*len[2]*r,inv2=len[0]*len[1]*r;
        nx[0]*=inv0;ny[0]*=inv0;
        nx[1]*=inv1;ny[1]*=inv1;
        nx[2]*=inv2;ny[2]*=inv2;
    }
    for(i=0;i<3;i++){
        int p=i==0?2:i-1;   /* the edge ending at vertex i */
        float d=1.0f+nx[p]*nx[i]+ny[p]*ny[i];
        den[i]=d<1e-3f?1e-3f:d;
    }
    r=EXPAND_PX/(den[0]*den[1]*den[2]);
    for(i=0;i<3;i++){
        int p=i==0?2:i-1;
        float f=(i==0?den[1]*den[2]:i==1?den[0]*den[2]:den[0]*den[1])*r;
        float mx=(nx[p]+nx[i])*f,my=(ny[p]+ny[i])*f,m2=mx*mx+my*my;
        const float limit=3.0f*EXPAND_PX;
        if(m2>limit*limit){float k=limit/sqrtf(m2);mx*=k;my*=k;}
        dx[i]=mx;dy[i]=my;
    }
}

/* PIXEL PERFECT's sprites (the people, the Pokémon, the item balls: the
 * game's billboards, each a textured quad facing the camera, all three
 * corners at one depth) a texel a pixel, their texels on the screen's
 * pixels. Where the field is at the DS's pixel size (the scene 240 lines
 * tall: a DS pixel a screen pixel) the camera's perspective still makes
 * them a little bigger or smaller than their texels (a person near the
 * screen's bottom 32 texels over 35.7 pixels), and wherever they stand a
 * fraction of a pixel off: the DS's nearest-texel drawing doubles or drops
 * a texel here and there, and the smooth 3D (drawn 2x2 and averaged)
 * blends the texels' edges into the pixels beside them, blurring the
 * pixel art. Laid out at a texel a pixel instead, the texture's bottom
 * middle (the feet) on the nearest pixel corner to where it was, each
 * texel covers whole pixels and stays sharp, smooth 3D or not. Only quads
 * near their texels' size (a sprite scaled on purpose, a Pokémon growing
 * out of its ball, is left as it is), not mirrored differently each way.
 * With an orthographic camera (the interiors: the Pokémon Centers, the
 * shops, Eterna's gym) every polygon is at one depth and about a texel a
 * pixel, the room's floor, fences and paths as much as its people: each
 * laid out on its own nearest pixel, they came apart (Gardenia's gym in
 * pieces, 2026-10-30). There only the people's: lit (the rooms' own
 * polygons never are, in every interior looked at) and the whole of their
 * texture, once (sprite_whole); left as they were, they were a fraction
 * of a pixel off and soft with the smooth 3D. sx/sy: the triangle's
 * corners in the DS's units, changed if so. */
/* A person's: lit, its texture once over, from corner to corner. */
static int sprite_whole(const NitroGx3dTriangle *tri,float tw,float th)
{
    float s0=tri->v[0].s,s1=s0,t0=tri->v[0].t,t1=t0;
    int k;
    if(!(tri->polygon_attr&15u))return 0;
    for(k=1;k<3;k++){
        if(tri->v[k].s<s0)s0=tri->v[k].s;
        if(tri->v[k].s>s1)s1=tri->v[k].s;
        if(tri->v[k].t<t0)t0=tri->v[k].t;
        if(tri->v[k].t>t1)t1=tri->v[k].t;
    }
    return fabsf(s0)<0.05f && fabsf(s1-tw)<0.05f && fabsf(t0)<0.05f && fabsf(t1-th)<0.05f;
}
static int orthographic(const NitroGx3dScene *scene)
{
    /* (w the same wherever a point is: the projection's last column
     * 0, 0, 0, w; rows as the DS's) */
    return scene->projection[3]==0 && scene->projection[7]==0 && scene->projection[11]==0 &&
           scene->projection[15]!=0;
}
/* (PIXEL PERFECT's sprites) Where a sprite moving by a fraction of a pixel
 * a frame goes that way: on the half pixel only while it's within a sixth
 * of a pixel of it (a third of the time as it goes by), on the nearest
 * whole pixel the rest. A third of a pixel off its ground at most (whole
 * pixels alone: half a pixel, the jiggle), and soft a third of the time
 * instead of half (2026-10-30: the half pixels' softness asked a little
 * less). A 64th on: drawn as it is, the pixels' middles on half a pixel's
 * would fall on the texels' edges exactly. */
static float soft_place(float at)
{
    float whole=floorf(at), part=at-whole;
    if(part>=1.0f/3.0f && part<2.0f/3.0f)return whole+0.5f+1.0f/64.0f;
    return floorf(at+0.5f);
}
/* (PIXEL PERFECT's sprites) The scale a sprite is laid out at, from its
 * own (its texels' size in pixels, the camera's perspective): a texel a
 * pixel from 0.9 to 1.2, its own below 0.75 or above 1.4 (scaled on
 * purpose: a Pokémon growing out of its ball), and in between eased from
 * one to the other. Not a texel a pixel from 0.85 and its own below: the
 * people and berry trees under Route 206's bridge, further from the camera
 * than the road's, are around 0.85, and jumped by a seventh between their
 * own size and a texel a pixel as they went up and down the screen
 * (2026-11-02); the road's own at the screen's top are 0.89. */
#define SPRITE_OWN_BELOW 0.75f
#define SPRITE_TEXEL_FROM 0.9f
#define SPRITE_TEXEL_TO 1.2f
#define SPRITE_OWN_ABOVE 1.4f
static float sprite_scale(float own)
{
    if(own<SPRITE_TEXEL_FROM)
        return SPRITE_OWN_BELOW+(own-SPRITE_OWN_BELOW)*((1.0f-SPRITE_OWN_BELOW)/(SPRITE_TEXEL_FROM-SPRITE_OWN_BELOW));
    if(own>SPRITE_TEXEL_TO)
        return 1.0f+(own-SPRITE_TEXEL_TO)*((SPRITE_OWN_ABOVE-1.0f)/(SPRITE_OWN_ABOVE-SPRITE_TEXEL_TO));
    return 1.0f;
}
static int sprite_texel_a_pixel(const NitroGx3dScene *scene,const NitroGx3dTriangle *tri,
                                float tw,float th,float *sx,float *sy)
{
    const NitroGx3dVertex *v=tri->v;
    float fx,fy,px[3],py[3],ds1,dt1,ds2,dt2,det,a,b,e,f,x0,y0,ax,ay,ar,anchor_t;
    float sa,sf,scale;
    int k;
    if(!scene || scene->screen_height!=240u || ((tri->texture_param>>26)&7u)==0u)return 0;
    if(orthographic(scene) && !sprite_whole(tri,tw,th))return 0;
    if(v[0].clip[3]!=v[1].clip[3] || v[0].clip[3]!=v[2].clip[3] || v[0].clip[3]<=0)return 0;
    /* (screen pixels: the view's width over the DS's 256 units, its 240 lines over 192) */
    fx=(float)scene->screen_width/256.0f;
    fy=240.0f/192.0f;
    for(k=0;k<3;k++){px[k]=v[k].x/256.0f*fx;py[k]=v[k].y/256.0f*fy;}
    ds1=v[1].s-v[0].s;dt1=v[1].t-v[0].t;ds2=v[2].s-v[0].s;dt2=v[2].t-v[0].t;
    det=ds1*dt2-ds2*dt1;
    if(det>-1e-3f && det<1e-3f)return 0;
    /* screen = (a s + b t, e s + f t) + origin */
    a=((px[1]-px[0])*dt2-(px[2]-px[0])*dt1)/det;
    b=((px[2]-px[0])*ds1-(px[1]-px[0])*ds2)/det;
    e=((py[1]-py[0])*dt2-(py[2]-py[0])*dt1)/det;
    f=((py[2]-py[0])*ds1-(py[1]-py[0])*ds2)/det;
    ax=a<0?-a:a; ay=f<0?-f:f;
    if(ax<SPRITE_OWN_BELOW || ax>SPRITE_OWN_ABOVE || ay<SPRITE_OWN_BELOW || ay>SPRITE_OWN_ABOVE)return 0;   /* (scaled on purpose) */
    if((b<0?-b:b)>0.02f*ax || (e<0?-e:e)>0.02f*ay)return 0;           /* (not upright) */
    ar=ax-ay; if(ar<0)ar=-ar; if(ar>0.1f)return 0;
    scale=sprite_scale(0.5f*(ax+ay));
    sa=a<0?-scale:scale; sf=f<0?-scale:scale;
    x0=px[0]-a*v[0].s-b*v[0].t;
    y0=py[0]-e*v[0].s-f*v[0].t;
    /* the texture's bottom middle: its feet, on a pixel's corner; moving
     * with the ground by a fraction of a pixel a frame (soft, port_gx3d.c's
     * soft_of), by half pixels that way (soft_place): drawn 2x2 (the
     * remaster's smooth 3D), a texel is then still two by two of those
     * pixels, and scaled down, sharp or half a pixel soft. */
    anchor_t=f>0?th:0.0f;
    ax=x0+a*(tw*0.5f);
    ay=y0+f*anchor_t;
    ax=(tri->soft&NITRO_GX3D_SOFT_X)?soft_place(ax):floorf(ax+0.5f);
    ay=(tri->soft&NITRO_GX3D_SOFT_Y)?soft_place(ay):floorf(ay+0.5f);
    for(k=0;k<3;k++){
        sx[k]=(ax+sa*(v[k].s-tw*0.5f))/fx;
        sy[k]=(ay+sf*(v[k].t-anchor_t))/fy;
    }
    return 1;
}

/* (itw, ith: one over the texture's size, a power of two: v->s / tw is
 * v->s times that, exactly, worked out once a triangle instead of two
 * divisions for each of its vertices) */
/* (Returns the vertex's depth, as NitroPort_Gx3dBuildBatchesDepths gives
 * it. The divisions by 96 and by the depth's 16777215 as multiplications
 * by their reciprocals: the same to a part in ten million, in the same
 * order, without the VFP's slow divisions, two a vertex.) */
static float put_vertex_toon(NitroGx3dGpuVertex *dst,const NitroGx3dVertex *v,
                             uint32_t swap_param,unsigned alpha,float itw,float ith,
                             float sx,float sy,const uint8_t *toon);
/* (the toon state the build before left: the shadows' and the profile's
 * vertices) */
static float put_vertex(NitroGx3dGpuVertex *dst,const NitroGx3dVertex *v,
                        uint32_t swap_param,unsigned alpha,float itw,float ith,
                        float sx,float sy)
{
    return put_vertex_toon(dst,v,swap_param,alpha,itw,ith,sx,sy,sToonPolygon?sToonTable:NULL);
}
/* toon: the toon table for a toon-shaded polygon, else NULL (the build's
 * own, not the statics': the build runs on two threads at once) */
static float put_vertex_toon(NitroGx3dGpuVertex *dst,const NitroGx3dVertex *v,
                             uint32_t swap_param,unsigned alpha,float itw,float ith,
                             float sx,float sy,const uint8_t *toon)
{
    float w=v->clip[3]/4096.0f;
    float ndc_x=sx/128.0f-1.0f;
    float ndc_y=1.0f-sy*(1.0f/96.0f);
    float d;
    dst->position[0]=ndc_x*w;
    dst->position[1]=ndc_y*w;
    /* NitroPort_Gx3dClipZ's, clamped to 0-1 on the integers (the same:
     * the scale is positive), and w > 0 tested on clip[3] (w is it over
     * 4096) */
    {
        int32_t z=(swap_param&2u)?v->clip[3]:(v->depth>16777215u?16777215:(int32_t)v->depth);
        z=z<0?0:z>16777215?16777215:z;
        d=(float)z*(1.0f/16777215.0f);
    }
    if(swap_param&2u){
        dst->position[2]=-d;
    }else{
        dst->position[2]=-d*w;
        if(v->clip[3]<=0)d=0.0f;
    }
    dst->position[3]=w;
    {
        uint16_t rgb5=v->color;

        uint32_t rgba;

        if(toon!=NULL){
            rgb5=toon_shade_color(toon,rgb5);
        }
        /* (write_color's bytes, from color_tables' table) */
        rgba=sColor24[rgb5&0x7FFFu]|((uint32_t)sAlpha8[alpha&31u]<<24);
        memcpy(dst->color,&rgba,4);
    }
    /* Texels: (s / width, t / height) samples DS texel (s, t), see
     * NitroPort_Gx3dTileRGBA8. */
    dst->uv[0]=v->s*itw;
    dst->uv[1]=v->t*ith;
    return d;
}

/* One over a texture's size (8 << n texels, n 0-7): exactly what
 * 1.0f / (8 << n) is, without dividing (two a triangle). */
static const float sInverseSize[8]={
    1.0f/8.0f,1.0f/16.0f,1.0f/32.0f,1.0f/64.0f,1.0f/128.0f,1.0f/256.0f,1.0f/512.0f,1.0f/1024.0f
};

/* What decides the GPU state of a batch. */
static void batch_state(const NitroGx3dTriangle *tri,uint32_t *param,
                        uint32_t *palette,uint32_t *attr)
{
    unsigned fmt=(tri->texture_param>>26)&7u;
    *param=fmt?tri->texture_param:0u;
    *palette=(fmt && fmt!=7u)?tri->palette_base:0u;
    /* The mode, depth bits, alpha, and bit 15: fog on the polygon. */
    *attr=tri->polygon_attr&((3u<<4)|(1u<<11)|(1u<<14)|(1u<<15)|(31u<<16));
}

size_t NitroPort_Gx3dBuildBatches(const NitroGx3dScene *scene,
                                  NitroGx3dGpuVertex *out, size_t capacity,
                                  NitroGx3dBatch *batches, size_t max_batches,
                                  size_t *batch_count, unsigned *dropped)
{
    return NitroPort_Gx3dBuildBatchesDepths(scene,out,capacity,batches,max_batches,batch_count,dropped,NULL);
}

/* 1/W as a plane over the screen, from the triangle's own three vertices
 * (pixels): inv_w(x, y) = p[0] x + p[1] y + p[2]. Returns 0 for a
 * degenerate triangle (the vertices' own values are used then). */
static int invw_plane(const NitroGx3dTriangle *tri,const float sx[3],const float sy[3],float p[3])
{
    float x1=sx[1]-sx[0],y1=sy[1]-sy[0],x2=sx[2]-sx[0],y2=sy[2]-sy[0];
    float w0=tri->v[0].inv_w,w1=tri->v[1].inv_w-w0,w2=tri->v[2].inv_w-w0;
    float det=x1*y2-x2*y1,inv;
    if(det>-1e-3f && det<1e-3f)return 0;
    inv=1.0f/det;
    p[0]=(w1*y2-w2*y1)*inv;
    p[1]=(x1*w2-x2*w1)*inv;
    p[2]=w0-p[0]*sx[0]-p[1]*sy[0];
    return 1;
}

size_t NitroPort_Gx3dBuildBatchesDepths(const NitroGx3dScene *scene,
                                        NitroGx3dGpuVertex *out, size_t capacity,
                                        NitroGx3dBatch *batches, size_t max_batches,
                                        size_t *batch_count, unsigned *dropped,
                                        float *depth)
{
    static uint16_t order[NITRO_GX3D_MAX_TRIANGLES],scratch[NITRO_GX3D_MAX_TRIANGLES];
    return NitroPort_Gx3dBuildBatchesDepthsScratch(scene,out,capacity,batches,max_batches,batch_count,dropped,depth,
                                                   order,scratch);
}

/* (an Old 3DS with the GPU path, main_3ds.c) The triangles' edges not moved
 * out: the GPU path's polygons aren't (each vertex once, shared), and a
 * decal of the CPU path's on one (a path on the ground, the same corners,
 * POLYGON_ATTR's depth-equal test) had its depths from corners moved by a
 * fraction of a pixel: it lost the test here and there, flickering as
 * anything moved, 2026-12-11. The GPU's own drawing leaves no gap between
 * triangles that share an edge. */
volatile int NitroPort_Gx3dNoExpand;
/* One triangle's three vertices into out (and their depths into depth,
 * when it isn't NULL): NitroPort_Gx3dBuildBatchesDepths's per-triangle
 * part, on whichever thread builds it (no statics written). */
static void build_triangle(const NitroGx3dScene *scene,const NitroGx3dTriangle *tri,const uint8_t *toonTable,
                           NitroGx3dGpuVertex *out,float *depth)
{
    unsigned alpha=(tri->polygon_attr>>16)&31u;
    /* Polygon mode 2 is toon shading unless highlight is on. */
    const uint8_t *toon=(((tri->polygon_attr>>4)&3u)==2u)&&!(scene->disp3dcnt&2u)?toonTable:NULL;
    float tw=(float)(8u<<((tri->texture_param>>20)&7u));
    float th=(float)(8u<<((tri->texture_param>>23)&7u));
    float sx[3],sy[3],dx[3],dy[3];
    float itw=sInverseSize[(tri->texture_param>>20)&7u],ith=sInverseSize[(tri->texture_param>>23)&7u];
    int exact=((scene->swap_param&2u)!=0) &&
               (!(scene->disp3dcnt&0x80u) || (scene->disp3dcnt&0x40u));
    float plane[3];
    int have=0;
    unsigned k;
    for(k=0;k<3;k++){sx[k]=tri->v[k].x/256.0f;sy[k]=tri->v[k].y/256.0f;}
    if(sprite_texel_a_pixel(scene,tri,tw,th,sx,sy)){
        /* (its edges on pixel corners: not moved out; the depth is the
         * sprite's own constant, all three corners at one W) */
        for(k=0;k<3;k++){
            float d=put_vertex_toon(&out[k],&tri->v[k],scene->swap_param,alpha,itw,ith,sx[k],sy[k],toon);
            if(depth)depth[k]=exact?-tri->v[k].inv_w:d;
        }
        return;
    }
    {
        /* (the corners move by 0.3 of a pixel at most, each way: a
         * triangle that far inside the screen needs no clamps; on the 16.8
         * integers: x / 256 >= 0.31 is x >= 80, <= 255.68 is x <= 65454,
         * <= 191.68 is y <= 49070) */
        int32_t x0=tri->v[0].x,x1=x0,y0=tri->v[0].y,y1=y0;
        int inside;
        for(k=1;k<3;k++){
            if(tri->v[k].x<x0)x0=tri->v[k].x;
            if(tri->v[k].x>x1)x1=tri->v[k].x;
            if(tri->v[k].y<y0)y0=tri->v[k].y;
            if(tri->v[k].y>y1)y1=tri->v[k].y;
        }
        inside=x0>=80 && x1<=65454 && y0>=80 && y1<=49070;
        if(NitroPort_Gx3dNoExpand){
            for(k=0;k<3;k++)dx[k]=dy[k]=0.0f;
        }else{
            expand_fixed(tri->v,sx,sy,dx,dy);
        }
        if(exact)have=invw_plane(tri,sx,sy,plane);
        for(k=0;k<3;k++){
            /* The PICA clips vertices past the screen's clip volume, and
             * its clip-vertex interpolation of the depth is not the
             * triangle's own (the flash's quads at the screen's edge came
             * out with the wrong depths, 2026-11-14); the CPU rasterizer
             * lets its edges run past the screen and only samples the
             * on-screen pixels. Clamped to the screen, the PICA's triangle
             * keeps its own interpolation. */
            float d;
            if(!inside){
                if(sx[k]+dx[k]<0.0f)dx[k]=-sx[k];
                else if(sx[k]+dx[k]>255.99f)dx[k]=255.99f-sx[k];
                if(sy[k]+dy[k]<0.0f)dy[k]=-sy[k];
                else if(sy[k]+dy[k]>191.99f)dy[k]=191.99f-sy[k];
            }
            d=put_vertex_toon(&out[k],&tri->v[k],scene->swap_param,alpha,itw,ith,sx[k]+dx[k],sy[k]+dy[k],toon);
            if(depth){
                /* The W-buffer's order is 1/W's, and 1/W is affine in
                 * screen space: its plane evaluated where the vertex now
                 * is (the expansion and the screen clamp moved it) is the
                 * depth the PICA interpolates exactly, at float precision
                 * (normalize_depth). */
                if(exact)d=have?-(plane[0]*(sx[k]+dx[k])+plane[1]*(sy[k]+dy[k])+plane[2]):-tri->v[k].inv_w;
                depth[k]=d;
            }
        }
    }
}

size_t NitroPort_Gx3dBuildPlan(const NitroGx3dScene *scene,size_t capacity,
                               NitroGx3dBatch *batches,size_t max_batches,size_t *batch_count,unsigned *dropped,
                               uint16_t *order,uint16_t *scratch,int32_t *at,size_t *triangles)
{
    size_t count=0,nb=0,n,j;
    unsigned lost=0;
    if(batch_count)*batch_count=0;
    if(dropped)*dropped=0;
    if(triangles)*triangles=0;
    if(!scene||!batches||!order||!scratch||!at)return 0;
    /* Its own registers, fixed at SWAP_BUFFERS like everything else here. */
    sToonTable=(const uint8_t *)scene->regs3d+0x60;
    color_tables();
    if(capacity>NITRO_GX3D_PICA_MAX_VERTICES)
        capacity=NITRO_GX3D_PICA_MAX_VERTICES;
    n=NitroPort_Gx3dDrawOrder(scene,order,scratch);
    for(j=0;j<n;j++){
        const NitroGx3dTriangle *tri=&scene->triangles[order[j]];
        unsigned alpha=(tri->polygon_attr>>16)&31u;
        unsigned pass=(unsigned)NitroPort_Gx3dTriangleTranslucent(tri);
        uint32_t param,palette,attr;
        NitroGx3dBatch *batch;
        at[j]=-1;
        if(!alpha)continue;
        batch_state(tri,&param,&palette,&attr);
        /* The polygon ID is part of the state: translucent polygons don't
         * draw over translucent pixels of their own polygon ID, and edge
         * marking outlines opaque ones by ID. */
        attr|=tri->polygon_attr&(63u<<24);
        attr|=tri->polygon_attr&NITRO_GX3D_ATTR_STEREO_FLAT;   /* (drawn without the eyes' shift) */
        batch=nb?&batches[nb-1]:NULL;
        if(!batch || batch->texture_param!=param || batch->palette_base!=palette ||
           batch->polygon_attr!=attr || batch->translucent!=pass){
            if(nb>=max_batches){lost++;continue;}
            batch=&batches[nb++];
            batch->first=(uint32_t)count;
            batch->count=0;
            batch->texture_param=param;
            batch->palette_base=palette;
            batch->polygon_attr=attr;
            batch->translucent=(uint8_t)pass;
        }
        if(count+3>capacity){lost++;continue;}
        at[j]=(int32_t)count;
        count+=3;
        batch->count+=3;
    }
    /* A batch opened for a triangle that then didn't fit stays empty. */
    while(nb && batches[nb-1].count==0)nb--;
    if(batch_count)*batch_count=nb;
    if(dropped)*dropped=lost;
    if(triangles)*triangles=n;
    return count;
}

void NitroPort_Gx3dBuildRange(const NitroGx3dScene *scene,const uint16_t *order,const int32_t *at,
                              size_t first,size_t last,NitroGx3dGpuVertex *out,float *depth,int32_t base)
{
    const uint8_t *toonTable=(const uint8_t *)scene->regs3d+0x60;
    size_t j;
    for(j=first;j<last;j++){
        /* (the triangle after next asked for from memory now: its 152
         * bytes, three cache lines) */
        if(j+2<last){
            const char *ahead=(const char *)&scene->triangles[order[j+2]];
            __builtin_prefetch(ahead);
            __builtin_prefetch(ahead+64);
            __builtin_prefetch(ahead+128);
        }
        if(at[j]<0)continue;
        build_triangle(scene,&scene->triangles[order[j]],toonTable,out+(at[j]-base),depth?depth+(at[j]-base):NULL);
    }
}

size_t NitroPort_Gx3dBuildBatchesDepthsScratch(const NitroGx3dScene *scene,
                                               NitroGx3dGpuVertex *out, size_t capacity,
                                               NitroGx3dBatch *batches, size_t max_batches,
                                               size_t *batch_count, unsigned *dropped,
                                               float *depth, uint16_t *order, uint16_t *scratch)
{
    static int32_t at[NITRO_GX3D_MAX_TRIANGLES];
    size_t n,count;
    if(batch_count)*batch_count=0;
    if(dropped)*dropped=0;
    if(!scene||!out||!batches)return 0;
    count=NitroPort_Gx3dBuildPlan(scene,capacity,batches,max_batches,batch_count,dropped,order,scratch,at,&n);
    NitroPort_Gx3dBuildRange(scene,order,at,0,n,out,depth,0);
    return count;
}

/* NitroPort_Gx3dBuildBatches's steps one at a time over the whole scene,
 * each timed (ticks()): t[0] the draw order, t[1] the batches' states,
 * t[2] PIXEL PERFECT's sprite test, t[3] the edges moved out, t[4] the
 * vertices written to out (up to capacity). For finding where a heavy
 * scene's preparing goes on the console (port_gx3d_pica.c). */
void NitroPort_Gx3dProfileBatches(const NitroGx3dScene *scene,NitroGx3dGpuVertex *out,size_t capacity,
                                  uint64_t (*ticks)(void),uint64_t t[7])
{
    static NitroGx3dBatch pBatches[NITRO_GX3D_MAX_TRIANGLES];
    static int32_t pAt[NITRO_GX3D_MAX_TRIANGLES];
    static float pDepth[NITRO_GX3D_PICA_MAX_VERTICES];
    static uint16_t order[NITRO_GX3D_MAX_TRIANGLES],scratch[NITRO_GX3D_MAX_TRIANGLES];
    volatile uint32_t sink=0;
    uint64_t a;
    size_t n,j,count=0;
    unsigned k;
    if(!scene||!out||!ticks)return;
    a=ticks();
    n=NitroPort_Gx3dDrawOrder(scene,order,scratch);
    t[0]=ticks()-a;
    a=ticks();
    for(j=0;j<n;j++){
        const NitroGx3dTriangle *tri=&scene->triangles[order[j]];
        uint32_t param,palette,attr;
        batch_state(tri,&param,&palette,&attr);
        sink^=param^palette^attr^(uint32_t)NitroPort_Gx3dTriangleTranslucent(tri);
    }
    t[1]=ticks()-a;
    a=ticks();
    for(j=0;j<n;j++){
        const NitroGx3dTriangle *tri=&scene->triangles[order[j]];
        float sx[3],sy[3];
        float tw=(float)(8u<<((tri->texture_param>>20)&7u)),th=(float)(8u<<((tri->texture_param>>23)&7u));
        sink+=(uint32_t)sprite_texel_a_pixel(scene,tri,tw,th,sx,sy);
    }
    t[2]=ticks()-a;
    a=ticks();
    for(j=0;j<n;j++){
        const NitroGx3dTriangle *tri=&scene->triangles[order[j]];
        float sx[3],sy[3],dx[3],dy[3];
        for(k=0;k<3;k++){sx[k]=tri->v[k].x/256.0f;sy[k]=tri->v[k].y/256.0f;}
        NitroPort_Gx3dExpandTriangle(sx,sy,dx,dy);
        sink+=(uint32_t)(dx[0]*1000.0f);
    }
    t[3]=ticks()-a;
    a=ticks();
    for(j=0;j<n && count+3<=capacity;j++){
        const NitroGx3dTriangle *tri=&scene->triangles[order[j]];
        float itw=sInverseSize[(tri->texture_param>>20)&7u],ith=sInverseSize[(tri->texture_param>>23)&7u];
        for(k=0;k<3;k++)
            (void)put_vertex(&out[count++],&tri->v[k],scene->swap_param,31u,itw,ith,tri->v[k].x/256.0f,tri->v[k].y/256.0f);
    }
    t[4]=ticks()-a;
    {
        size_t nb,tris=0;
        unsigned lost;
        a=ticks();
        (void)NitroPort_Gx3dBuildPlan(scene,capacity,pBatches,NITRO_GX3D_MAX_TRIANGLES,&nb,&lost,order,scratch,pAt,&tris);
        t[5]=ticks()-a;
        a=ticks();
        NitroPort_Gx3dBuildRange(scene,order,pAt,0,tris,out,pDepth,0);
        t[6]=ticks()-a;
    }
    (void)sink;
}

size_t NitroPort_Gx3dBuildShadowBatches(const NitroGx3dScene *scene, size_t first,
                                        NitroGx3dGpuVertex *out, size_t capacity,
                                        NitroGx3dBatch *batches, size_t max_batches,
                                        size_t *batch_count)
{
    size_t i,count=0,nb=0;
    if(batch_count)*batch_count=0;
    if(!scene||!out||!batches||!scene->shadow_triangles)return 0;
    for(i=0;i<scene->shadow_count && i<NITRO_GX3D_MAX_SHADOW_TRIANGLES;i++){
        const NitroGx3dTriangle *tri=&scene->shadow_triangles[i];
        uint32_t param,palette,attr;
        NitroGx3dBatch *batch;
        float tw,th;
        unsigned k;
        if(count+3>capacity)break;
        batch_state(tri,&param,&palette,&attr);
        batch=nb?&batches[nb-1]:NULL;
        if(!batch || batch->texture_param!=param || batch->palette_base!=palette ||
           batch->polygon_attr!=attr){
            if(nb>=max_batches)break;
            batch=&batches[nb++];
            batch->first=(uint32_t)(first+count);
            batch->count=0;
            batch->texture_param=param;
            batch->palette_base=palette;
            batch->polygon_attr=attr;
            batch->translucent=0;
        }
        tw=(float)(8u<<((tri->texture_param>>20)&7u));
        th=(float)(8u<<((tri->texture_param>>23)&7u));
        for(k=0;k<3;k++)put_vertex(&out[count++],&tri->v[k],scene->swap_param,31u,1.0f/tw,1.0f/th,tri->v[k].x/256.0f,tri->v[k].y/256.0f);
        batch->count+=3;
    }
    if(batch_count)*batch_count=nb;
    return count;
}

void NitroPort_Gx3dTriangleRows(const NitroGx3dGpuVertex *vertices, size_t triangles, float *lo, float *hi)
{
    size_t t;
    int k;

    for(t=0;t<triangles;t++){
        float a=INFINITY,b=-INFINITY;
        for(k=0;k<3;k++){
            const float *p=vertices[t*3+(size_t)k].position;
            float n;
            if(!(p[3]>0.0f)){a=-INFINITY;b=INFINITY;break;}   /* (w not above 0, or NaN) */
            n=-p[1]/p[3];
            if(!(n==n) || n==INFINITY || n==-INFINITY){a=-INFINITY;b=INFINITY;break;}
            if(n<a)a=n;
            if(n>b)b=n;
        }
        lo[t]=a;
        hi[t]=b;
    }
}

size_t NitroPort_Gx3dBandRanges(const float *triLo, const float *triHi, const NitroGx3dBatch *batch, float lo, float hi,
                                NitroGx3dRange *out, size_t max)
{
    uint32_t t, t0, t1, last=0;
    size_t n=0;
    int open=0;

    if(!batch || batch->count<3u || max==0)return 0;
    t0=batch->first/3u;
    t1=(batch->first+batch->count)/3u;
    for(t=t0;t<t1;t++){
        /* (left out only when all above or all below: a NaN reaches it) */
        if(triHi[t]<lo || triLo[t]>hi)continue;
        if(open && t-last<=(uint32_t)NITRO_GX3D_BAND_GAP){
            out[n-1].count=(t+1u)*3u-out[n-1].first;   /* (the gap drawn too) */
        }else if(n<max){
            out[n].first=t*3u;
            out[n].count=3u;
            n++;
        }else{
            out[n-1].count=(t+1u)*3u-out[n-1].first;   /* (no more parts: the last goes on) */
        }
        open=1;
        last=t;
    }
    return n;
}


/* floor(), to an int32 (saturated), without a library call
 * (port_gx3d.c's floor_int). */
static inline int32_t gpu_floor_int(float v)
{
    int32_t n;
    if(v>=2147483520.0f)return INT32_MAX;
    if(v<=-2147483648.0f)return INT32_MIN;
    n=(int32_t)v;
    return n-(v<(float)n);
}
/* (an Old 3DS: the GPU path's, docs/gpu-vertex-plan.md) A draw's vertices
 * as the GPU gets them, into out (d->vcount of them), and their depths into
 * depth (as NitroPort_Gx3dBuildBatchesDepths gives them, for
 * normalize_depth), their range into lo..hi (widened): each vertex's
 * screen position as port_gx3d.c's to_screen_into gives it (the draw's
 * viewport), then put_vertex_toon, as the CPU path's triangle corners get
 * them, without their edges moved out. The same functions, so a vertex's
 * depth is the CPU path's to the bit, and a polygon of the CPU path on the
 * same surface (a path on the ground) doesn't fight it. */
/* (the GPU path's vertices i0..i1 of the draw, out and depth the draw's
 * first's: a part of it, on any thread, NitroPort_Gx3dGpuPathColors called
 * first for the scene; the draw's own vertices and depths written, and the
 * part's range into lo..hi) */
void NitroPort_Gx3dGpuPathVerticesRange(const NitroGx3dScene *scene,const NitroGx3dGpuDraw *d,NitroGx3dGpuVertex *out,
                                        float *depth,uint32_t i0,uint32_t i1,float *lo,float *hi)
{
    float itw=sInverseSize[(d->texture_param>>20)&7u],ith=sInverseSize[(d->texture_param>>23)&7u];
    unsigned alpha=(d->polygon_attr>>16)&31u;
    const NitroGx3dGpuSrc *src=scene->gpu_verts+d->vfirst;
    float x0=(float)(d->viewport[0]&255),top=(float)((191-(d->viewport[3]&255))&255);
    float width=(float)((d->viewport[2]-d->viewport[0]+1)&0x1FF);
    float height=(float)((d->viewport[3]-d->viewport[1]+1)&0xFF);
    float l=*lo,h=*hi;
    uint32_t i;
    /* (a W-buffered scene's exact depths, as build_triangle's: -1/W, its
     * plane at a corner not moved out being the corner's own) */
    int exact=((scene->swap_param&2u)!=0) &&
               (!(scene->disp3dcnt&0x80u) || (scene->disp3dcnt&0x40u));
    if(i1>d->vcount)i1=d->vcount;
    for(i=i0;i<i1;i++){
        NitroGx3dVertex v;
        float inv,nz,w,dd;
        v.clip[0]=src[i].clip[0];v.clip[1]=src[i].clip[1];v.clip[2]=src[i].clip[2];v.clip[3]=src[i].clip[3];
        /* (to_screen_into's, every vertex here in front of the camera) */
        inv=(v.clip[3]>0)?1.0f/(float)v.clip[3]:0.0f;
        nz=(float)v.clip[2]*inv;
        w=(float)v.clip[3];
        v.x=gpu_floor_int((((float)v.clip[0]+w)*width/(2.0f*w))*256.0f+x0*256.0f+0.5f);
        v.y=gpu_floor_int(((w-(float)v.clip[1])*height/(2.0f*w))*256.0f+top*256.0f+0.5f);
        if(nz<-1.0f)nz=-1.0f;
        if(nz>1.0f)nz=1.0f;
        v.depth=(uint32_t)((nz+1.0f)*8388607.5f);
        v.inv_w=inv;
        v.s=src[i].s/16.0f;v.t=src[i].t/16.0f;
        v.color=src[i].color;
        dd=put_vertex_toon(&out[i],&v,scene->swap_param,alpha,itw,ith,v.x/256.0f,v.y/256.0f,NULL);
        if(exact)dd=-v.inv_w;
        depth[i]=dd;
        if(dd<l)l=dd;
        if(dd>h)h=dd;
    }
    *lo=l;*hi=h;
}
/* (the colour tables the GPU path's vertices read: made, on one thread,
 * before NitroPort_Gx3dGpuPathVerticesRange runs on two) */
void NitroPort_Gx3dGpuPathColors(void)
{
    color_tables();
}
void NitroPort_Gx3dGpuPathVertices(const NitroGx3dScene *scene,const NitroGx3dGpuDraw *d,NitroGx3dGpuVertex *out,
                                   float *depth,float *lo,float *hi)
{
    color_tables();
    NitroPort_Gx3dGpuPathVerticesRange(scene,d,out,depth,0,d->vcount,lo,hi);
}
