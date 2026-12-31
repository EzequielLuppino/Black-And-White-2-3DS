/*
 * Nintendo DS 3D geometry engine (ARM9), reference implementation.
 *
 * GXFIFO is drained at once as far as the game can tell: the game's
 * MI_SendGXCommandAsync expects a less-than-half-full FIFO interrupt, and
 * rendering is not paced to DS geometry-engine clock cycles. The work can
 * be on a thread of its own (NitroPort_Gx3dStartThread): the game's thread
 * then decodes the commands and keeps a shadow of the matrices, which is
 * all the game reads back, and hands the commands on through a ring.
 *
 * Matrices use row vectors and signed 20.12 fixed point. The command decoder
 * accepts packed command words with interleaved parameters and direct register
 * writes with the same parameter-count table. A SWAP publishes an immutable
 * triangle scene for the rasterizer (and, later, PICA200).
 */
#include <nitro.h>
#include <nitro_port.h>
#include <nitro_port_gx3d.h>
#include <nitro_port_gx3d_mailbox.h>
#include <nitro_port_gx3d_vertex.h>
#include <nitro_port_shadow.h>
#include <nitro_port_wide.h>
#include "port_platform.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

extern unsigned char NitroPort_IoReg[];
typedef struct Matrix { int32_t a[16]; } Matrix;
typedef struct GeoVertex {
    int32_t clip[4];
    int32_t s,t;
    uint16_t color;
    uint8_t outside;   /* bit p: outside clip plane p (see plane_distance) */
    uint8_t hasScreen; /* screen is filled in (strips share vertices) */
    uint8_t lit;       /* color is worked out; else it's normal's (light_vertex) */
    uint32_t normal;   /* the NORMAL command's value, while not lit */
    NitroGx3dVertex screen;
} GeoVertex;
typedef struct GeoState {
    Matrix proj, pos, vec, tex;
    Matrix clip;        /* pos x proj, as the DS keeps it; see ensure_clip */
    /* What the vertices (and box tests) go through: the clip matrix, its
     * x column scaled for a wider view (NitroPort_Gx3dSetWideView), or
     * the clip matrix itself. */
    Matrix xf;
    int64_t xfTrans[4];   /* its row 3, << 12: what (0, 0, 0, 1.0) adds */
    int clipDirty;
    /* (ensure_clip's: one more each time xf is made, cached or not; the
     * GPU path's runs end with it: a box test makes it between a matrix
     * command and the vertices after) */
    uint32_t xfGen;
    /* (the GPU path's runs: one more each time the matrix, POLYGON_ATTR,
     * the texture, its palette or the viewport change) */
    uint32_t runSerial;
    int32_t wideNum, wideDen;   /* the view's width scale (NitroPort_Gx3dSetWideView) */
    uint32_t stereoFlat;   /* (NitroPort_Gx3dStereoFlat) NITRO_GX3D_ATTR_STEREO_FLAT or 0 */
    int32_t tallNum, tallDen;   /* and its height's (NitroPort_Gx3dSetView) */
    int mode, pvLevel, pjLevel, texLevel, stackError;
    int quadBase;   /* (a quad strip: where its v0 is in vertices[], submit_vertex) */

    int32_t coord[3];
    int32_t texcoord[2], normal[3];
    uint16_t rgb, diffuse, ambient, specular, emission;
    int32_t resolvedTexcoord[2];
    uint32_t attr, pendingAttr, texparam, plttbase, shininess[32];
    int useShininess;
    unsigned frameVertices, framePolygons;
    int32_t lightDir[4][3];
    int32_t lightHalf[4][3]; /* half vectors: (light + (0,0,-1)) / 2 */
    uint16_t lightColor[4];
    int viewport[4], primitive, nverts;
    GeoVertex vertices[4];
    int inBegin, boxVisible, stripStarted;
    /* The last NORMAL's colour isn't worked out yet (normalValue's): it is
     * when a polygon with it is drawn, or before the lighting changes. */
    int rgbPending;
    uint32_t normalValue;
    int stripOld, stripNew;   /* a triangle strip's last two (vertices[]) */
    int ready;
    /* (the matrix stacks: kept past the fields each vertex uses, the
     * structure's start near enough for one load each) */
    Matrix pjStack, texStack;
    /* (32: the hardware's 31 and the one a wrapped pointer reaches; slot
     * pointer & 31, as melonDS and GBATEK have it) */
    Matrix posStack[32], vecStack[32];
    /* (ensure_clip's cache) The models' joints restore a matrix from the
     * stack and scale it (by 8: NNS's position scale), then draw: the clip
     * matrix of "slot k restored, then scaled by s" is the same as long as
     * slot k, s, the projection and the view are, and is kept per slot.
     * slotGen: each slot's writes; viewEpoch: the projection's and view's
     * changes; posSlot: the slot the position matrix was restored from
     * (with posScaled, its one scale since, posScale), or -1. */
    uint32_t slotGen[32], viewEpoch, posGen;
    int posSlot, posScaled;
    int32_t posScale[3];
    struct {
        uint32_t gen, epoch;
        int valid, scaled;
        int32_t scale[3];
        Matrix clip, xf;
        int64_t xfTrans[4];
    } clipCache[31];
} GeoState;
/* What the polygon being staged takes from the engine's state as it was
 * when the polygon was made: its attributes, texture, palette, which side
 * faces the camera, and the viewport. The staging (stage_triangle and what
 * it calls, end_polygon, record_polygon) reads it from here, not from the
 * live state, so it can run behind the vertices (the geometry thread's
 * second stage, STAGE_B). */
typedef struct PolyCtx {
    uint32_t attr, texparam, plttbase;
    int front;
    int viewport[4];
} PolyCtx;
static PolyCtx sPc;
/* The vertices, in a ring: each new one in a slot of its own, the polygon
 * being built pointing at its own (sVtx, the 4 places vertices[] had), so
 * a polygon handed to the second stage keeps its vertices while the next
 * ones come in. */
#define VRING 16384u   /* (more than a title scene's vertices, for the same) */
static GeoVertex sVring[VRING];
static GeoVertex *sVtx[4];   /* (set as each vertex comes: submit_vertex) */
static uint32_t sVHead=4;

/* A command trace (NitroPort_Gx3dTrace, defined with the other exports
 * below): the next N traced commands are logged with the engine's state. */
static volatile int sTraceLeft;
/* Debug: ignore the model's position scale (NNSi_G3dFuncSbc_POSSCALE). */
int NitroPort_G3dNoPosScale;
/* Debug: multiply every model's position scale (percent; 100 is unchanged). */
int NitroPort_G3dScaleMul = 100;
/* Debug: 0 follows the model's POSSCALE option, 1 forces posScale, 2 forces its inverse. */
int NitroPort_G3dPosScaleMode;
/* Debug: 1 uses the basic joint scaling rule instead of the model's. */
int NitroPort_G3dBasicScale;
/* Debug: NODEMIX skin weight shift (4 is the original). */
int NitroPort_G3dWeightShift = 4;

/* The engine. With a geometry thread (NitroPort_Gx3dStartThread) that
 * thread owns it, and the game's thread keeps a shadow of its matrices
 * (sShadow): what the game reads back (matrix results, the stack level,
 * box/position/vector tests) depends on nothing else, so the game never
 * waits for the vertices. sResults is the one the registers come from. */
static GeoState s, sShadow;
static GeoState *sResults = &s;
static int sThreaded;

/* The command decoder (the game's thread): packed command words and their
 * parameters, or a direct register command's parameters. The two paths
 * keep their own state: the game interleaves them (a buffer flush ends
 * mid-command, then a direct register write arrives), and one path's
 * half-collected parameters would otherwise overwrite the other's. */
static struct {
    int packedIndex, packedCount, need, used;
    uint8_t packed[4];
    uint32_t params[32];
    int directOpcode, directNeed, directUsed;
    uint32_t directParams[32];
} sDec;

/* A harmless host/library default. The 3DS application's main overrides
 * this weak function with LightEvent_Signal. noinline ensures a call
 * relocation remains so the linked strong override is actually invoked.
 * Unlike an undefined weak reference, a definition also satisfies the
 * port's strict SDK/host link coverage checker. */
__attribute__((weak,noinline)) void NitroPort_Gx3dScenePublished(void)
{
    __asm__ __volatile__("" ::: "memory");
}
/* Three ~0.6 MiB scenes: game builds one, GPU owns one, and a pending
 * completed scene occupies the third. Never copy or overwrite GPU-owned data.
 * A short atomic lock protects only the mailbox indices, never geometry. */
static NitroGx3dScene sScenes[3];
static NitroGx3dMailbox sMailbox;
static unsigned sBuilding, sDisplayed;
/* Where a finished polygon's triangles go: the scene being built, or
 * (making an in-between scene: replay_polygon) that scene. */
static NitroGx3dScene *sDest;
static inline NitroGx3dScene *dest_scene(void){return sDest?sDest:&sScenes[sBuilding];}
static uint32_t sSerial;
static uint32_t sSwapsDone;   /* (the geometry thread's; see below) */
static uint32_t sSwapsQueued; /* (the game's thread's; see below) */

static inline int32_t saturation(int64_t n)
{
    /* Nearly always in range: one comparison for that. */
    int32_t low=(int32_t)n;
    if(__builtin_expect((int64_t)low==n,1))return low;
    return n>0?INT32_MAX:INT32_MIN;
}
/* The low `bits` bits of v, sign-extended: two shifts (inlined into every
 * vertex, normal and texture coordinate command, where bits is constant). */
static inline __attribute__((always_inline)) int32_t signbits(uint32_t v, int bits)
{
    return (int32_t)(v << (32 - bits)) >> (32 - bits);
}
static uint32_t io32(unsigned address)
{
    uint32_t n;
    memcpy(&n, NitroPort_IoReg + address, sizeof(n));
    return n;
}
typedef uint32_t IoWord __attribute__((may_alias, aligned(4)));
static void put32(unsigned address, uint32_t value)
{
    /* (the matrix result registers: word-aligned; a store, not a memcpy
     * call each: ensure_clip writes 25 of them per matrix change) */
    *(IoWord *)(NitroPort_IoReg + address) = value;
}
static void identity(Matrix *m)
{
    int i;
    memset(m, 0, sizeof(*m));
    for (i=0; i<4; i++) m->a[i*4+i] = 4096;
}
/* All 64 products: picking out the non-zero ones (most matrices are part
 * zeros) cost more in tests and branches than the products it saved. A
 * zero term doesn't change a sum, so it's the same either way. The rows
 * of the right-hand matrix are read once per row of the left. */
static void multiply(Matrix *out, const Matrix *lhs, const Matrix *rhs)
{
    Matrix result;
    int i,j;
    for(i=0;i<4;++i){
        /* (32-bit operands, each product widened: one smull or smlal each,
         * not a 64-bit multiply's three instructions) */
        int32_t l0=lhs->a[i*4],l1=lhs->a[i*4+1],l2=lhs->a[i*4+2],l3=lhs->a[i*4+3];
        for(j=0;j<4;++j){
            int64_t acc=(int64_t)l0*rhs->a[j]+(int64_t)l1*rhs->a[4+j]+(int64_t)l2*rhs->a[8+j]+(int64_t)l3*rhs->a[12+j];
            result.a[i*4+j]=saturation(acc >> 12);
        }
    }
    *out=result;
}
/* MTX_SCALE's product (diag(x, y, z, 1) x m): rows 0-2 scaled, row 3 as it
 * was (1.0 x v >> 12 is v). As multiply() would make it. */
static void scale_rows(Matrix *m,const uint32_t *p)
{
    int i,j;
    for(i=0;i<3;i++){
        int64_t f=(int32_t)p[i];
        for(j=0;j<4;j++)m->a[i*4+j]=saturation((f*m->a[i*4+j])>>12);
    }
}
/* MTX_TRANS's product (the identity with (x, y, z, 1) as row 3, x m):
 * rows 0-2 as they were, row 3 the translation through m. As multiply()
 * would make it. */
static void translate_rows(Matrix *m,const uint32_t *p)
{
    int64_t x=(int32_t)p[0],y=(int32_t)p[1],z=(int32_t)p[2];
    int j;
    for(j=0;j<4;j++)
        m->a[12+j]=saturation((x*m->a[j]+y*m->a[4+j]+z*m->a[8+j]+((int64_t)m->a[12+j]<<12))>>12);
}
static void transform(const int32_t in[4],const Matrix *m,int32_t out[4])
{
    int j,k;
    for(j=0;j<4;j++){
        int64_t v=0;
        for(k=0;k<4;k++) v+=(int64_t)in[k]*m->a[k*4+j];
        out[j]=saturation(v>>12);
    }
}
/* transform() for a direction (w = 0): normals and light vectors. */
static void transform_vector(const int32_t in[3],const Matrix *m,int32_t out[3])
{
    int64_t x=in[0],y=in[1],z=in[2];
    int j;
    for(j=0;j<3;j++)
        out[j]=saturation((x*m->a[j]+y*m->a[4+j]+z*m->a[8+j])>>12);
}
static Matrix *selected(GeoState *g)
{
    if (g->mode==0) return &g->proj;
    if (g->mode==3) return &g->tex;
    return &g->pos;
}
static void set_matrix(GeoState *g,const Matrix *m, int scale)
{
    *selected(g)=*m;
    if(g->mode==2 && !scale) g->vec=*m;
}
/* MTX_MULT/SCALE/TRANS: Current = Parameter x Current (GBATEK). With
 * row vectors (v' = v x M), the new matrix applies to a vertex first:
 * a model's own transform goes before the camera loaded earlier. */
static void mul_matrix(GeoState *g,const Matrix *m, int scale)
{
    Matrix newpos, newvec;
    multiply(&newpos,m,selected(g));
    if(g->mode==2 && !scale) multiply(&newvec,m,&g->vec);
    *selected(g)=newpos;
    if(g->mode==2 && !scale) g->vec=newvec;
}
/* The matrix stacks, as the DS hardware works them (melonDS's GPU3D):
 * STORE/RESTORE on the projection and texture stacks always run and ignore
 * the offset; PUSH/POP always run (the pointer masks around), setting the
 * error flag only when the level is wrong. The game (NNS_G3d) leans on all
 * of it: it sends its slot offsets on projection stores/restores too, and
 * the hardware ignores them. */
static void matrix_stack(GeoState *g,unsigned opcode,int32_t param)
{
    int index;
    if(g->mode==0){
        if(opcode==0x11){
            if(g->pjLevel>0)g->stackError=1;
            g->pjStack=g->proj;
            g->pjLevel=(g->pjLevel+1)&1;
        }else if(opcode==0x12){
            if(!g->pjLevel)g->stackError=1;
            g->proj=g->pjStack;
            g->pjLevel=(g->pjLevel-1)&1;
        }else if(opcode==0x13){
            g->pjStack=g->proj;
        }else if(opcode==0x14){
            g->proj=g->pjStack;
        }
    }else if(g->mode==3){
        if(opcode==0x11){
            if(g->texLevel>0)g->stackError=1;
            g->texStack=g->tex;
            g->texLevel=(g->texLevel+1)&1;
        }else if(opcode==0x12){
            if(!g->texLevel)g->stackError=1;
            g->tex=g->texStack;
            g->texLevel=(g->texLevel-1)&1;
        }else if(opcode==0x13){
            g->texStack=g->tex;
        }else if(opcode==0x14){
            g->tex=g->texStack;
        }
    }else{
        if(opcode==0x11){
            if(g->pvLevel>30)g->stackError=1;
            /* Slot pointer & 31, whatever the pointer: past 30 (it wraps
             * at 64, and a pop of more than were pushed sends it there) the
             * error flag is set but the push still lands. The town's scenes
             * open with a POP 16 on an empty stack: their pushes went
             * nowhere, their pops read stale slots, and the characters'
             * matrices were garbage. */
            g->posStack[g->pvLevel&31]=g->pos;
            g->vecStack[g->pvLevel&31]=g->vec;
            g->pvLevel=(g->pvLevel+1)&0x3F;
        }else if(opcode==0x12){
            index=(g->pvLevel-signbits((uint32_t)param,6))&0x3F;
            if(index>30)g->stackError=1;
            g->pos=g->posStack[index&31];
            g->vec=g->vecStack[index&31];
            g->pvLevel=index;
        }else if(opcode==0x13||opcode==0x14){
            index=param&31;
            if(index>30)g->stackError=1;
            if(opcode==0x13){g->posStack[index]=g->pos;g->vecStack[index]=g->vec;}
            else{g->pos=g->posStack[index];g->vec=g->vecStack[index];}
        }
    }
}
static Matrix read_matrix(unsigned opcode,const uint32_t *p)
{
    Matrix m;
    int i,r,c;
    identity(&m);
    if(opcode==0x16||opcode==0x18){
        for(i=0;i<16;i++)m.a[i]=(int32_t)p[i];
    }else if(opcode==0x17||opcode==0x19){
        for(r=0;r<4;r++)for(c=0;c<3;c++)m.a[r*4+c]=(int32_t)p[r*3+c];
    }else if(opcode==0x1a){
        for(r=0;r<3;r++)for(c=0;c<3;c++)m.a[r*4+c]=(int32_t)p[r*3+c];
    }
    return m;
}
/* Multiply two RGB555 colours per component. Material reflectance and
 * the selected light colour are independent on the DS. */
static uint16_t rgb_product(uint16_t a,uint16_t b)
{
    unsigned r=((a&31)*(b&31)+15)/31;
    unsigned g=((((a>>5)&31)*((b>>5)&31))+15)/31;
    unsigned bl=((((a>>10)&31)*((b>>10)&31))+15)/31;
    return (uint16_t)(r|(g<<5)|(bl<<10));
}

/* Each light's colour times the material's ambient, diffuse and specular
 * colours (rgb_product), per component: they only change with LIGHT_COLOR,
 * DIF_AMB and SPE_EMI, not with every normal. */
static struct {
    int dirty;
    uint8_t ambient[4][3], diffuse[4][3], specular[4][3];
} sLightCache = { 1 };
/* rgb_product's per component, (a * b + 15) / 31: made once (the reset). */
static uint8_t sProduct[32][32];
static void make_products(void)
{
    unsigned a,b;
    for(a=0;a<32;a++)for(b=0;b<32;b++)sProduct[a][b]=(uint8_t)rgb_product((uint16_t)a,(uint16_t)b);
}
static void split_product(uint8_t out[3],uint16_t a,uint16_t b)
{
    out[0]=sProduct[a&31][b&31];
    out[1]=sProduct[(a>>5)&31][(b>>5)&31];
    out[2]=sProduct[(a>>10)&31][(b>>10)&31];
}
static void update_light_cache(void)
{
    int i;
    for(i=0;i<4;i++){
        split_product(sLightCache.ambient[i],s.ambient,s.lightColor[i]);
        split_product(sLightCache.diffuse[i],s.diffuse,s.lightColor[i]);
        split_product(sLightCache.specular[i],s.specular,s.lightColor[i]);
    }
    sLightCache.dirty=0;
}

/* GBATEK: NORMAL applies the material per enabled light, then emission
 * exactly once. The half vector uses a fixed (0,0,-1) view direction.
 * Shininess entries are 128 unsigned 0.8 values, not 32 32-bit values.
 * The sum is worked out per component and clamped once at the end: every
 * term is positive, so that's the same as clamping after each addition. */
/* Normals' colours: a map's ground repeats its normals, and the game sets
 * its matrices for every shape (a map's materials, the props), most not
 * the vector matrix. 64 of them (by the normal's bits), forgotten together
 * when anything a colour depends on changes: the vector matrix, the
 * lights, the material, the polygon's lights at BEGIN_VTXS. (Before, the
 * last normal's alone, forgotten at every matrix command: on the Cycling
 * Road 12% less lighting work, 2026-11-01.) */
#define NORMAL_CACHE 64u
static struct { uint32_t value, age; uint16_t rgb; } sNormalCache[NORMAL_CACHE];
static uint32_t sNormalAge = 1;   /* (an entry of another age is forgotten; never 0) */
static void forget_normals(void)
{
    if(++sNormalAge==0){
        memset(sNormalCache,0,sizeof(sNormalCache));
        sNormalAge=1;
    }
}
static unsigned normal_slot(uint32_t value)
{
    return (value^(value>>10)^(value>>20))&(NORMAL_CACHE-1u);
}
/* (phase profiling, PORT_GX3D_PROFILE: sec_push/sec_pop are defined with
 * the engine below; shade and stage_triangle are earlier in the file) */
#define SEC_MTX     0
#define SEC_VERTEX  1
#define SEC_LIGHT   2
#define SEC_TRI     3
#define SEC_SWAP    4
#define SEC_OTHER   5
static int sSecOn = -1;   /* -1 until the switch is read, then 0, 1 or 2 */
/* (skip_hidden_worth, below) The list being drawn's place in its scene,
 * and the scenes so far. */
static unsigned sListOrdinal, sListScenes;
static void group_scene_end(void);   /* (the groups' cache, at each SWAP_BUFFERS) */
#ifdef GX3D_LISTCENSUS
static void lc_scene(void);   /* (the replay's list census, by skip_hidden_vertices) */
#define LC_SCENE() lc_scene()
#else
#define LC_SCENE() ((void)0)
#endif
static void sec_push_slow(int section);
static void sec_pop_slow(void);
/* (called around every command: one test when the profiling is off) */
static inline __attribute__((always_inline)) void sec_push(int section)
{
    if (__builtin_expect(sSecOn != 0, 0)) {
        sec_push_slow(section);
    }
}
static inline __attribute__((always_inline)) void sec_pop(void)
{
    if (__builtin_expect(sSecOn > 0, 0)) {
        sec_pop_slow();
    }
}

static uint16_t shade(uint32_t value)
{
    int32_t normal[3], transformed[3];
    unsigned r=s.emission&31u,g=(s.emission>>5)&31u,b=(s.emission>>10)&31u;
    int i,j;
    uint16_t rgb;
    unsigned slot=normal_slot(value);
    int64_t lastDot=0;
    unsigned lastDiffuse=0;
    sec_push(SEC_LIGHT);
    if(sNormalCache[slot].age==sNormalAge && sNormalCache[slot].value==value){sec_pop();return sNormalCache[slot].rgb;}
    for(j=0;j<3;j++)normal[j]=signbits(value>>(j*10),10)*8;
    transform_vector(normal,&s.vec,transformed);
    if(sLightCache.dirty)update_light_cache();
#ifdef GX3D_GROUPCENSUS
    {
        /* (the census: would this miss be a hit with the result kept by
         * what it depends on, the normal as transformed and the lights?) */
        extern unsigned long long NitroPort_GcShadeMiss,NitroPort_GcShadeWould;
        static unsigned long long *seen;
        unsigned long long h=1469598103934665603ull;
        const uint8_t *q;size_t k;
#define GC_MIX(ptr,len) for(q=(const uint8_t *)(ptr),k=0;k<(len);k++)h=(h^q[k])*1099511628211ull
        extern unsigned NitroPort_GcScene;
        extern void *calloc(size_t,size_t);
        extern char *getenv(const char *);
        if(!seen)seen=calloc(1u<<22,sizeof(*seen));
        if(getenv("GC_PER_SCENE"))GC_MIX(&NitroPort_GcScene,sizeof(NitroPort_GcScene));
        GC_MIX(transformed,sizeof(transformed));GC_MIX(s.lightDir,sizeof(s.lightDir));GC_MIX(s.lightHalf,sizeof(s.lightHalf));
        GC_MIX(&sLightCache,sizeof(sLightCache));k=s.attr&15u;h^=k*0x9E37ull;h*=1099511628211ull;
        GC_MIX(&s.emission,sizeof(s.emission));GC_MIX(&s.useShininess,sizeof(s.useShininess));GC_MIX(s.shininess,sizeof(s.shininess));
#undef GC_MIX
        if(!h)h=1;
        NitroPort_GcShadeMiss++;
        for(k=(size_t)(h&((1u<<22)-1u));;k=(k+1)&((1u<<22)-1u)){
            if(seen[k]==h){NitroPort_GcShadeWould++;break;}
            if(!seen[k]){seen[k]=h;break;}
        }
    }
#endif
    for(i=0;i<4;i++)if(s.attr&(1u<<i)){
        int64_t dot=0,halfDot=0;
        unsigned diffuse,specIntensity;
        int d,h;
        for(j=0;j<3;j++){
            dot+=(int64_t)transformed[j]*s.lightDir[i][j];
            halfDot+=(int64_t)transformed[j]*s.lightHalf[i][j];
        }
        d=(int)(-dot>>12);
        diffuse=d<0?0u:d>4096?4096u:(unsigned)d;
        lastDot=dot;lastDiffuse=diffuse;
        h=(int)(-halfDot>>12);
        specIntensity=h<0?0u:h>4096?4096u:(unsigned)h;
        specIntensity=(specIntensity*specIntensity)>>12;
        if(s.useShininess){
            unsigned index=(specIntensity*128u)>>12;
            unsigned entry;
            if(index>127u)index=127u;
            entry=(s.shininess[index>>2]>>((index&3u)*8u))&255u;
            specIntensity=entry*4096u/255u;
        }
        r+=sLightCache.ambient[i][0]+((sLightCache.diffuse[i][0]*diffuse+2048u)>>12)+
           ((sLightCache.specular[i][0]*specIntensity+2048u)>>12);
        g+=sLightCache.ambient[i][1]+((sLightCache.diffuse[i][1]*diffuse+2048u)>>12)+
           ((sLightCache.specular[i][1]*specIntensity+2048u)>>12);
        b+=sLightCache.ambient[i][2]+((sLightCache.diffuse[i][2]*diffuse+2048u)>>12)+
           ((sLightCache.specular[i][2]*specIntensity+2048u)>>12);
    }
    rgb=(uint16_t)((r>31u?31u:r)|((g>31u?31u:g)<<5)|((b>31u?31u:b)<<10));
    sNormalCache[slot].age=sNormalAge;
    sNormalCache[slot].value=value;
    sNormalCache[slot].rgb=rgb;
    {
        /* (diagnostic) the first shades' inputs and result */
        static unsigned sShades;

        if (sShades < 12) {
            NitroPort_Log("[gxshade] mat %04x/%04x lc %04x attr %08lx normal %08lx dot %lld d %u -> %04x",
                          s.diffuse, s.ambient, s.lightColor[0], (unsigned long)s.attr, (unsigned long)value,
                          (long long)lastDot, lastDiffuse, rgb);
        }
        sShades++;
    }
    sec_pop();
    return rgb;
}
/* A vertex's colour from its normal, worked out when its polygon is drawn:
 * most of a big map's polygons are off the screen, and their vertices
 * never need one. The lighting is as it was at the vertex: anything that
 * changes it first works out the colours still owed (settle_lighting). */
static void light_vertex(GeoVertex *v)
{
    if(!v->lit){v->color=shade(v->normal);v->lit=1;}
}
static void settle_lighting(void)
{
    int i,n=s.nverts;
    if(s.primitive==2 && n>=2){
        light_vertex(sVtx[s.stripOld]);
        light_vertex(sVtx[s.stripNew]);
    }else{
        for(i=0;i<n && i<4;i++)light_vertex(sVtx[i]);
    }
    if(s.rgbPending){s.rgb=shade(s.normalValue);s.rgbPending=0;}
}

/* Texture coordinates are stored in signed 1/16-texel units. All texture
 * matrix elements and NORMAL/VTX inputs use signed 20.12 fixed point.
 * Source mode 1 includes two constant 1/16 inputs; modes 2 and 3 replace
 * the bottom matrix row with the most recent raw TEXCOORD (GBATEK). */
static void transform_texcoords(const int32_t *source,int mode,int32_t out[2])
{
    int j;
    for(j=0;j<2;j++){
        int64_t value;
        if(mode==1){
            value=(int64_t)source[0]*s.tex.a[j]+
                  (int64_t)source[1]*s.tex.a[4+j]+
                  (int64_t)s.tex.a[8+j]+s.tex.a[12+j];
            out[j]=saturation(value>>12);
        }else{
            value=(int64_t)source[0]*s.tex.a[j]+
                  (int64_t)source[1]*s.tex.a[4+j]+
                  (int64_t)source[2]*s.tex.a[8+j];
            out[j]=saturation((value>>20)+s.texcoord[j]);
        }
    }
}
static void set_geo_position(uint32_t cmd,const uint32_t *p)
{
    if(cmd==0x23){s.coord[0]=signbits(p[0],16);s.coord[1]=signbits(p[0]>>16,16);s.coord[2]=signbits(p[1],16);}
    else if(cmd==0x24){int i;for(i=0;i<3;i++)s.coord[i]=signbits(p[0]>>(i*10),10)*64;}
    else if(cmd==0x25){s.coord[0]=signbits(p[0],16);s.coord[1]=signbits(p[0]>>16,16);}
    else if(cmd==0x26){s.coord[0]=signbits(p[0],16);s.coord[2]=signbits(p[0]>>16,16);}
    else if(cmd==0x27){s.coord[1]=signbits(p[0],16);s.coord[2]=signbits(p[0]>>16,16);}
    /* VTX_DIFF: 10-bit signed differences in the coordinates' own units
     * (1/4096; GX_VTXDIFF_MAX is 0x1ff as an fx32), not scaled. */
    else if(cmd==0x28){int i;for(i=0;i<3;i++)s.coord[i]+=signbits(p[0]>>(i*10),10);}
}

/* Sutherland-Hodgman clipping in clip space, preserving interpolation
 * attributes. The real GX clips to six homogeneous planes ±x/y/z <= w. */
static int64_t plane_distance(const GeoVertex *v,int plane)
{
    return (int64_t)v->clip[3]+(plane&1?-(int64_t)v->clip[plane>>1]:v->clip[plane>>1]);
}
/* Which clip planes a vertex is outside of, one bit per plane. */
static inline unsigned outcode(const int32_t clip[4])
{
    unsigned bits=0;
    int64_t w=clip[3];
    if(__builtin_expect(clip[3]>0,1)){
        /* (most vertices: inside all six planes, one test chain) */
        int32_t w32=clip[3],nw=-clip[3];
        if(__builtin_expect(clip[0]>=nw && clip[0]<=w32 && clip[1]>=nw && clip[1]<=w32 &&
                            clip[2]>=nw && clip[2]<=w32,1))return 0;
    }
    if(__builtin_expect(clip[3]>0,1)){
        /* (Nearly every vertex: in front of the camera.) w + v < 0 is
         * v < -w, and w - v < 0 is v > w; with 0 < w, -w can't overflow. */
        int32_t w32=clip[3];
        bits=(unsigned)(clip[0]<-w32)|((unsigned)(clip[0]>w32)<<1)|
             ((unsigned)(clip[1]<-w32)<<2)|((unsigned)(clip[1]>w32)<<3)|
             ((unsigned)(clip[2]<-w32)<<4)|((unsigned)(clip[2]>w32)<<5);
        return bits;
    }
    if(w+clip[0]<0)bits|=1u;
    if(w-clip[0]<0)bits|=2u;
    if(w+clip[1]<0)bits|=4u;
    if(w-clip[1]<0)bits|=8u;
    if(w+clip[2]<0)bits|=16u;
    if(w-clip[2]<0)bits|=32u;
    return bits;
}
/* The clip matrix (position x projection), recomputed only when a matrix
 * changed since: geometry lists hold thousands of vertices per matrix
 * change. Vertices go through it in one step, as on the DS. Also writes
 * the clip/vector matrix result registers the SDK reads back (through
 * G3X_GetClipMtx/G3X_GetVectorMtx, which call NitroPort_Gx3dSyncResults
 * first; patches/NitroSDK/0026). */
/* A wider view (the 3DS's wider screen): clip x scaled by sWideNum /
 * sWideDen before clipping, so the screen's width shows more of the
 * world, as a wider camera would; what was on screen stays where it was
 * (the display stretches the picture back by the same amount). The
 * game's own view of its matrices (the result registers, POS_TEST) isn't
 * changed; its box tests are (they then pass what the wider view shows).
 * Only with the DS's full-width viewport: in a narrower one, the view
 * is the game's. */
static void set_viewport(GeoState *g,uint32_t p0)
{
    g->runSerial++;
    g->viewport[0]=(int)(p0&255);
    g->viewport[1]=(int)((p0>>8)&255);
    g->viewport[2]=(int)((p0>>16)&255);
    g->viewport[3]=(int)((p0>>24)&255);
    g->viewEpoch++;   /* (ensure_clip's cache: the view's size goes into the matrix) */
    if(g->wideNum!=g->wideDen || g->tallNum!=g->tallDen)g->clipDirty=1;   /* (ensure_clip: the view's size) */
}
static int sWideWidth=256,sWideHeight=192;
/* With the geometry thread: the next SWAP_BUFFERS's time and 3D registers
 * (NitroGx3dScene.stamp, disp3dcnt, regs3d), as the game had them when it
 * sent it: handed over in the ring just before it (OP_SCENE_REGS, from the
 * game's thread: swap_noted), so the thread can't get to the SWAP first. */
static uint32_t sPendingStamp, sPendingDisp3d, sPendingSeq;
/* SWAP_BUFFERS the game has made, counted on its thread
 * (NitroPort_Gx3dSwapsMade) */
static uint32_t sSwapsMade;
static uint8_t sPendingRegs3d[NITRO_GX3D_REGS_SIZE];
static uint16_t sPendingBgOfs[8];
/* (the scene before's BG scrolls: an in-between scene's are halfway) */
static uint16_t sLastBgOfs[8];
static int sLastBgOfsValid;
/* (on the thread: the SWAP_BUFFERS before was published, or left out as
 * the same as one that was: the scene on the screen is what the next one
 * left out as the same stands for) */
static int sSameChain;
static uint32_t sLastStamp, sLastSeq, sLastWidth, sLastHeight;   /* (the scene before's) */
static void io_bg_ofs(uint16_t out[8])
{
    int i;
    for(i=0;i<8;i++)out[i]=(uint16_t)((NitroPort_IoReg[0x10+i*2]|(NitroPort_IoReg[0x11+i*2]<<8))&0x1FF);
}
static uint32_t io_disp3dcnt(void)
{
    return (uint32_t)NitroPort_IoReg[0x60]|((uint32_t)NitroPort_IoReg[0x61]<<8)|
           ((uint32_t)NitroPort_IoReg[0x62]<<16)|((uint32_t)NitroPort_IoReg[0x63]<<24);
}
uint32_t NitroPort_Gx3dSwapsMade(void)
{
    return __atomic_load_n(&sSwapsMade,__ATOMIC_ACQUIRE);
}
/* The platform's clock for scenes (the 3DS: V-blanks); none by default. */
__attribute__((weak,noinline)) uint32_t NitroPort_Gx3dStamp(void)
{
    return 0;
}
static void set_wide_view(GeoState *g,int screenWidth,int screenHeight)
{
    g->wideNum=256;g->wideDen=screenWidth;
    if(screenWidth==256){g->wideNum=1;g->wideDen=1;}
    g->tallNum=192;g->tallDen=screenHeight;
    if(screenHeight==192){g->tallNum=1;g->tallDen=1;}
    g->clipDirty=1;
    g->viewEpoch++;
}
int NitroPort_Gx3dNoClipCache;   /* (the replay's comparison: every clip matrix worked out) */
static void ensure_clip(GeoState *g)
{
    unsigned j;
    if(!g->clipDirty)return;
    g->clipDirty=0;
    g->xfGen++;
    g->runSerial++;
    if(g->posSlot>=0 && !NitroPort_Gx3dNoClipCache){
        /* (a joint's: slot restored, maybe scaled; the same as the last
         * time if the slot, the scale and the view are) */
        const int k=g->posSlot;
        if(g->clipCache[k].valid && g->clipCache[k].gen==g->posGen && g->clipCache[k].epoch==g->viewEpoch &&
           g->clipCache[k].scaled==g->posScaled &&
           (!g->posScaled || (g->clipCache[k].scale[0]==g->posScale[0] && g->clipCache[k].scale[1]==g->posScale[1] &&
                              g->clipCache[k].scale[2]==g->posScale[2]))){
            g->clip=g->clipCache[k].clip;
            g->xf=g->clipCache[k].xf;
            for(j=0;j<4;j++)g->xfTrans[j]=g->clipCache[k].xfTrans[j];
            goto results;
        }
    }
    multiply(&g->clip,&g->pos,&g->proj);
    g->xf=g->clip;
    if(g->wideNum!=g->wideDen && ((g->viewport[2]-g->viewport[0]+1)&0x1FF)==256){
        for(j=0;j<4;j++){
            int64_t v=(int64_t)g->clip.a[j*4]*g->wideNum;
            /* rounded to nearest, towards zero at a half */
            v=(v>=0?v+g->wideDen/2:v-g->wideDen/2)/g->wideDen;
            g->xf.a[j*4]=saturation(v);
        }
    }
    /* (and taller: y, with the DS's full-height viewport) */
    if(g->tallNum!=g->tallDen && ((g->viewport[3]-g->viewport[1]+1)&0xFF)==192 &&
       ((g->viewport[2]-g->viewport[0]+1)&0x1FF)==256){
        for(j=0;j<4;j++){
            int64_t v=(int64_t)g->clip.a[j*4+1]*g->tallNum;
            v=(v>=0?v+g->tallDen/2:v-g->tallDen/2)/g->tallDen;
            g->xf.a[j*4+1]=saturation(v);
        }
    }
    for(j=0;j<4;j++)g->xfTrans[j]=(int64_t)g->xf.a[12+j]<<12;
    if(g->posSlot>=0){
        const int k=g->posSlot;
        g->clipCache[k].valid=1;
        g->clipCache[k].gen=g->posGen;
        g->clipCache[k].epoch=g->viewEpoch;
        g->clipCache[k].scaled=g->posScaled;
        g->clipCache[k].scale[0]=g->posScale[0];g->clipCache[k].scale[1]=g->posScale[1];g->clipCache[k].scale[2]=g->posScale[2];
        g->clipCache[k].clip=g->clip;
        g->clipCache[k].xf=g->xf;
        for(j=0;j<4;j++)g->clipCache[k].xfTrans[j]=g->xfTrans[j];
    }
results:
    if(g!=sResults)return;
    for(j=0;j<16;j++)put32(0x640+j*4,(uint32_t)g->clip.a[j]);
    for(j=0;j<9;j++)put32(0x680+j*4,(uint32_t)g->vec.a[(j/3)*4+(j%3)]);
}
#define CLIP_POOL 48   /* (stage_triangle: the new vertices one triangle's clipping can make) */
/* interpolate(), into *out: the fields interpolate() set, and no outcode,
 * no screen position, nothing lit (the rest of it is never read). */
static void interpolate_into(const GeoVertex *a,const GeoVertex *b,float t,GeoVertex *out);
static GeoVertex interpolate(const GeoVertex *a,const GeoVertex *b,float t)
{
    GeoVertex v;
    int i;
    memset(&v,0,sizeof(v));   /* no outcode or screen position yet */
    for(i=0;i<4;i++)v.clip[i]=(int32_t)((float)a->clip[i]+
                                              ((float)b->clip[i]-a->clip[i])*t);
    v.s=(int32_t)((float)a->s+((float)b->s-a->s)*t);
    v.t=(int32_t)((float)a->t+((float)b->t-a->t)*t);
    for(i=0;i<3;i++){
        int shift=i*5, av=(a->color>>shift)&31,bv=(b->color>>shift)&31;
        ((void)shift);
        /* Initialize below with whole RGB rather than bitfield writes. */
        if(i==0)v.color=0;
        v.color |= (uint16_t)((int)(av+(bv-av)*t+0.5)<<shift);
    }
    return v;
}
static void interpolate_into(const GeoVertex *a,const GeoVertex *b,float t,GeoVertex *out)
{
#define v (*out)
    int i;
    v.outside=0;v.hasScreen=0;v.lit=0;v.normal=0;
    for(i=0;i<4;i++)v.clip[i]=(int32_t)((float)a->clip[i]+
                                              ((float)b->clip[i]-a->clip[i])*t);
    v.s=(int32_t)((float)a->s+((float)b->s-a->s)*t);
    v.t=(int32_t)((float)a->t+((float)b->t-a->t)*t);
    for(i=0;i<3;i++){
        int shift=i*5, av=(a->color>>shift)&31,bv=(b->color>>shift)&31;
        ((void)shift);
        /* Initialize below with whole RGB rather than bitfield writes. */
        if(i==0)v.color=0;
        v.color |= (uint16_t)((int)(av+(bv-av)*t+0.5)<<shift);
    }
#undef v
}
/* floor(), to an int32 (saturated), without a library call. */
static inline int32_t floor_int(float v)
{
    int32_t n;
    if(v>=2147483520.0f)return INT32_MAX;
    if(v<=-2147483648.0f)return INT32_MIN;
    n=(int32_t)v;
    return n-(v<(float)n);
}
/* (floor, of a float well inside an int32: a place on the screen) */
static inline int32_t floor_small(float v)
{
    int32_t n=(int32_t)v;
    return n-(v<(float)n);
}
#define out (*outp)
/* (written where it's kept: the vertex's own screen position, screen_of) */
static void to_screen_into(const GeoVertex *v,NitroGx3dVertex *outp)
{
    float inv=(v->clip[3]>0)?1.0f/(float)v->clip[3]:0.0f;
    float nz=(float)v->clip[2]*inv;
    int i;
    /* (every field is set below: no clearing first) */
    for(i=0;i<4;i++)out.clip[i]=v->clip[i];
    out.x=0;out.y=0;
    /* The DS's viewport transform: x = (X + W) * width / 2W + x0, and
     * y = (W - Y) * height / 2W + top, top = 191 - the viewport's top line
     * (y counts down; viewport edges are inclusive). Kept to 1/256 pixel
     * rather than cut to whole pixels as the DS does: the 3DS's GPU draws
     * smoother edges from it, and neighbouring models still meet. Floats,
     * not doubles: the 3DS's ARM11 has no double hardware, and the single
     * precision is exact to a fraction of a pixel here. */
    {
        float x0=(float)(sPc.viewport[0]&255),top=(float)((191-(sPc.viewport[3]&255))&255);
        float width=(float)((sPc.viewport[2]-sPc.viewport[0]+1)&0x1FF);
        float height=(float)((sPc.viewport[3]-sPc.viewport[1]+1)&0xFF);
        float w=(float)v->clip[3];
        if(w>0.0f){
            if(!v->outside){
                /* (inside the view: on the screen, far from an int32's
                 * ends; floor_int's tests for them aren't needed. A vertex
                 * outside it reaches here only for the sun shadows) */
                out.x=floor_small((((float)v->clip[0]+w)*width/(2.0f*w))*256.0f+x0*256.0f+0.5f);
                out.y=floor_small(((w-(float)v->clip[1])*height/(2.0f*w))*256.0f+top*256.0f+0.5f);
            }else{
                out.x=floor_int((((float)v->clip[0]+w)*width/(2.0f*w))*256.0f+x0*256.0f+0.5f);
                out.y=floor_int(((w-(float)v->clip[1])*height/(2.0f*w))*256.0f+top*256.0f+0.5f);
            }
        }
    }
    if(nz<-1.0f)nz=-1.0f;
    if(nz>1.0f)nz=1.0f;
    out.depth=(uint32_t)((nz+1.0f)*8388607.5f);
    out.inv_w=inv;
    out.s=v->s/16.0f;out.t=v->t/16.0f;
    out.color=v->color;
    {
        static unsigned sScreens;
        if(sScreens<16)NitroPort_Log("[gxscrn] in %04x -> out %04x",v->color,out.color);
        sScreens++;
    }
}
#undef out
/* Where the geometry went, logged every 120 scenes as a [gx3d] line: why a
 * scene can end up without triangles (all clipped, all culled, ...). */
static struct {
    unsigned scenes, vertices, polygons, triangles;
    unsigned clipped, cullBoth, cullFacing, degenerate, overLimit, behind;
    unsigned projLoads, projMults, projStackOps, stackErrors, swaps;
    unsigned alphaOpaque, alphaTranslucent, alphaWire;
    uint32_t lastAttr;
} sDiag;
/* (for the [perf] geometry line, on the thread's side) vertices and
 * polygons worked out, added up as each [gx3d] line's are cleared; the
 * time spent ending scenes (SWAP_BUFFERS: the scene's triangles sorted,
 * matched with the one before, published). */
static uint32_t sTotalVertices, sTotalPolygons, sSkippedVertices; /* (those in lists wholly out of the view: not worked out) */
static uint64_t sSwapTicks;

static void diag_log(void)
{
    NitroPort_Log("[gx3d] %u scenes: %u vtx, %u polys -> %u tris (%u opaque, %u translucent, %u alpha0); "
                  "lost: %u clipped, %u cull-both, %u culled, %u degenerate, %u over-limit, %u w<=0",
                  sDiag.scenes, sDiag.vertices, sDiag.polygons, sDiag.triangles,
                  sDiag.alphaOpaque, sDiag.alphaTranslucent, sDiag.alphaWire,
                  sDiag.clipped, sDiag.cullBoth, sDiag.cullFacing, sDiag.degenerate,
                  sDiag.overLimit, sDiag.behind);
    NitroPort_Log("[gx3d] projection: %u loads, %u mults, %u push/pop/store/restore, %u stack errors; "
                  "now %ld %ld %ld %ld / %ld %ld %ld %ld / %ld %ld %ld %ld / %ld %ld %ld %ld; "
                  "last attr %08lx, a recent vertex (%ld,%ld,%ld,%ld)",
                  sDiag.projLoads, sDiag.projMults, sDiag.projStackOps, sDiag.stackErrors,
                  (long)s.proj.a[0], (long)s.proj.a[1], (long)s.proj.a[2], (long)s.proj.a[3],
                  (long)s.proj.a[4], (long)s.proj.a[5], (long)s.proj.a[6], (long)s.proj.a[7],
                  (long)s.proj.a[8], (long)s.proj.a[9], (long)s.proj.a[10], (long)s.proj.a[11],
                  (long)s.proj.a[12], (long)s.proj.a[13], (long)s.proj.a[14], (long)s.proj.a[15],
                  (unsigned long)sDiag.lastAttr,
                  (long)(sVtx[0]?sVtx[0]->clip[0]:0), (long)(sVtx[0]?sVtx[0]->clip[1]:0),
                  (long)(sVtx[0]?sVtx[0]->clip[2]:0), (long)(sVtx[0]?sVtx[0]->clip[3]:0));
    NitroPort_Log("[gx3d] pos: %ld %ld %ld %ld / %ld %ld %ld %ld / %ld %ld %ld %ld / %ld %ld %ld %ld",
                  (long)s.pos.a[0], (long)s.pos.a[1], (long)s.pos.a[2], (long)s.pos.a[3],
                  (long)s.pos.a[4], (long)s.pos.a[5], (long)s.pos.a[6], (long)s.pos.a[7],
                  (long)s.pos.a[8], (long)s.pos.a[9], (long)s.pos.a[10], (long)s.pos.a[11],
                  (long)s.pos.a[12], (long)s.pos.a[13], (long)s.pos.a[14], (long)s.pos.a[15]);
    /* (the lighting state as the scene's last vertex saw it) */
    NitroPort_Log("[gxlite] dif/amb %04x/%04x spe/emi %04x/%04x shin %d lights %04x %04x %04x %04x "
                  "last normal %08lx -> %04x",
                  s.diffuse, s.ambient, s.specular, s.emission, s.useShininess,
                  s.lightColor[0], s.lightColor[1], s.lightColor[2], s.lightColor[3],
                  (unsigned long)s.normalValue, s.rgb);
    __atomic_store_n(&sTotalVertices,sTotalVertices+sDiag.vertices,__ATOMIC_RELAXED);
    __atomic_store_n(&sTotalPolygons,sTotalPolygons+sDiag.polygons,__ATOMIC_RELAXED);
    memset(&sDiag, 0, sizeof(sDiag));
}

/* One polygon's triangles, held until the polygon is known to be stored. */
static NitroGx3dTriangle sStaged[16];
/* Where the polygon being built stages its triangles (begin_polygon): the
 * scene itself, just past its triangles, when there's room, so keeping them
 * (end_polygon) only counts them in rather than copying each one; else
 * sStaged. */
static NitroGx3dTriangle *sStage=sStaged;
static unsigned sStagedCount, sStagedVertices, sStagedClipped;
/* (the in-between scenes, below) The scene's triangles end_polygon added
 * for the polygon just made (record_polygon keeps them with its record),
 * and, while a polygon is replayed into an in-between scene, its soft
 * flags (NitroGx3dTriangle.soft). */
static unsigned sLastTriFirst, sLastTriAdded;
static uint32_t sReplaySoft;
static int sReplaying;

/* Clip a triangle of the polygon being built to the view volume, cull it,
 * and stage what's left. */
/* Which side of the polygon faces the camera, decided once per polygon
 * from its first three vertices, as the DS does: a quad split into two
 * triangles (or a clipped polygon) is culled as a whole, not per triangle.
 * In clip space (x, y, w), front means det > 0 (the screen's y points
 * down); this works for vertices behind the camera too. */
static int sPolygonFront;
/* The polygon context (PolyCtx) from the engine's state as it is now. */
static inline void pc_take(void)
{
    sPc.attr=s.attr|s.stereoFlat;sPc.texparam=s.texparam;sPc.plttbase=s.plttbase;
    sPc.front=sPolygonFront;
    sPc.viewport[0]=s.viewport[0];sPc.viewport[1]=s.viewport[1];
    sPc.viewport[2]=s.viewport[2];sPc.viewport[3]=s.viewport[3];
}
static int clip_front(const int32_t *a,const int32_t *b,const int32_t *c)
{
    float x0=(float)a[0],y0=(float)a[1],w0=(float)a[3];
    float x1=(float)b[0],y1=(float)b[1],w1=(float)b[3];
    float x2=(float)c[0],y2=(float)c[1],w2=(float)c[3];
    float det=x0*(y1*w2-w1*y2)-y0*(x1*w2-w1*x2)+w0*(x1*y2-y1*x2);
    return det>0.0f;
}
static int polygon_front(const GeoVertex *a,const GeoVertex *b,const GeoVertex *c)
{
    return clip_front(a->clip,b->clip,c->clip);
}
/* The vertex's screen position, worked out once: strips and quads share
 * vertices between their triangles. */
static const NitroGx3dVertex *screen_of(GeoVertex *v)
{
    if(!v->hasScreen){to_screen_into(v,&v->screen);v->hasScreen=1;}
    v->screen.color=v->color;   /* (lit since, maybe: the sun shadows' took it first) */
    return &v->screen;
}
/* The sun shadows' own triangles (NitroGx3dScene.shadow_triangles), kept
 * with the shadows on (read at each SWAP_BUFFERS, for the next scene). */
static int sShadowCapture;
/* Their room in the three scenes, made the first time the shadows are on
 * (never freed: kept for the next time). 0 if there's no memory for it:
 * no shadow triangles then. The scene being built has none yet (its
 * SWAP_BUFFERS turned them on), and the others' shadow_count is 0 until
 * they're built again, so the consumer never reads one half set. */
static NitroGx3dTriangle *sShadowStore;
static void shadow_store_attach(void)
{
    unsigned i;
    for(i=0;i<3;i++)
        sScenes[i].shadow_triangles=sShadowStore?sShadowStore+i*NITRO_GX3D_MAX_SHADOW_TRIANGLES:NULL;
}
static int shadow_store(void)
{
    if(!sShadowStore){
        sShadowStore=malloc(3u*NITRO_GX3D_MAX_SHADOW_TRIANGLES*sizeof(*sShadowStore));
        if(!sShadowStore){
            static int told;
            if(!told){told=1;NitroPort_Log("[gx3d] no memory for the sun shadows' triangles");}
            return 0;
        }
        shadow_store_attach();
    }
    return 1;
}
/* How far beyond the view's sides they're kept: x and y up to 4 w (one and
 * a half views beyond each side), in front of the camera and inside the
 * near and far planes. The game's box tests pass what's up to 2 w (half a
 * view beyond each side; test_command): what it draws there is kept
 * whole, the 4 w only to keep a big building's triangles that reach
 * further (a building cut off there cast a shadow cut off along a line,
 * which came and went as the camera moved). */
#define SHADOW_GUARD 4
#define BOX_GUARD 2
static int shadow_reach(const GeoVertex *v)
{
    int64_t w=v->clip[3];
    if(w<=0 || (v->outside & 0x30u))return 0;
    return llabs((long long)v->clip[0])<=SHADOW_GUARD*w && llabs((long long)v->clip[1])<=SHADOW_GUARD*w;
}
/* Keep a whole triangle of the polygon being built for the shadows only:
 * opaque, drawn on some side (not a shadow volume's, mode 3). Its screen
 * positions are screen_of's, kept with the vertex (a strip's vertex may yet
 * be drawn, lit, by a later triangle: screen_of gives the colour as it is
 * then). */
static void keep_for_shadow(GeoVertex *a,GeoVertex *b,GeoVertex *c)
{
    NitroGx3dScene *scene=dest_scene();
    NitroGx3dTriangle *tri;
    if(!sShadowCapture || !((sPc.attr>>6)&3u) || ((sPc.attr>>4)&3u)==3u)return;
    if(((sPc.attr>>16)&31u)!=31u)return;
    if(!scene->shadow_triangles || scene->shadow_count>=NITRO_GX3D_MAX_SHADOW_TRIANGLES)return;
    if(!shadow_reach(a)||!shadow_reach(b)||!shadow_reach(c))return;
    tri=&scene->shadow_triangles[scene->shadow_count];
    tri->polygon_attr=sPc.attr;
    tri->texture_param=sPc.texparam;
    tri->palette_base=sPc.plttbase;
    tri->sort_key=0;
    tri->soft=0;
    if(NitroPort_Gx3dTriangleTranslucent(tri))return;
    tri->v[0]=*screen_of(a);tri->v[1]=*screen_of(b);tri->v[2]=*screen_of(c);
    scene->shadow_count++;
}
/* Temporary diagnosis: PORT_CULL_FLIP=1 reverses the winding decision. */
/* Debug: 1 reverses the cull winding for the current draw. */
int NitroPort_G3dCullFlip;
static int cull_flip(void)
{
    static int init;
    if(!init){
        const char *v=getenv("PORT_CULL_FLIP");
        init=1;
        if(v && v[0] && atoi(v)!=0)NitroPort_G3dCullFlip=1;
    }
    return NitroPort_G3dCullFlip;
}
/* Whether the polygon being built is culled: facing the side not drawn. */
static int polygon_culled(void)
{
    unsigned mask=(sPc.attr>>6)&3u;
    int front=sPc.front^cull_flip();
    return mask && !(mask & (front?2u:1u));
}
/* Cull a screen-space triangle and stage what's left. 1 if it had no area
 * on the screen (edge on). */
static int add_screen_triangle(const NitroGx3dVertex *aa,const NitroGx3dVertex *bb,
                               const NitroGx3dVertex *cc)
{
    NitroGx3dTriangle *tri;
    int64_t cross=(int64_t)(bb->x-aa->x)*(cc->y-aa->y)-
                  (int64_t)(bb->y-aa->y)*(cc->x-aa->x);
    int front=sPc.front^cull_flip(), mask=(sPc.attr>>6)&3;
    sDiag.lastAttr=sPc.attr;
    if(!cross){sDiag.degenerate++;return 1;}
    if(!mask){sDiag.cullBoth++;return 0;}
    if(!(mask & (front?2:1))){sDiag.cullFacing++;return 0;}
    if(sStagedCount>=sizeof(sStaged)/sizeof(sStaged[0]))return 0;
    tri=&sStage[sStagedCount++];
    tri->v[0]=*aa;tri->v[1]=*bb;tri->v[2]=*cc;
    tri->polygon_attr=sPc.attr;
    tri->texture_param=sPc.texparam;
    tri->palette_base=sPc.plttbase;
    tri->soft=sReplaying?sReplaySoft:0u;
    return 0;
}
static void stage_triangle(GeoVertex *a,GeoVertex *b,GeoVertex *c)
{
    /* (the clipping goes through pointers: the vertices themselves, and the
     * new ones made where an edge crosses a plane, in pool; copying whole
     * GeoVertex structures between its passes was most of what it cost) */
    GeoVertex pool[CLIP_POOL],*v[12],*tmp[12];
    unsigned i,p,n=3,clipped=0,made=0;
    sec_push(SEC_TRI);
    /* All three outside one plane: nothing is left (but for the shadows,
     * if it's only the view's sides). None outside any: no clipping
     * needed. Most of a map is one or the other. */
    if(a->outside & b->outside & c->outside){
        if(sShadowCapture && !((a->outside & b->outside & c->outside)&0x30u))keep_for_shadow(a,b,c);
        sDiag.clipped++;
        sec_pop();
        return;
    }
    light_vertex(a);light_vertex(b);light_vertex(c);
    if(!(a->outside | b->outside | c->outside)){
        /* (facing away: decided by the polygon already, before working out
         * where its corners are on the screen; add_screen_triangle would
         * cull it after) */
        if(polygon_culled()){
            if(!((sPc.attr>>6)&3u))sDiag.cullBoth++;else sDiag.cullFacing++;
            keep_for_shadow(a,b,c);
            sec_pop();
            return;
        }
        if(add_screen_triangle(screen_of(a),screen_of(b),screen_of(c)))
            keep_for_shadow(a,b,c);
        sec_pop();
        return;
    }
    /* Crossing the view's sides, or culled: the whole of it for the shadows. */
    if(sShadowCapture && (((a->outside|b->outside|c->outside)&0x0Fu) || polygon_culled()))
        keep_for_shadow(a,b,c);
    v[0]=a;v[1]=b;v[2]=c;
    for(p=0;p<6;p++){
        unsigned m=0;
        /* A plane none of the three is outside of doesn't cut the triangle
         * (nor what's left of it). */
        if(!((a->outside|b->outside|c->outside)&(1u<<p)))continue;
        for(i=0;i<n;i++){
            GeoVertex *left=v[i],*right=v[(i+1)%n];
            int64_t da=plane_distance(left,(int)p),db=plane_distance(right,(int)p);
            if(da>=0 && m<12)tmp[m++]=left;
            if((da<0)!=(db<0)&&m<12&&made<CLIP_POOL){
                float t=(float)da/(float)(da-db);
                interpolate_into(left,right,t,&pool[made]);
                tmp[m++]=&pool[made++];
                clipped=1;
            }
            if(da<0)clipped=1;
        }
        if(m<3){sDiag.clipped++;sec_pop();return;}
        memcpy(v,tmp,m*sizeof(v[0]));n=m;
    }
    for(i=1;i+1<n;i++)
        add_screen_triangle(screen_of(v[0]),screen_of(v[i]),screen_of(v[i+1]));
    if(clipped){sStagedClipped=1;sStagedVertices+=n;}
    sec_pop();
}

static void begin_polygon(void)
{
    NitroGx3dScene *scene=dest_scene();
    sStage=scene->count+16u<=NITRO_GX3D_MAX_TRIANGLES?&scene->triangles[scene->count]:sStaged;
    sStagedCount=0;sStagedVertices=0;sStagedClipped=0;
    sDiag.polygons++;
}
/* POLYGON_ATTR bit 12 clear: a polygon that crosses the far plane isn't
 * drawn at all (rather than clipped there). Outcode bit 5 is the far
 * plane (w - z < 0). In the wider or taller view it's clipped there
 * instead: that view sees past the DS's edges, where a big ground polygon
 * reaching past the far plane would leave a black hole (Route 211 West's
 * river, from 378,532). */
static int far_hidden(unsigned outside)
{
    if((outside & 0x20u) && !(s.attr & (1u<<12)) && s.wideNum==s.wideDen && s.tallNum==s.tallDen){sDiag.clipped++;return 1;}
    return 0;
}
/* Nothing of the polygon is drawn: all its vertices outside the same clip
 * plane (most of a big map), or crossing the far plane (far_hidden).
 * any/all: its vertices' outcodes OR'd/AND'ed. */
static int polygon_hidden(unsigned any,unsigned all)
{
    /* (With the sun shadows on, one outside only the view's sides goes on
     * to stage_triangle, which keeps it for them.) */
    if(all && !(sShadowCapture && !(all&0x30u))){sDiag.clipped++;return 1;}
    return far_hidden(any);
}

/* The DS stores each polygon that survives culling and clipping in its
 * polygon RAM (2048 polygons) and its vertices in vertex RAM (6144); what
 * doesn't fit is dropped. Polygons that are culled or entirely outside the
 * view take no room, which matters for big maps that are mostly off-screen.
 * newVertices: the vertices this polygon adds when it isn't clipped (strips
 * share the previous polygon's). A clipped polygon stores its clipped
 * outline instead. */
static void end_polygon(unsigned newVertices)
{
    NitroGx3dScene *scene=dest_scene();
    unsigned i, vertices;
    sLastTriFirst=scene->count;sLastTriAdded=0;
    if(!sStagedCount)return;
    vertices=sStagedClipped?sStagedVertices:newVertices;
    if(s.framePolygons>=2048u || s.frameVertices+vertices>6144u){
        scene->dropped++;
        sDiag.overLimit++;
        return;
    }
    s.framePolygons++;
    s.frameVertices+=vertices;
    {
        /* The polygon's top and bottom screen lines, for the DS's drawing
         * order (NitroPort_Gx3dDrawOrder). */
        int top=192,bottom=0,k;
        uint32_t key;
        for(i=0;i<sStagedCount;i++)for(k=0;k<3;k++){
            int y=sStage[i].v[k].y>>8;
            if(y<top)top=y;
            if(y>bottom)bottom=y;
        }
        if(top<0)top=0;
        if(bottom>255)bottom=255;
        key=((uint32_t)bottom<<8)|(uint32_t)top;
        if(NitroPort_Gx3dTriangleTranslucent(&sStage[0]))key|=1u<<16;
        for(i=0;i<sStagedCount;i++)sStage[i].sort_key=key;
    }
    for(i=0;i<sStagedCount;i++){
        unsigned a=(sStage[i].polygon_attr>>16)&31u;
        sDiag.triangles++;
        if(a==31u)sDiag.alphaOpaque++;
        else if(a==0u)sDiag.alphaWire++;
        else sDiag.alphaTranslucent++;
        if(scene->count>=NITRO_GX3D_MAX_TRIANGLES){scene->dropped++;continue;}
        /* (staged in the scene already, in place: counted in) */
        if(sStage!=&scene->triangles[scene->count-i])scene->triangles[scene->count]=sStage[i];
        scene->count++;
        sLastTriAdded++;
    }
}

/* ------------------------------------------------ in-between scenes
 * 60 frames a second in the field: the game draws a scene every other
 * V-blank. With the in-between scenes on (NitroPort_Gx3dSetInterpolation),
 * each polygon that isn't wholly outside the view is kept as the game
 * drew it (its vertices in clip space, before clipping and culling: a
 * PolyRecord), and at each SWAP_BUFFERS the new scene's polygons are
 * matched with the scene before's, in order (the game draws the same
 * things in the same order from one scene to the next; a polygon's
 * signature is its kind, not its texture's address or its colour, which
 * animate), and a scene is made of each polygon halfway between its two
 * places, clipped and culled as any other (replay_polygon). A polygon
 * with no match, or one that moved more than a quarter of the screen,
 * is where the new scene has it. Too few matches (a cut, a new map): no
 * in-between scene. */
typedef struct PolyRecord {
    int32_t clip[4][4];      /* the vertices, in the order stage_triangle takes them */
    int32_t st[4][2];
    float px[4], py[4];      /* where they are on the screen, in DS pixels (onScreen) */
    uint16_t color[4];       /* lit */
    uint32_t attr, texparam, plttbase, sig;
    uint8_t count;           /* 3, or 4: triangles (0, 1, 2) and (0, 2, 3) */
    uint8_t onScreen;        /* all its vertices in front of the camera (w > 0) */
    uint16_t ntri;           /* its triangles in its scene: ntri from tri0 */
    uint32_t tri0;
    /* (screenOk: all its vertices inside the view, with the viewport
     * then; their depths as to_screen had them; replay_blended) */
    uint32_t sdepth[4];
    uint32_t viewport;
    uint8_t screenOk, pad[3];
} PolyRecord;
#define MAX_RECORDS 4096u
#define MATCH_LOOKAHEAD 48u
/* Pairing a polygon (match_records): among the scene before's polygons of
 * its kind, MATCH_WINDOW either side of where the order says, the one
 * nearest to where it is now less the scene's motion, if nearer than
 * MATCH_NEAR DS pixels (a vertex, on average). */
#define MATCH_WINDOW 64
#define MATCH_NEAR 16.0f
#define MATCH_SURE 1.0f
#define ORDER_SLACK 3.0f   /* (match_records: the order's pair, if no further than this from the nearest's) */
static int sInterpWanted, sInterp;
static PolyRecord *sRec[2];              /* [sRecBuild]: this scene's; the other: the scene before's */
/* What matching looks at of each record (match_records), apart: the
 * window's search (up to MATCH_WINDOW either side, for every polygon the
 * order doesn't pair where the scene's motion puts it: on the Cycling Road
 * at a ride, the ground's rows each moving their own way, many) read a
 * whole record for each, 160 bytes, a cache line or two apiece on the 3DS:
 * half the in-between scene's time, 3-9 ms a scene (2026-11-02). Here 8
 * and 32 bytes, filled as the records are (the same bytes: the same
 * pairs, bit for bit). */
typedef struct RecTag {
    uint32_t sig;
    uint8_t count, onScreen;
    uint16_t unused;
    float px0, py0;           /* (its first corner: most of the window's are far, told by it alone) */
    float w0;                 /* (and its w: static_rematch's first look, by the camera's move) */
    float px2, py2, w2;       /* (and its third: a polygon's own, not a neighbour's sharing a corner) */
} RecTag;
typedef struct RecPos {
    float px[4], py[4];
} RecPos;
static RecTag *sTag[2];
static RecPos *sPos[2];
static unsigned sRecCount[2], sRecBuild;
static int sRecBeforeValid;
/* Each mailbox slot's in-between scene (the one between its scene and the
 * scene before), made before the slot is published: with the scene, the
 * display has its in-between scene too (NitroPort_Gx3dMidOf). */
static NitroGx3dScene *sMids[3];
static int sMidOk[3];
static int32_t *sMatch;                  /* for each of this scene's polygons, the one before's, or -1 */
static unsigned sMidMatched, sMidPolygons;

static uint32_t viewport_key(void)
{
    return (uint32_t)(s.viewport[0]&255)|((uint32_t)(s.viewport[1]&255)<<8)|
           ((uint32_t)(s.viewport[2]&255)<<16)|((uint32_t)(s.viewport[3]&255)<<24);
}
/* (record_polygon: the polygon's own viewport, PolyCtx) */
static uint32_t polygon_viewport_key(void)
{
    return (uint32_t)(sPc.viewport[0]&255)|((uint32_t)(sPc.viewport[1]&255)<<8)|
           ((uint32_t)(sPc.viewport[2]&255)<<16)|((uint32_t)(sPc.viewport[3]&255)<<24);
}
static uint32_t record_signature(unsigned n)
{
    /* Its kind: the attributes but its alpha (fades), the texture's
     * format, size and repeat/flip but not its address (an animation's
     * frames), and its vertex count. */
    uint32_t h=(sPc.attr&~(31u<<16))*2654435761u;
    h^=(sPc.texparam&0xFFFF0000u)+0x9E3779B9u+(h<<6)+(h>>2);
    h^=n*0x85EBCA6Bu;
    return h;
}
static void record_polygon(GeoVertex *a,GeoVertex *b,GeoVertex *c,GeoVertex *d)
{
    GeoVertex *v[4];
    PolyRecord *r;
    unsigned k,n=d?4u:3u;
    if(!sInterp || sReplaying || !sRec[sRecBuild] || sRecCount[sRecBuild]>=MAX_RECORDS)return;
    /* All outside one plane: not drawn, as without the sun shadows (they
     * keep it, outside only the view's sides; the geometry thread passes
     * over lists of them): the in-between scenes are the same either way. */
    if(a->outside & b->outside & c->outside & (d?d->outside:0x3Fu))return;
    v[0]=a;v[1]=b;v[2]=c;v[3]=d;
    r=&sRec[sRecBuild][sRecCount[sRecBuild]++];
    for(k=0;k<n;k++){
        memcpy(r->clip[k],v[k]->clip,sizeof(r->clip[k]));
        r->st[k][0]=v[k]->s;r->st[k][1]=v[k]->t;
        r->color[k]=v[k]->lit?v[k]->color:shade(v[k]->normal);
    }
    r->count=(uint8_t)n;
    r->attr=sPc.attr;r->texparam=sPc.texparam;r->plttbase=sPc.plttbase;
    r->sig=record_signature(n);
    r->tri0=sLastTriFirst;r->ntri=(uint16_t)sLastTriAdded;
    r->viewport=polygon_viewport_key();
    r->screenOk=!(a->outside|b->outside|c->outside|(d?d->outside:0u));
    for(k=0;k<n && r->screenOk;k++){
        if(!v[k]->hasScreen){r->screenOk=0;break;}
        r->sdepth[k]=v[k]->screen.depth;
    }
    r->onScreen=1;
    for(k=0;k<n;k++){
        if(r->clip[k][3]<=0){r->onScreen=0;break;}
        r->px[k]=(float)r->clip[k][0]/(float)r->clip[k][3]*128.0f;
        r->py[k]=(float)r->clip[k][1]/(float)r->clip[k][3]*96.0f;
    }
    if(!r->onScreen)r->screenOk=0;   /* (w = 0, all of it at 0: inside, but no place on the screen) */
    {
        size_t at=(size_t)(r-sRec[sRecBuild]);
        RecTag *tag=&sTag[sRecBuild][at];
        tag->sig=r->sig;tag->count=r->count;tag->onScreen=r->onScreen;tag->unused=0;
        memcpy(&tag->px0,&r->px[0],sizeof(tag->px0));
        memcpy(&tag->py0,&r->py[0],sizeof(tag->py0));
        tag->w0=(float)r->clip[0][3];
        memcpy(&tag->px2,&r->px[2],sizeof(tag->px2));
        memcpy(&tag->py2,&r->py[2],sizeof(tag->py2));
        tag->w2=(float)r->clip[2][3];
        memcpy(sPos[sRecBuild][at].px,r->px,sizeof(r->px));
        memcpy(sPos[sRecBuild][at].py,r->py,sizeof(r->py));
    }
}
/* A polygon as the game would have drawn it with these vertices (clip),
 * into dest_scene(): clipped, culled, its triangles staged and stored. */
static void replay_polygon(const PolyRecord *r,int32_t clip[4][4])
{
    GeoVertex v[4];
    unsigned k,any=0,all=0x3Fu;
    uint32_t attr=s.attr,texparam=s.texparam,plttbase=s.plttbase;
    s.attr=r->attr;s.texparam=r->texparam;s.plttbase=r->plttbase;s.runSerial++;
    for(k=0;k<r->count;k++){
        memset(&v[k],0,sizeof(v[k]));
        memcpy(v[k].clip,clip[k],sizeof(v[k].clip));
        v[k].s=r->st[k][0];v[k].t=r->st[k][1];
        v[k].color=r->color[k];v[k].lit=1;
        v[k].outside=(uint8_t)outcode(v[k].clip);
        any|=v[k].outside;all&=v[k].outside;
    }
    begin_polygon();
    if(!polygon_hidden(any,all)){
        sPolygonFront=polygon_front(&v[0],&v[1],&v[2]);
        pc_take();
        stage_triangle(&v[0],&v[1],&v[2]);
        if(r->count==4)stage_triangle(&v[0],&v[2],&v[3]);
        end_polygon(1);   /* (the DS's vertex RAM: as the scene's own, roughly) */
    }
    s.attr=attr;s.texparam=texparam;s.plttbase=plttbase;s.runSerial++;
}
/* to_screen's viewport transform, from px and py (DS pixels from the
 * middle): x = (X / W + 1) * width / 2 + x0, y = (1 - Y / W) * height / 2
 * + top, in 1/256 pixel; worked out once a scene (blend_viewport). */
typedef struct BlendView { float ax, bx, ay, by; } BlendView;
static BlendView blend_viewport(void)
{
    BlendView b;
    float width=(float)((s.viewport[2]-s.viewport[0]+1)&0x1FF);
    float height=(float)((s.viewport[3]-s.viewport[1]+1)&0xFF);
    b.ax=width;
    b.bx=width*128.0f+(float)(s.viewport[0]&255)*256.0f+0.5f;
    b.ay=-height*(4.0f/3.0f);
    b.by=height*128.0f+(float)((191-(s.viewport[3]&255))&255)*256.0f+0.5f;
    return b;
}
/* The same, for a polygon wholly inside the view in both scenes (p's and
 * c's screenOk, the same viewport), without clipping it or projecting it
 * again: halfway between in clip space is inside the view too (it's
 * convex), and on the screen it's between where the two scenes have it
 * (px, py, as matching has them; the depths to_screen gave), weighed by
 * their w: the projection of the halfway point, x = (X0 + X1) / (W0 +
 * W1), the same for y and depth, to the rounding. Most of a scene's
 * polygons, and most of the in-between scene's time (two thirds on the
 * Cycling Road at a ride, 5.5-7.5 ms a scene, 2026-11-02): one division a
 * vertex here rather than three, and none of the clipping's copies.
 * clip: halfway, as replay_polygon has it. */
static void replay_blended(const PolyRecord *p,const PolyRecord *c,int32_t clip[4][4],const BlendView *bv)
{
    NitroGx3dVertex v[4];
    unsigned k;
    uint32_t attr=s.attr,texparam=s.texparam,plttbase=s.plttbase;
    s.attr=c->attr;s.texparam=c->texparam;s.plttbase=c->plttbase;s.runSerial++;
    for(k=0;k<c->count;k++){
        float w0=(float)p->clip[k][3],w1=(float)c->clip[k][3];
        float r=1.0f/(w0+w1),t=w1*r,dz;
        float px=p->px[k]+(c->px[k]-p->px[k])*t,py=p->py[k]+(c->py[k]-p->py[k])*t;
        memset(&v[k],0,sizeof(v[k]));
        memcpy(v[k].clip,clip[k],sizeof(v[k].clip));
        dz=(float)((int32_t)c->sdepth[k]-(int32_t)p->sdepth[k])*t;
        v[k].x=floor_small(px*bv->ax+bv->bx);
        v[k].y=floor_small(py*bv->ay+bv->by);
        v[k].depth=(uint32_t)((int32_t)p->sdepth[k]+(int32_t)(dz+(dz>=0?0.5f:-0.5f)));
        v[k].inv_w=2.0f*r;
        v[k].s=c->st[k][0]/16.0f;v[k].t=c->st[k][1]/16.0f;
        v[k].color=c->color[k];
    }
    begin_polygon();
    sPolygonFront=clip_front(clip[0],clip[1],clip[2]);
    pc_take();
    add_screen_triangle(&v[0],&v[1],&v[2]);
    if(c->count==4)add_screen_triangle(&v[0],&v[2],&v[3]);
    end_polygon(1);
    s.attr=attr;s.texparam=texparam;s.plttbase=plttbase;s.runSerial++;
}
/* Where a vertex is on the screen, -1..1 (w > 0). */
static int ndc_of(const int32_t clip[4],float *x,float *y)
{
    if(clip[3]<=0)return 0;
    *x=(float)clip[0]/(float)clip[3];*y=(float)clip[1]/(float)clip[3];
    return 1;
}
/* Pair this scene's polygons (C, n) with the scene before's (P, m).
 * First in order (the game draws the same things in the same order),
 * skipping what's in one but not the other (the nearest place the two
 * agree again, MATCH_LOOKAHEAD ahead at most): the scene's motion is the
 * middle of those pairs' moves (most of a scene moves with the camera).
 * Then each polygon again, with the polygon of its kind nearest to where
 * it is less that motion, MATCH_WINDOW either side of where the order
 * says: a map's many tiles of one kind are told apart by where they are,
 * not by their order (which shifts as tiles come into the view and leave
 * it). out[j]: P's index, or -1. The number paired. */
static float median_of(float *v,unsigned n)
{
    /* (selection: Hoare's, to the middle; v is reordered) */
    unsigned lo=0,hi=n-1u,mid=n/2u;
    while(lo<hi){
        float pivot=v[(lo+hi)/2u];
        unsigned i=lo,j=hi;
        while(i<=j){
            while(v[i]<pivot)i++;
            while(v[j]>pivot)j--;
            if(i<=j){
                float t=v[i];v[i]=v[j];v[j]=t;
                i++;
                if(j==0)break;
                j--;
            }
        }
        if(mid<=j)hi=j;
        else if(mid>=i)lo=i;
        else break;
    }
    return v[mid];
}
/* (limit: the average past which the caller doesn't care; it stops
 * there, returning at least the limit) */
static float poly_distance(const RecPos *p,const RecPos *c,unsigned count,float dx,float dy,float limit)
{
    float d=0.0f,stop=limit*(float)count;
    unsigned k;
    for(k=0;k<count;k++){
        d+=fabsf(c->px[k]-(p->px[k]+dx))+fabsf(c->py[k]-(p->py[k]+dy));
        if(d>=stop)return limit;
    }
    return d/(float)count;
}
/* Whether poly_distance would stop at the first corner (its first step
 * alone at the limit or past it: the limit), from the tags alone: the
 * window's search, most of whose polygons of a kind are far, without
 * their corners' table. The same sums, the same answer. */
static int first_far(const RecTag *p,const RecTag *c,float dx,float dy,float limit)
{
    float d=0.0f,stop=limit*(float)c->count;
    d+=fabsf(c->px0-(p->px0+dx))+fabsf(c->py0-(p->py0+dy));
    return d>=stop;
}
/* The scene's motion as match_records last worked it out (DS pixels, as
 * PolyRecord.px/py: x / w * 128, y / w * 96); valid with 8 pairs or more. */
static int sMotionValid;
static uint8_t *sPUsed;   /* (the scene before's records paired with one of this one's) */
static int32_t sOrderOut[MAX_RECORDS], sOwner[MAX_RECORDS];   /* (match_records: the order's pairs; each before's pair) */
static float sMotionX, sMotionY;
/* The motion the scene before had (sMotionValid then): the camera's pace
 * at a walk or a run is steady from one scene to the next. */
static int sPrevMotionValid;
static float sPrevMotionX, sPrevMotionY;
/* How many of a sample of this scene's polygons (up to 64, spread through
 * it) have one of their kind in the scene before, near where the order
 * pairs them, where the motion (dx, dy) puts it (2 DS pixels, a vertex on
 * average). */
static unsigned motion_support(const RecTag *P,const RecPos *PP,unsigned m,const RecTag *C,const RecPos *CP,unsigned n,
                               const int32_t *out,float dx,float dy)
{
    unsigned j,found=0,step=n/64u+1u;
    for(j=0;j<n;j+=step){
        int center=out[j]>=0?out[j]:(int)j,lo=center-MATCH_WINDOW,hi=center+MATCH_WINDOW,q;
        if(!C[j].onScreen)continue;
        if(lo<0)lo=0;
        if(hi>(int)m-1)hi=(int)m-1;
        for(q=lo;q<=hi;q++){
            if(P[q].sig!=C[j].sig || !P[q].onScreen || P[q].count!=C[j].count)continue;
            if(first_far(&P[q],&C[j],dx,dy,2.0f*MATCH_SURE))continue;
            if(poly_distance(&PP[q],&CP[j],C[j].count,dx,dy,2.0f*MATCH_SURE)<2.0f*MATCH_SURE){found++;break;}
        }
    }
    return found;
}
static NitroGx3dThreadOps sOps;   /* (NitroPort_Gx3dStartThread) */
/* (the [perf] in-between matching line, NitroPort_Gx3dMatchWork) Its
 * time in its four parts: the order's pairs, the scene's motion, each
 * again by where it is (the window's search among them), one each; the
 * polygons, those searched for, the window's places looked at. Only the
 * geometry thread writes them. */
static uint64_t sMatchPart[4];
static uint32_t sMatchPolygons, sMatchSearched, sMatchScanned, sMatchQuick;
static uint64_t match_ticks(void)
{
    return sOps.ticks?sOps.ticks(sOps.context):0;
}
void NitroPort_Gx3dMatchWork(uint64_t part[4],uint32_t *polygons,uint32_t *searched,uint32_t *scanned)
{
    unsigned k;
    for(k=0;k<4;k++)part[k]=*(volatile uint64_t *)&sMatchPart[k];
    if(polygons)*polygons=*(volatile uint32_t *)&sMatchPolygons;
    if(searched)*searched=*(volatile uint32_t *)&sMatchSearched;
    if(scanned)*scanned=*(volatile uint32_t *)&sMatchScanned;
}
/* (match_records) The scene before's polygon q for this one's j, one of
 * its kind, in front of the camera, a pixel at most from where the motion
 * (dx, dy) puts it; not `not' (one already looked at). */
#define MATCH_LOCAL 2.0f
static int match_fits(const RecTag *P,const RecPos *PP,unsigned m,const RecTag *C,const RecPos *CP,
                      unsigned j,int q,int not,float dx,float dy)
{
    if(q<0 || q>=(int)m || q==not)return 0;
    if(P[q].sig!=C[j].sig || !P[q].onScreen || P[q].count!=C[j].count)return 0;
    return poly_distance(&PP[q],&CP[j],C[j].count,dx,dy,MATCH_SURE)<MATCH_SURE;
}
/* Whether two records are the same polygon of a model, by its texture's
 * place on it: every corner's texture coordinates the same (a model drawn
 * again, its parts in its order: the same; another part of its kind,
 * another face of a ball, mostly not; a map's tiles of one kind often all
 * the same, telling nothing). */
static int same_st(const PolyRecord *a,const PolyRecord *b)
{
    unsigned k;
    if(a->count!=b->count)return 0;
    for(k=0;k<a->count;k++)if(a->st[k][0]!=b->st[k][0] || a->st[k][1]!=b->st[k][1])return 0;
    return 1;
}
#define ORDER_SAME_FAR 2.0f   /* (match_records: the order's pair, the same polygon, if no further than this many times near) */
static unsigned match_records(const RecTag *P,const RecPos *PP,const PolyRecord *PR,unsigned m,
                              const RecTag *C,const RecPos *CP,const PolyRecord *CR,unsigned n,int32_t *out)
{
    unsigned i=0,j=0,matched=0,moves=0;
    float dx=0.0f,dy=0.0f,near;
    uint64_t t0=match_ticks(),t1,t2,t3;
    float ldx=0.0f,ldy=0.0f;   /* (where the last pair moved) */
    int haveLocal=0;
    static float mx[256],my[256];
    int offset=0;
    /* in order */
    while(j<n){
        unsigned k,skipP=0,skipC=0;
        if(i<m && P[i].sig==C[j].sig){out[j++]=(int32_t)i++;continue;}
        for(k=1;k<=MATCH_LOOKAHEAD;k++){
            if(i+k<m && P[i+k].sig==C[j].sig){skipP=k;break;}
            if(j+k<n && i<m && C[j+k].sig==P[i].sig){skipC=k;break;}
        }
        if(skipP){i+=skipP;continue;}
        if(skipC){
            while(skipC--)out[j++]=-1;
            continue;
        }
        out[j++]=-1;
        if(i<m)i++;
    }
    t1=match_ticks();
    /* the scene's motion: the middle of the pairs' moves (some of them) */
    for(j=0;j<n && moves<256u;j+=1u+n/256u){
        if(out[j]<0 || !P[out[j]].onScreen || !C[j].onScreen)continue;
        mx[moves]=CP[j].px[0]-PP[out[j]].px[0];
        my[moves]=CP[j].py[0]-PP[out[j]].py[0];
        moves++;
    }
    if(moves>=8u){dx=median_of(mx,moves);dy=median_of(my,moves);}
    /* The order's pairs give the motion only while the order holds. A
     * map's block coming into the view puts its tiles among the rest,
     * all of one kind, and every pair after it is a tile with another
     * (Route 205's lawn at a run, 2026-10-27: its tiles halfway to the
     * wrong ones, holes and stretched stairs in the in-between scene).
     * So the motion that most of a sample of polygons fits: the order's
     * or the scene before's (the camera's pace is steady); none only
     * without either. (Not none against a moving camera's: a floor moving
     * a tile a scene, the bike's top gear, has every tile where its
     * neighbour was, and none fitted them all: the floor at 30.) The
     * order's wins a tie. */
    if(n>=16u){
        float cx[3],cy[3];
        unsigned c=0,k,best=0,bestSupport=0;
        if(moves>=8u){cx[c]=dx;cy[c]=dy;c++;}
        if(sPrevMotionValid && (sPrevMotionX!=0.0f || sPrevMotionY!=0.0f) &&
           (!c || sPrevMotionX!=dx || sPrevMotionY!=dy)){cx[c]=sPrevMotionX;cy[c]=sPrevMotionY;c++;}
        if(!c){cx[c]=0.0f;cy[c]=0.0f;c++;}
        for(k=0;k<c;k++){
            unsigned support=motion_support(P,PP,m,C,CP,n,out,cx[k],cy[k]);
            if(support>bestSupport){bestSupport=support;best=k;}
        }
        if(bestSupport>0){
            if(moves<8u || cx[best]!=dx || cy[best]!=dy)moves=8u;   /* (valid: it fits) */
            dx=cx[best];dy=cy[best];
        }
    }
    sMotionValid=moves>=8u;
    sPrevMotionValid=sMotionValid;
    sPrevMotionX=dx;sPrevMotionY=dy;
    sMotionX=dx;sMotionY=dy;
    /* (a figure that moves on its own, the player against the camera's
     * motion: as far again as the scene moves) */
    near=MATCH_NEAR+1.5f*(fabsf(dx)+fabsf(dy));
    memcpy(sOrderOut,out,n*sizeof(*out));
    t2=match_ticks();
    /* each again, by where it is */
    for(j=0;j<n;j++){
        int center=out[j]>=0?out[j]:(int)j+offset,order=out[j],lo,hi,q,best=-1;
        float bestD=near;
        int shifted=(int)j+offset;
        if(!C[j].onScreen){
            /* (behind the camera in part: in order, or not at all) */
            if(out[j]>=0 && P[out[j]].onScreen)out[j]=-1;
            if(out[j]>=0)matched++;
            continue;
        }
        /* The pair the order gave, where the scene's motion puts it (a
         * pixel at most): that one, without looking further. (Most are:
         * the window's search, every polygon of a kind against each
         * other, took the in-between scene longer than the scene itself
         * where a model is many polygons of one kind, the starters'
         * briefcase: 2026-10-26.) */
        if(out[j]>=0 && P[out[j]].onScreen && P[out[j]].count==C[j].count &&
           poly_distance(&PP[out[j]],&CP[j],C[j].count,dx,dy,MATCH_SURE)<MATCH_SURE){
            offset=out[j]-(int)j;matched++;
            ldx=C[j].px0-P[out[j]].px0;ldy=C[j].py0-P[out[j]].py0;haveLocal=1;
            continue;
        }
        /* The same, one off the order as the last pair was: polygons going
         * out of the view at one side and coming in at the other shift the
         * order by a few, and every pair after it is the order's
         * neighbour of its kind (on the Cycling Road at a ride, two in five
         * of the order's pairs, each searched for in the window: 60,000
         * places a scene, 3-7 ms on the 3DS, 2026-11-02). Then where the
         * pair before moved (the ground's rows each move their own way in
         * the perspective: a pixel or two off the scene's motion, near the
         * screen's bottom or top), if it's no more than MATCH_LOCAL from the
         * scene's. Either a pixel at most from where it puts it. */
        if(match_fits(P,PP,m,C,CP,j,shifted,out[j],dx,dy)){
            out[j]=shifted;offset=shifted-(int)j;matched++;sMatchQuick++;
            ldx=C[j].px0-P[shifted].px0;ldy=C[j].py0-P[shifted].py0;haveLocal=1;
            continue;
        }
        if(haveLocal && fabsf(ldx-dx)+fabsf(ldy-dy)<=MATCH_LOCAL){
            int pick=-1;
            if(match_fits(P,PP,m,C,CP,j,out[j],-1,ldx,ldy))pick=out[j];
            else if(match_fits(P,PP,m,C,CP,j,shifted,out[j],ldx,ldy))pick=shifted;
            if(pick>=0){
                out[j]=pick;offset=pick-(int)j;matched++;sMatchQuick++;
                ldx=C[j].px0-P[pick].px0;ldy=C[j].py0-P[pick].py0;
                continue;
            }
        }
        lo=center-MATCH_WINDOW;hi=center+MATCH_WINDOW;
        if(lo<0)lo=0;
        if(hi>(int)m-1)hi=(int)m-1;
        sMatchSearched++;
        sMatchScanned+=(uint32_t)(hi-lo+1);
        for(q=lo;q<=hi;q++){
            float d;
            if(P[q].sig!=C[j].sig || !P[q].onScreen || P[q].count!=C[j].count)continue;
            if(first_far(&P[q],&C[j],dx,dy,bestD))continue;
            d=poly_distance(&PP[q],&CP[j],C[j].count,dx,dy,bestD);
            if(d<bestD){bestD=d;best=q;}
        }
        /* The order's pair when it's nearly as near as the nearest: a model
         * that turns or sways (the starters' Poké Balls in the briefcase,
         * wobbling) has its parts a pixel or two from where they were, and
         * as near a part of its kind (the ball's other faces, the other
         * balls): taken, the in-between scene showed bits of the wrong
         * ones, grey blocks (2026-10-27). Only while the scene itself
         * stays (a map scrolling, the order shifts as its tiles come and go:
         * a cliff's tile paired a little off left a crack). */
        if(order>=0 && order!=best && fabsf(dx)+fabsf(dy)<MATCH_SURE &&
           P[order].onScreen && P[order].count==C[j].count){
            float d=poly_distance(&PP[order],&CP[j],C[j].count,dx,dy,near);
            if(d<near && (best<0 || d<=bestD+ORDER_SLACK)){best=order;bestD=d;}
        }
        /* The order's pair when it's the same polygon (same_st) and the
         * nearest of its kind isn't: a model moving or turning fast, its
         * parts of one kind each nearer another's place in the scene
         * before than its own (the starters' Poké Balls jumping out of
         * the briefcase, spinning, as the camera closed in: their faces
         * paired with each other's, and with the case's, and the
         * in-between scenes showed grey specks on the balls and the case's
         * handle torn, a video of 2026-11-06). As far as twice near. */
        if(order>=0 && order!=best && P[order].onScreen && P[order].count==C[j].count &&
           same_st(&PR[order],&CR[j]) && (best<0 || !same_st(&PR[best],&CR[j]))){
            float d=poly_distance(&PP[order],&CP[j],C[j].count,dx,dy,ORDER_SAME_FAR*near);
            if(d<ORDER_SAME_FAR*near){best=order;bestD=d;}
        }
        /* What the camera follows stays where it was on the screen as the
         * scene moves: the player, and one who follows him. The order's
         * pair where it was (a pixel at most), when that fits better than
         * anything the scene's motion explains: the scene moving further
         * than half the gap between the two (at a run, with a scene left
         * out), Cheryl behind the player in Eterna Forest took his place
         * from the scene before, and jumped about (2026-10-27). */
        if(order>=0 && order!=best && P[order].onScreen && P[order].count==C[j].count){
            /* (only when the motion's fit is clearly off: a map's floor
             * moves unevenly in the perspective, and a tile's neighbour
             * of its kind, paired by an order that shifted, can be where
             * it is now when the scene moved by a tile) */
            float clearly=fmaxf(4.0f*MATCH_SURE,0.5f*(fabsf(dx)+fabsf(dy)));
            float still=poly_distance(&PP[order],&CP[j],C[j].count,0.0f,0.0f,MATCH_SURE);
            if(still<MATCH_SURE && (best<0 || bestD>clearly))best=order;
        }
        out[j]=best;
        if(best>=0){
            offset=best-(int)j;matched++;
            ldx=C[j].px0-P[best].px0;ldy=C[j].py0-P[best].py0;haveLocal=1;
        }
    }
    /* One each: a polygon of the scene before paired with two of this
     * one's goes to the nearer (where the scene's motion puts it, or where
     * it was: what the camera follows; a tie, the order's pair, else the
     * first); the other has none, and is where it is now. A figure new in
     * the scene beside one of its kind (the follower Pokémon's Poké Ball
     * made again beside the player as it closed, 2026-10-29) took the
     * player's pair, by the order and by nearness: the in-between scene
     * drew it halfway to the player, a flicker to the side. */
    t3=match_ticks();
    for(j=0;j<m;j++)sOwner[j]=-1;
    for(j=0;j<n;j++){
        int q=out[j],o;
        float dj,doo;
        if(q<0)continue;
        o=sOwner[q];
        if(o<0){sOwner[q]=(int32_t)j;continue;}
        dj=fminf(poly_distance(&PP[q],&CP[j],C[j].count,dx,dy,1e9f),poly_distance(&PP[q],&CP[j],C[j].count,0.0f,0.0f,1e9f));
        doo=fminf(poly_distance(&PP[q],&CP[o],C[o].count,dx,dy,1e9f),poly_distance(&PP[q],&CP[o],C[o].count,0.0f,0.0f,1e9f));
        {
            /* (the one that's the same polygon as it, same_st, if only one
             * is: as above; two the same, two copies of a model, by where
             * they are) */
            int sj=same_st(&PR[q],&CR[j]),so=same_st(&PR[q],&CR[o]);
            if(sj!=so){dj=sj?0.0f:1.0f;doo=so?0.0f:1.0f;}
        }
        if(dj<doo || (dj==doo && sOrderOut[j]==q && sOrderOut[o]!=q)){
            out[o]=-1;sOwner[q]=(int32_t)j;
        }else{
            out[j]=-1;
        }
        matched--;
    }
    if(sOps.ticks){
        uint64_t t4=match_ticks();
        sMatchPart[0]+=t1-t0;sMatchPart[1]+=t2-t1;sMatchPart[2]+=t3-t2;sMatchPart[3]+=t4-t3;
    }
    sMatchPolygons+=n;
    return matched;
}
/* The in-between scene of the scene just finished (`now', its records
 * sRec[sRecBuild]) and the one before (sRec[sRecBuild ^ 1]), into sMid.
 * Whether there is one. */
/* (PIXEL PERFECT's sprites) A polygon's soft flags (NitroGx3dTriangle.
 * soft): the ways it moved on the screen by other than a whole number of
 * pixels a frame since the scene before (half the scene's move: the
 * in-between scene shows it halfway). Only what can be a sprite there
 * (sprite_texel_a_pixel): textured, every vertex at one depth, in the
 * 240 lines' view. The camera's perspective moves each row of the ground
 * by its own amount (running: 1.94 pixels a frame at the top of Eterna's
 * screen, 2.2 at the bottom, 2 at the player's row): a sprite snapped to
 * whole pixels there fell behind its ground and caught up a pixel at a
 * time, about 10 times a second near the bottom (a video at 120 frames a
 * second, 2026-10-30), the people's jiggle; on half pixels it moves with
 * its ground, a little soft that way while it moves. Still (the player,
 * whom the camera follows) or a whole number of pixels a frame (the
 * player's row), snapped as before. */
#define SOFT_NEAR 0.02f   /* (pixels a frame off a whole number: under it, a pixel's catching up every 50 frames or rarer) */
static uint32_t soft_of(const PolyRecord *p,const PolyRecord *c,const NitroGx3dScene *now)
{
    float dx,dy;
    unsigned k;
    uint32_t soft=0;
    if(now->screen_height!=240u || !((c->texparam>>26)&7u) || !p->onScreen || !c->onScreen || p->count!=c->count)
        return 0;
    for(k=1;k<c->count;k++)if(c->clip[k][3]!=c->clip[0][3])return 0;
    dx=0.5f*(c->px[0]-p->px[0])*((float)now->screen_width/256.0f);
    dy=0.5f*(c->py[0]-p->py[0])*(240.0f/192.0f);
    if(fabsf(dx-floorf(dx+0.5f))>SOFT_NEAR)soft|=NITRO_GX3D_SOFT_X;
    if(fabsf(dy-floorf(dy+0.5f))>SOFT_NEAR)soft|=NITRO_GX3D_SOFT_Y;
    return soft;
}
/* The camera's move in clip space. The field's camera keeps its angle and
 * only moves: every vertex of what stays where it is in the world (the
 * map, its props, the people standing) moves by the same 4 numbers in
 * clip space between two scenes, the far and the near alike, while on the
 * screen the near ground moves further (the perspective). Matching by
 * the screen's motion alone paired a ledge's steps (a row of one kind
 * every two DS pixels near the screen's bottom, moving 6 pixels a scene
 * against the scene's 4) one step off, and the in-between frames had
 * white lines along the rocks riding the Cycling Road (videos of
 * 2026-11-02, IMG_2955). sClipMotion: the middle of the pairs' moves
 * (their first corners), valid when at least half of them fit it on every
 * corner. On the Cycling Road they fit it exactly, to a clip unit or two
 * (rec_river: 99.6% of the corners); STATIC_FIT allows w / 16384 (1/128
 * of a DS pixel) and STATIC_SLACK clip units. Anything looser let things
 * that only happen to be where the move would put them in: the player's
 * shadow, 4 quads each as tall as the bike's move in a scene, paired a
 * quad off. Not valid (the camera turning or zooming: a battle's start, a
 * cut-scene): matching as it was. */
#define STATIC_FIT 14
#define STATIC_SLACK 8
#define STATIC_NEAR 0.0625f   /* (DS pixels: static_rematch's first look in the window, a corner's, well over STATIC_FIT's) */
#define STATIC_SAMPLES 256u
static int sClipMotionValid;
static int32_t sClipMotion[4];
static int32_t sStaticPair[MAX_RECORDS], sStaticOwner[MAX_RECORDS];
/* How far (clip units, summed) the scene before's p is from where the
 * camera's move mo puts c then, on every corner; -1 not within STATIC_FIT
 * on every one. */
static float static_misfit(const PolyRecord *p,const PolyRecord *c,const int32_t mo[4])
{
    unsigned k,i;
    int64_t e=0;
    if(p->count!=c->count || !p->onScreen || !c->onScreen)return -1.0f;
    for(k=0;k<c->count;k++){
        int64_t tol=((int64_t)c->clip[k][3]>>STATIC_FIT)+STATIC_SLACK;
        for(i=0;i<4;i++){
            int64_t d=(int64_t)c->clip[k][i]-mo[i]-p->clip[k][i];
            if(d<0)d=-d;
            if(d>tol)return -1.0f;
            e+=d;
        }
    }
    return (float)e;
}
/* The same from the tags alone (the first and third corners, their x, y
 * and w, as floats: a clip unit or two off): every pair's look, without
 * reading the records (a cache line or three each on the 3DS, after the
 * matching read the tags). Two corners: a neighbour of its kind shares
 * one with it (on the PC's rides, 2 of 5 in-between frames with holes left
 * with the first alone). */
static float static_corner_misfit(float pw,float px,float py,float cw,float cx,float cy,const int32_t mo[4])
{
    float tol=cw*(1.0f/(float)(1<<STATIC_FIT))+(float)STATIC_SLACK+2.0f,d,e;
    d=fabsf(cw-(float)mo[3]-pw);
    if(d>tol)return -1.0f;
    e=d;
    d=fabsf((cx*cw-px*pw)*(1.0f/128.0f)-(float)mo[0]);
    if(d>tol)return -1.0f;
    e+=d;
    d=fabsf((cy*cw-py*pw)*(1.0f/96.0f)-(float)mo[1]);
    if(d>tol)return -1.0f;
    return e+d;
}
static float static_tag_misfit(const RecTag *p,const RecTag *c,const int32_t mo[4])
{
    float e0,e2;
    if(p->count!=c->count || !p->onScreen || !c->onScreen)return -1.0f;
    e0=static_corner_misfit(p->w0,p->px0,p->py0,c->w0,c->px0,c->py0,mo);
    if(e0<0.0f)return -1.0f;
    e2=static_corner_misfit(p->w2,p->px2,p->py2,c->w2,c->px2,c->py2,mo);
    if(e2<0.0f)return -1.0f;
    return e0+e2;
}
static int clip_motion(const RecTag *PT,const RecTag *CT,unsigned n,const int32_t *out,int32_t mo[4])
{
    static float sample[3][STATIC_SAMPLES];
    static uint16_t at[STATIC_SAMPLES];
    unsigned j,i,count=0,fit=0,step=n/STATIC_SAMPLES+1u;
    for(j=0;j<n && count<STATIC_SAMPLES;j+=step){
        int q=out[j];
        if(q<0 || !CT[j].onScreen || !PT[q].onScreen || PT[q].count!=CT[j].count)continue;
        sample[0][count]=(CT[j].px0*CT[j].w0-PT[q].px0*PT[q].w0)*(1.0f/128.0f);
        sample[1][count]=(CT[j].py0*CT[j].w0-PT[q].py0*PT[q].w0)*(1.0f/96.0f);
        sample[2][count]=CT[j].w0-PT[q].w0;
        at[count++]=(uint16_t)j;
    }
    if(count<16u)return 0;
    for(i=0;i<3;i++){
        float v=median_of(sample[i],count);
        if(v>2.0e9f || v<-2.0e9f)return 0;
        mo[i==2?3:i]=(int32_t)floorf(v+0.5f);
    }
    /* (z, not in the tags: as w for now, clip_motion_z finds it) */
    mo[2]=mo[3];
    /* (the camera still: matching as it was, the scene's own motion none) */
    if(!mo[0] && !mo[1] && !mo[3])return 0;
    for(i=0;i<count;i++){
        j=at[i];
        if(static_tag_misfit(&PT[out[j]],&CT[j],mo)>=0.0f)fit++;
    }
    return fit*2u>=count;
}
/* (clip_motion's z: the middle of the fitting pairs' z moves, from 16 of
 * their records at most) */
static void clip_motion_z(const PolyRecord *P,const PolyRecord *C,const RecTag *PT,const RecTag *CT,
                          unsigned n,const int32_t *out,int32_t mo[4])
{
    static float zs[16];
    unsigned j,count=0,step=n/16u+1u;
    for(j=0;j<n && count<16u;j+=step){
        int q=out[j];
        if(q<0 || static_tag_misfit(&PT[q],&CT[j],mo)<0.0f)continue;
        zs[count++]=(float)((int64_t)C[j].clip[0][2]-P[q].clip[0][2]);
    }
    if(count)mo[2]=(int32_t)floorf(median_of(zs,count)+0.5f);
}
/* (static_rematch) What the camera follows: where it was on the screen, a
 * pixel at most (on average, a corner, as match_records has it), and as
 * far from the camera (w) to a half of the camera's own move that way
 * (the move mo); a row of one kind in the perspective, a row where its
 * neighbour was, is nearer or further. */
static int near_still(const PolyRecord *p,const PolyRecord *c,const int32_t mo[4])
{
    unsigned k;
    float d=0.0f;
    int64_t mw=mo[3]<0?-(int64_t)mo[3]:(int64_t)mo[3];
    if(p->count!=c->count || !p->onScreen || !c->onScreen)return 0;
    for(k=0;k<c->count;k++){
        int64_t dw=(int64_t)c->clip[k][3]-p->clip[k][3];
        if(dw<0)dw=-dw;
        if(dw>mw/2+((int64_t)c->clip[k][3]>>STATIC_FIT)+STATIC_SLACK)return 0;
        d+=fabsf(c->px[k]-p->px[k])+fabsf(c->py[k]-p->py[k]);
    }
    return d<MATCH_SURE*(float)c->count;
}
/* With the camera's move (mo): each polygon whose pair isn't where the
 * move puts it, paired with the one of its kind that is (MATCH_WINDOW
 * either side of its pair, or of where the pairs before it were), the
 * nearest; one taken that way is no other's. What the camera follows (the
 * player: where its pair was on the screen) keeps its pair, and what the
 * move doesn't fit (the people moving) the pair it had, unless that one
 * is another's exactly. Each pair's misfit (sStaticErr) decides who has a
 * polygon wanted twice (the same polygon drawn twice over: the one after
 * takes the other). Its own pair's fit, from the tags (two corners);
 * another's, on every corner. */
static float sStaticErr[MAX_RECORDS];
static void static_rematch(const PolyRecord *P,unsigned m,const PolyRecord *C,unsigned n,int32_t *out,const int32_t mo[4])
{
    const RecTag *PT=sTag[sRecBuild^1u],*CT=sTag[sRecBuild];
    unsigned j;
    int offset=0;
    for(j=0;j<m;j++)sStaticOwner[j]=-1;
    for(j=0;j<n;j++){
        int q=out[j],center,lo,hi,k,best=-1,o;
        float bestE=0.0f,e;
        sStaticPair[j]=-1;
        if(!CT[j].onScreen)continue;
        /* (taken: by one before it that fits it no worse) */
#define STATIC_TAKEN(k,e) (sStaticOwner[k]>=0 && sStaticErr[sStaticOwner[k]]<=(e))
        if(q>=0 && (e=static_tag_misfit(&PT[q],&CT[j],mo))>=0.0f && !STATIC_TAKEN(q,e)){best=q;bestE=e;}
        else if(q>=0 && near_still(&P[q],&C[j],mo)){
            /* (what the camera follows: its own pair, no other, and none
             * takes it from it; as it was paired. The player's shadow is
             * 4 quads, and at a ride its quad below fitted the move to the
             * one above it the scene before exactly, the bike's move a
             * scene being the quad's size: it was torn in the in-between
             * frames. The camera lags the player a little: a pixel.) */
            if(!STATIC_TAKEN(q,-1.0f)){best=q;bestE=-1.0f;}
        }else{
            /* (where the move puts its first corner on the screen then: the
             * window's polygons told by their tags alone, most of them) */
            float wq=CT[j].w0-(float)mo[3],fx,fy;
            if(wq<=0.0f)continue;
            fx=(CT[j].px0*CT[j].w0*(1.0f/128.0f)-(float)mo[0])/wq*128.0f;
            fy=(CT[j].py0*CT[j].w0*(1.0f/96.0f)-(float)mo[1])/wq*96.0f;
            center=q>=0?q:(int)j+offset;
            lo=center-MATCH_WINDOW;hi=center+MATCH_WINDOW;
            if(lo<0)lo=0;
            if(hi>(int)m-1)hi=(int)m-1;
            /* (its pair the order's and the same polygon, same_st: only
             * another as much the same takes its place; a map's repeated
             * rows, the same as each other, as before) */
            int same=q>=0 && q==sOrderOut[j] && same_st(&P[q],&C[j]);
            for(k=lo;k<=hi;k++){
                if(k==q || PT[k].sig!=CT[j].sig || !PT[k].onScreen || PT[k].count!=CT[j].count)continue;
                if(fabsf(PT[k].px0-fx)+fabsf(PT[k].py0-fy)>STATIC_NEAR)continue;
                if(same && !same_st(&P[k],&C[j]))continue;
                e=static_misfit(&P[k],&C[j],mo);
                if(e>=0.0f && (best<0 || e<bestE) && !STATIC_TAKEN(k,e)){best=k;bestE=e;}
            }
        }
#undef STATIC_TAKEN
        if(best<0)continue;
        o=sStaticOwner[best];
        if(o>=0)sStaticPair[o]=-1;   /* (it fitted worse: what it had, as below) */
        sStaticOwner[best]=(int32_t)j;
        sStaticPair[j]=best;sStaticErr[j]=bestE;offset=best-(int)j;
    }
    for(j=0;j<n;j++){
        int k=sStaticPair[j],was=out[j];
        if(k>=0)out[j]=k;
        else if(was>=0 && sStaticOwner[was]>=0)out[j]=-1;   /* (another's, exactly) */
    }
}
/* Where the camera's move puts a clip-space vertex halfway: as a pair's
 * halfway is made (make_mid_scene), the other of the pair where the move
 * puts it (sign -1: this scene's, the scene before's less the move; 1: the
 * scene before's, the next one's plus it); the same to the unit as its
 * neighbours paired. */
static int32_t static_halfway(int32_t v,int32_t mo,int sign)
{
    int64_t other=sign>0?(int64_t)v+mo:(int64_t)v-mo;
    return (int32_t)(((int64_t)v+other)/2);
}
/* (the [perf] geometry's work line: the in-between scenes' matching of
 * polygons with the scene before's, NitroPort_Gx3dMidWork) */
static uint64_t sMidMatchTicks;
static int make_mid_scene(NitroGx3dScene *now,NitroGx3dScene *sMid)
{
    const PolyRecord *P=sRec[sRecBuild^1u],*C=sRec[sRecBuild];
    unsigned m=sRecCount[sRecBuild^1u],n=sRecCount[sRecBuild],j,k,used=0;
    unsigned framePolygons=s.framePolygons,frameVertices=s.frameVertices;
    int capture=sShadowCapture;
    if(!sMid || !sMatch || !sRecBeforeValid || !n){
        sMidMatched=0;sMidPolygons=n;sPrevMotionValid=0;
        return 0;
    }
    {
        uint64_t t0=sOps.ticks?sOps.ticks(sOps.context):0;
        sMidMatched=match_records(sTag[sRecBuild^1u],sPos[sRecBuild^1u],P,m,sTag[sRecBuild],sPos[sRecBuild],C,n,sMatch);
        sClipMotionValid=sMidMatched*2u>=n && clip_motion(sTag[sRecBuild^1u],sTag[sRecBuild],n,sMatch,sClipMotion);
        if(sClipMotionValid){
            clip_motion_z(P,C,sTag[sRecBuild^1u],sTag[sRecBuild],n,sMatch,sClipMotion);
            static_rematch(P,m,C,n,sMatch,sClipMotion);
        }
        if(sOps.ticks)__atomic_store_n(&sMidMatchTicks,sMidMatchTicks+(sOps.ticks(sOps.context)-t0),__ATOMIC_RELAXED);
    }
    sMidPolygons=n;
    if(n>=16u && sMidMatched*2u<n){sPrevMotionValid=0;return 0;}   /* (a cut: too little in common) */
    /* (the view's size changed between them: no in-between, its clip
     * spaces aren't the same) */
    if(sLastBgOfsValid && (now->screen_width!=sLastWidth || now->screen_height!=sLastHeight)){sPrevMotionValid=0;return 0;}
    sMid->count=0;sMid->dropped=0;sMid->shadow_count=0;sMid->shadow_triangles=NULL;
    sMid->serial=now->serial;sMid->swap_param=now->swap_param;
    sMid->screen_width=now->screen_width;
    sMid->screen_height=now->screen_height;
    memcpy(sMid->projection,now->projection,sizeof(sMid->projection));
    sMid->stamp=now->stamp;
    sMid->stamp_before=sLastBgOfsValid?sLastStamp:now->stamp;
    sMid->swap_seq=now->swap_seq;
    sMid->swap_seq_before=sLastBgOfsValid?sLastSeq:now->swap_seq;
    sMid->disp3dcnt=now->disp3dcnt;
    memcpy(sMid->regs3d,now->regs3d,sizeof(sMid->regs3d));
    {
        /* (the BGs' scrolls halfway, the shorter way round a 512 map;
         * a jump of more than a quarter of it: the new one) */
        int i;
        for(i=0;i<8;i++){
            int a=sLastBgOfsValid?sLastBgOfs[i]:now->bg_ofs[i],d=((int)now->bg_ofs[i]-a)&0x1FF;
            if(d>=256)d-=512;
            sMid->bg_ofs[i]=(uint16_t)((d>128||d<-128)?now->bg_ofs[i]:((a+d/2)&0x1FF));
        }
    }
    {
        /* (replaying: no shadow triangles, no counts in the [gx3d] lines,
         * the DS's limits counted afresh) */
        __typeof__(sDiag) diag=sDiag;
        const BlendView view=blend_viewport();
        const uint32_t viewport=viewport_key();
        sDest=sMid;sReplaying=1;sShadowCapture=0;
        s.framePolygons=0;s.frameVertices=0;
        for(j=0;j<n;j++){
            int32_t clip[4][4];
            const PolyRecord *c=&C[j];
            int mid=0;
            uint32_t soft=0;
            if(sMatch[j]>=0){
                const PolyRecord *p=&P[sMatch[j]];
                float x0,y0,x1,y1;
                mid=p->count==c->count;
                /* (moved more than a quarter of the screen: not the same
                 * thing, or a jump; where it is now) */
                if(mid && ndc_of(p->clip[0],&x0,&y0) && ndc_of(c->clip[0],&x1,&y1) &&
                   (fabsf(x1-x0)>0.5f || fabsf(y1-y0)>0.5f))mid=0;
                if(mid){
                    for(k=0;k<c->count;k++){
                        int q;
                        for(q=0;q<4;q++)clip[k][q]=(int32_t)(((int64_t)p->clip[k][q]+c->clip[k][q])/2);
                    }
                    used++;
                    soft=soft_of(p,c,now);
                }
            }
            /* (the scene's own triangles of it, and the in-between one's) */
            for(k=0;k<c->ntri && c->tri0+k<now->count;k++)now->triangles[c->tri0+k].soft=soft;
            sReplaySoft=soft;
            if(!mid)memcpy(clip,c->clip,sizeof(clip));
            if(sMatch[j]<0 && c->onScreen && sClipMotionValid){
                /* (with the camera's move: halfway as it puts it, the near
                 * ground further than the far, as the rest around it) */
                for(k=0;k<c->count;k++){
                    unsigned q;
                    for(q=0;q<4;q++)clip[k][q]=static_halfway(c->clip[k][q],sClipMotion[q],-1);
                }
            }else if(sMatch[j]<0 && c->onScreen && sMotionValid && (sMotionX!=0.0f || sMotionY!=0.0f)){
                /* (one with no match: the scene's new ones, mostly, as a
                 * model comes into the view whole: where the scene's
                 * motion puts it halfway, not where it is now, half a
                 * step ahead of the rest: a building's roof coming in at
                 * the top jumped for a frame, 2026-10-21) */
                double hx=-0.5*(double)sMotionX/128.0,hy=-0.5*(double)sMotionY/96.0;
                for(k=0;k<c->count;k++){
                    clip[k][0]+=(int32_t)floor(hx*(double)clip[k][3]+0.5);
                    clip[k][1]+=(int32_t)floor(hy*(double)clip[k][3]+0.5);
                }
            }
            if(mid && c->screenOk && P[sMatch[j]].screenOk &&
               c->viewport==viewport && P[sMatch[j]].viewport==viewport)
                replay_blended(&P[sMatch[j]],c,clip,&view);
            else replay_polygon(c,clip);
            sReplaySoft=0;
        }
        if(sMotionValid && (sMotionX!=0.0f || sMotionY!=0.0f) && sPUsed){
            /* The scene before's that the scene's motion takes out of the
             * view (none of this one's: they've gone): halfway out, not
             * gone half a step early (a strip at the screen's edge showed
             * what's behind for a frame). */
            double fx=(double)sMotionX/128.0,fy=(double)sMotionY/96.0;
            unsigned i;
            memset(sPUsed,0,m);
            for(j=0;j<n;j++)if(sMatch[j]>=0)sPUsed[sMatch[j]]=1;
            for(i=0;i<m;i++){
                const PolyRecord *p=&P[i];
                int32_t clip[4][4],full[4];
                unsigned all=0x3Fu;
                if(sPUsed[i] || !p->onScreen)continue;
                for(k=0;k<p->count;k++){
                    unsigned q;
                    memcpy(full,p->clip[k],sizeof(full));
                    if(sClipMotionValid)for(q=0;q<4;q++)full[q]=(int32_t)((int64_t)full[q]+sClipMotion[q]);
                    else{
                        full[0]+=(int32_t)floor(fx*(double)full[3]+0.5);
                        full[1]+=(int32_t)floor(fy*(double)full[3]+0.5);
                    }
                    all&=outcode(full);
                }
                if(!all)continue;   /* (not leaving the view: gone, as this scene has it) */
                for(k=0;k<p->count;k++){
                    unsigned q;
                    memcpy(clip[k],p->clip[k],sizeof(clip[k]));
                    if(sClipMotionValid)for(q=0;q<4;q++)clip[k][q]=static_halfway(p->clip[k][q],sClipMotion[q],1);
                    else{
                        clip[k][0]+=(int32_t)floor(0.5*fx*(double)clip[k][3]+0.5);
                        clip[k][1]+=(int32_t)floor(0.5*fy*(double)clip[k][3]+0.5);
                    }
                }
                replay_polygon(p,clip);
            }
        }
        sDest=NULL;sReplaying=0;sShadowCapture=capture;
        s.framePolygons=framePolygons;s.frameVertices=frameVertices;
        sDiag=diag;
    }
    sMidMatched=used;
    return 1;
}
/* At a SWAP_BUFFERS, before its scene (the building slot) is published:
 * its in-between scene. With the thread a scene behind (the game has
 * ended the next one already), none: the game leaves out the one after
 * that when the thread is still on this one then (a jump); without the
 * in-between scene (a third of the time on the Cycling Road) it catches
 * up, and the frame between shows the scene twice. Not when every scene
 * is kept (comparing). */
extern int NitroPort_OverlayLoadedNamed(const char *name) __attribute__((weak));   /* (weak: the host tools have no overlays) */
static uint32_t sMidsLeftOut;
static uint64_t sMidTicks;
static void interp_mid(NitroGx3dScene *now)
{
    uint64_t t0;
    /* (a scene behind: the game has ended the next one already. Not just
     * ended late: the thread shares its core with the 2D's drawing, which
     * holds it up a V-blank or two while the HM cut-in or a battle's start
     * plays, and it caught up again; leaving the in-between scenes out
     * then put the field at 30 frames a second, 10-13 a second left out,
     * log 24186035. Nor a V-blank late just after a 2D picture drawn on
     * its core: so left out, 6-11 a second through the HM cut-in's text
     * and start and the place names' signs, the field stuttered, log
     * 6fb7c4a4; before that rule 0-0.5, log 31a6ea6d) */
    if(sInterp && sThreaded && !sOps.keep_every_scene &&
       (int32_t)(__atomic_load_n(&sSwapsQueued,__ATOMIC_RELAXED)-sSwapsDone)>=2){
        sMidOk[sBuilding]=0;
        __atomic_store_n(&sMidsLeftOut,sMidsLeftOut+1u,__ATOMIC_RELAXED);
        return;
    }
    /* (a battle: none. Its camera swings and zooms round one big model
     * of the sky and ground, and the pairing (made for the field's
     * slides) paired its polygons wrong: its ground torn in black
     * stripes, or gone, a second at a time, on the console 2026-11-29.
     * The battle at the game's 30 scenes a second, as on the DS.
     * PORT_INTERP_BATTLE=1: with them) */
    {
        static int battleToo=-1;
        if(battleToo<0){
            const char *v=getenv("PORT_INTERP_BATTLE");
            battleToo=v!=NULL && atoi(v)!=0;
        }
        if(sInterp && !battleToo && NitroPort_OverlayLoadedNamed && NitroPort_OverlayLoadedNamed("ov168")){
            sMidOk[sBuilding]=0;
            return;
        }
    }
    t0=sOps.ticks?sOps.ticks(sOps.context):0;
    sMidOk[sBuilding]=sInterp && make_mid_scene(now,sMids[sBuilding]);
    if(sOps.ticks && sInterp)__atomic_store_n(&sMidTicks,sMidTicks+(sOps.ticks(sOps.context)-t0),__ATOMIC_RELAXED);
}
void NitroPort_Gx3dMidWork(uint64_t *ticks,uint64_t *matchTicks,uint32_t *leftOut)
{
    if(ticks)*ticks=__atomic_load_n(&sMidTicks,__ATOMIC_RELAXED);
    if(matchTicks)*matchTicks=__atomic_load_n(&sMidMatchTicks,__ATOMIC_RELAXED);
    if(leftOut)*leftOut=__atomic_load_n(&sMidsLeftOut,__ATOMIC_RELAXED);
}
/* At a SWAP_BUFFERS, after its scene is published: this scene's records
 * become the scene before's. */
static void interp_swap(void)
{
    int wanted=__atomic_load_n(&sInterpWanted,__ATOMIC_ACQUIRE),i;
    if(wanted && (!sRec[0] || !sPos[1] || !sMids[2])){
        if(!sRec[0])sRec[0]=malloc(MAX_RECORDS*sizeof(PolyRecord));
        if(!sRec[1])sRec[1]=malloc(MAX_RECORDS*sizeof(PolyRecord));
        for(i=0;i<2;i++){
            if(!sTag[i])sTag[i]=malloc(MAX_RECORDS*sizeof(RecTag));
            if(!sPos[i])sPos[i]=malloc(MAX_RECORDS*sizeof(RecPos));
        }
        if(!sMatch)sMatch=malloc(MAX_RECORDS*sizeof(int32_t));
        if(!sPUsed)sPUsed=malloc(MAX_RECORDS);
        for(i=0;i<3;i++)if(!sMids[i])sMids[i]=malloc(sizeof(NitroGx3dScene));
        if(!sRec[0]||!sRec[1]||!sTag[0]||!sTag[1]||!sPos[0]||!sPos[1]||!sMatch||!sMids[0]||!sMids[1]||!sMids[2]){
            static int told;
            if(!told){told=1;NitroPort_Log("[gx3d] no memory for the in-between scenes");}
            __atomic_store_n(&sInterpWanted,0,__ATOMIC_RELEASE);
            wanted=0;
        }
    }
    if(sInterp && wanted)sRecBeforeValid=1;
    else sRecBeforeValid=0;
    if(!sRecBeforeValid)sPrevMotionValid=0;   /* (the motion before: from scenes in a row only) */
    __atomic_store_n(&sInterp,wanted,__ATOMIC_RELEASE);
    sRecBuild^=1u;
    sRecCount[sRecBuild]=0;
}

void NitroPort_Gx3dSetInterpolation(int on)
{
    __atomic_store_n(&sInterpWanted,on!=0,__ATOMIC_RELEASE);
}
int NitroPort_Gx3dInterpolation(void)
{
    return __atomic_load_n(&sInterp,__ATOMIC_ACQUIRE);
}
const NitroGx3dScene *NitroPort_Gx3dMidScene(unsigned *matched,unsigned *polygons)
{
    if(matched)*matched=sMidMatched;
    if(polygons)*polygons=sMidPolygons;
    return sMidOk[sDisplayed]?sMids[sDisplayed]:NULL;
}
const NitroGx3dScene *NitroPort_Gx3dMidOf(const NitroGx3dScene *scene)
{
    int i;
    for(i=0;i<3;i++)if(scene==&sScenes[i])return sMidOk[i]?sMids[i]:NULL;
    return NULL;
}

/* ------------------------------------------------ the second stage (STAGE_B)
 * With a second thread (NitroPort_Gx3dStartStageB), the geometry thread
 * hands each polygon in view, lit and its side decided, to it through a
 * ring of jobs (its vertices stay in VRING), and that thread stages it:
 * the clipping, the screen positions, the culling and the triangles stored
 * in the scene (stage_polygon). A SWAP_BUFFERS, and anything else that
 * reads or clears what the staging makes, waits for it to have done every
 * job (stageb_drain). The scene comes out the same as without it. */
typedef struct PolyJob {
    GeoVertex *p[4];
    PolyCtx pc;
    uint32_t vmark;            /* VRING's head when it was made: slots before vmark - 4 are free after it */
    uint8_t kind, newVertices;
} PolyJob;
#define PJOBS 8192u   /* (more than a title scene's polygons: the second stage may be a scene behind) */
static PolyJob sJobs[PJOBS];
static uint32_t sJobWrite, sJobRead, sVDone;
static uint32_t sSwapJobsDone;   /* (the second stage's swaps finished) */
static uint32_t sJobLimit=PJOBS;   /* (jobs may be written up to here before looking at sJobRead again) */
static int sStageB, sStageBSleeping;
static void (*sStageBWait)(void), (*sStageBWake)(void);
static void stageb_run(const volatile int *running);
/* (pipelined, sStageBPipe) A SWAP_BUFFERS as the second stage finishes it,
 * in its place among the polygons: what the scene takes from the engine
 * and the game as the geometry thread had them (kind 2), or a scene left
 * out (kind 3: skip, its time and SWAP_BUFFERS count). */
typedef struct SwapJob {
    uint32_t param, width, height, stamp, seq, disp3d;
    int32_t projection[16];
    uint8_t regs3d[NITRO_GX3D_REGS_SIZE];
    uint16_t bgOfs[8];
    int skip;
} SwapJob;
#define SWAPJOBS 8u
static SwapJob sSwapJobs[SWAPJOBS];
static int sSwapByStageB;   /* (execute: the SWAP_BUFFERS just handed to the second stage) */
/* Whether SWAP_BUFFERS go through the second stage (no drain at each):
 * with it, and without the in-between scenes or the sun shadows (which
 * read the scene as it's finished). */
static inline int stageb_pipe(void)
{
    return sStageB && sThreaded && !sInterp && !sInterpWanted && !sShadowCapture && !NitroPort_SunShadows();
}
static void stageb_finish_scene(const SwapJob *j);
static void stageb_skip_scene(const SwapJob *j);
static void gpu_stage(unsigned kind,const GeoVertex *const *p,const PolyCtx *pc);
static inline __attribute__((always_inline)) void stage_polygon(unsigned kind,GeoVertex *p0,GeoVertex *p1,GeoVertex *p2,GeoVertex *p3,unsigned newVertices);
/* (the geometry thread) Until the second stage has caught up so far: the
 * jobs before 'job' done. Without a thread of its own (the replay), done
 * here. */
/* Whether the second stage's thread has started (1), or the geometry
 * thread has taken its work over (2) because it hadn't after a second of
 * waiting: in Azahar the thread, on core 3, sometimes never ran, and the
 * game stopped at its first 3D scene (2026-12-06). Only one of the two
 * ever sets it. */
static volatile int sStageBStarted;
static void stageb_wait_for(uint32_t job)
{
    unsigned waits=0;
    while((int32_t)(__atomic_load_n(&sJobRead,__ATOMIC_ACQUIRE)-job)<0){
        if(sStageBWait==NULL){static const int stop=0;stageb_run(&stop);continue;}
        if(__atomic_load_n(&sStageBSleeping,__ATOMIC_ACQUIRE) && sStageBWake)sStageBWake();
        NITRO_WHERE(1,"geometry: waits for stage B");
        if(++waits>=50){
            int expected=0;
            if(__atomic_compare_exchange_n(&sStageBStarted,&expected,2,0,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST)){
                NitroPort_Log("[gx3d] the second stage's thread never started: its work on the geometry thread");
                sStageBWait=NULL;sStageBWake=NULL;
                continue;
            }
        }
        NitroPortPlatform_Sleep(20);
    }
}
static void stageb_drain(void)
{
    if(sStageB)stageb_wait_for(sJobWrite);
}
static void stageb_queue(unsigned kind,GeoVertex *p0,GeoVertex *p1,GeoVertex *p2,GeoVertex *p3,unsigned newVertices)
{
    PolyJob *j;
    if(sJobWrite>=sJobLimit){
        sJobLimit=__atomic_load_n(&sJobRead,__ATOMIC_ACQUIRE)+PJOBS;
        if(sJobWrite>=sJobLimit){stageb_wait_for(sJobWrite-PJOBS+1u);sJobLimit=sJobWrite+1u;}
    }
    j=&sJobs[sJobWrite&(PJOBS-1u)];
    j->p[0]=p0;j->p[1]=p1;j->p[2]=p2;j->p[3]=p3;
    /* (the polygon context, pc_take's, straight into the job) */
    j->pc.attr=s.attr;j->pc.texparam=s.texparam;j->pc.plttbase=s.plttbase;
    j->pc.front=sPolygonFront;
    j->pc.viewport[0]=s.viewport[0];j->pc.viewport[1]=s.viewport[1];
    j->pc.viewport[2]=s.viewport[2];j->pc.viewport[3]=s.viewport[3];
    j->vmark=sVHead;
    j->kind=(uint8_t)kind;j->newVertices=(uint8_t)newVertices;
    __atomic_store_n(&sJobWrite,sJobWrite+1u,__ATOMIC_RELEASE);
    if(__atomic_load_n(&sStageBSleeping,__ATOMIC_ACQUIRE) && sStageBWake)sStageBWake();
}
static uint32_t sSwapJobsMade;
/* (the geometry thread) A SWAP_BUFFERS (or a scene left out, skip) handed
 * to the second stage, its scene's header taken now. */
static void stageb_queue_swap(uint32_t param,int skip)
{
    SwapJob *sj;
    PolyJob *j;
    /* (its record free: the swap SWAPJOBS before it finished) */
    while(sSwapJobsMade-__atomic_load_n(&sSwapJobsDone,__ATOMIC_ACQUIRE)>=SWAPJOBS)
        stageb_wait_for(__atomic_load_n(&sJobRead,__ATOMIC_ACQUIRE)+1u);
    sj=&sSwapJobs[sSwapJobsMade&(SWAPJOBS-1u)];
    sj->param=param;sj->skip=skip;
    sj->width=(uint32_t)(s.wideNum==s.wideDen?256:s.wideDen);
    sj->height=(uint32_t)(s.tallNum==s.tallDen?192:s.tallDen);
    memcpy(sj->projection,s.proj.a,sizeof(sj->projection));
    sj->stamp=sPendingStamp;sj->seq=sPendingSeq;sj->disp3d=sPendingDisp3d;
    memcpy(sj->regs3d,sPendingRegs3d,NITRO_GX3D_REGS_SIZE);
    memcpy(sj->bgOfs,sPendingBgOfs,sizeof(sj->bgOfs));
    if(sJobWrite>=sJobLimit){
        sJobLimit=__atomic_load_n(&sJobRead,__ATOMIC_ACQUIRE)+PJOBS;
        if(sJobWrite>=sJobLimit){stageb_wait_for(sJobWrite-PJOBS+1u);sJobLimit=sJobWrite+1u;}
    }
    j=&sJobs[sJobWrite&(PJOBS-1u)];
    j->kind=(uint8_t)(skip?3:2);
    j->vmark=sSwapJobsMade;   /* (for a swap: its record) */
    sSwapJobsMade++;
    __atomic_store_n(&sJobWrite,sJobWrite+1u,__ATOMIC_RELEASE);
    if(__atomic_load_n(&sStageBSleeping,__ATOMIC_ACQUIRE) && sStageBWake)sStageBWake();
    /* (its work taken over, stageb_wait_for: the scene finished now, as the
     * thread would have) */
    if(__atomic_load_n(&sStageBStarted,__ATOMIC_ACQUIRE)==2)stageb_wait_for(sJobWrite);
}
/* The second stage's loop: every job there is, then (running) sleep until
 * woken, or (not running) return. */
static void stageb_run(const volatile int *running)
{
    for(;;){
        uint32_t r=__atomic_load_n(&sJobRead,__ATOMIC_RELAXED);
        uint32_t w=__atomic_load_n(&sJobWrite,__ATOMIC_ACQUIRE);
        if(r==w){
            if(!*running || sStageBWait==NULL)return;
            __atomic_store_n(&sStageBSleeping,1,__ATOMIC_SEQ_CST);
            NITRO_WHERE(2,"stage B: idle");
            if(__atomic_load_n(&sJobWrite,__ATOMIC_SEQ_CST)==r && *running)sStageBWait();
            NITRO_WHERE(2,"stage B: working");
            __atomic_store_n(&sStageBSleeping,0,__ATOMIC_SEQ_CST);
            continue;
        }
        while(r!=w){
            const PolyJob *j=&sJobs[r&(PJOBS-1u)];
            if(j->kind>=4){
                /* (a polygon of the GPU path: gpu_emit's) */
                gpu_stage(j->kind-4u,(const GeoVertex *const *)j->p,&j->pc);
                __atomic_store_n(&sVDone,j->vmark,__ATOMIC_RELEASE);
                r++;
                __atomic_store_n(&sJobRead,r,__ATOMIC_RELEASE);
                continue;
            }
            if(j->kind>=2){
                const SwapJob *sj=&sSwapJobs[j->vmark&(SWAPJOBS-1u)];
                if(j->kind==2)stageb_finish_scene(sj);
                else stageb_skip_scene(sj);
                __atomic_store_n(&sSwapJobsDone,sSwapJobsDone+1u,__ATOMIC_RELEASE);
                r++;
                __atomic_store_n(&sJobRead,r,__ATOMIC_RELEASE);
                continue;
            }
            sPc=j->pc;
            stage_polygon(j->kind,j->p[0],j->p[1],j->p[2],j->p[3],j->newVertices);
            __atomic_store_n(&sVDone,j->vmark,__ATOMIC_RELEASE);
            r++;
            __atomic_store_n(&sJobRead,r,__ATOMIC_RELEASE);
        }
    }
}
void NitroPort_Gx3dStageBMain(const volatile int *running)
{
    int expected=0;
    /* (too late: the geometry thread has its work) */
    if(!__atomic_compare_exchange_n(&sStageBStarted,&expected,1,0,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST))return;
    stageb_run(running);
}
void NitroPort_Gx3dStartStageB(void (*wait)(void),void (*wake)(void))
{
    sStageBWait=wait;sStageBWake=wake;
    sStageB=1;
}
/* The next vertex's slot in the ring (VRING): with the second stage, one
 * no job it hasn't done yet can use (a job's vertices are the last four
 * made before it). */
static uint32_t sVLimit=VRING-8u;   /* (the head may go up to here before looking at sVDone again) */
static inline GeoVertex *vring_next(void)
{
    if(__builtin_expect(sVHead>=sVLimit,0) && sStageB){
        for(;;){
            sVLimit=__atomic_load_n(&sVDone,__ATOMIC_ACQUIRE)+VRING-8u;
            if(sVHead<sVLimit || __atomic_load_n(&sJobRead,__ATOMIC_ACQUIRE)==sJobWrite)break;
            stageb_wait_for(__atomic_load_n(&sJobRead,__ATOMIC_ACQUIRE)+1u);
        }
        if(__atomic_load_n(&sJobRead,__ATOMIC_ACQUIRE)==sJobWrite)sVLimit=sVHead+VRING-8u;   /* (all done: only the last four in use) */
    }
    return &sVring[sVHead++&(VRING-1u)];
}
/* A polygon's staging, as the polygon context says (sPc): kind 0 a
 * triangle p0 p1 p2; kind 1 a quad, staged as p0 p1 p2 and p0 p2 p3 and
 * recorded as p0 p1 p2 p3; newVertices what it adds to the DS's vertex
 * RAM (end_polygon). */
static inline __attribute__((always_inline)) void stage_polygon(unsigned kind,GeoVertex *p0,GeoVertex *p1,GeoVertex *p2,GeoVertex *p3,unsigned newVertices)
{
    begin_polygon();
    stage_triangle(p0,p1,p2);
    if(kind)stage_triangle(p0,p2,p3);
    end_polygon(newVertices);
    if(sInterp)record_polygon(p0,p1,p2,kind?p3:NULL);
}
/* A polygon in view, its side decided (sPolygonFront): its vertices lit as
 * the staging would light them (each triangle's, unless all three are
 * outside one plane: stage_triangle's), with the lights as they are now,
 * then staged. */
static inline __attribute__((always_inline)) void emit_polygon(unsigned kind,GeoVertex *p0,GeoVertex *p1,GeoVertex *p2,GeoVertex *p3,unsigned newVertices)
{
    /* (most polygons' vertices are lit already: one test for that) */
    if(!(p0->lit&p1->lit&p2->lit&(kind?p3->lit:1u))){
        if(!(p0->outside&p1->outside&p2->outside)){light_vertex(p0);light_vertex(p1);light_vertex(p2);}
        if(kind && !(p0->outside&p2->outside&p3->outside)){light_vertex(p0);light_vertex(p2);light_vertex(p3);}
    }
    if(sStageB && !sShadowCapture && !sReplaying){
        stageb_queue(kind,p0,p1,p2,p3,newVertices);
        return;
    }
    pc_take();
    stage_polygon(kind,p0,p1,p2,p3,newVertices);
}

/* ------------------------------------------- the GPU path (an Old 3DS)
 * docs/gpu-vertex-plan.md. A run is the vertices one clip matrix, one
 * polygon state (POLYGON_ATTR, the texture, its palette) and one viewport
 * see. In a long run of plain opaque polygons (gpu_eligible; long: every
 * run of its state was 17 vertices or more in the scene before, sGpuHist,
 * so the billboards, PIXEL PERFECT's sprites, runs of 4, stay as they
 * are), a polygon in view and facing a side drawn, with all its vertices
 * in front of the camera and between the near and far planes, isn't
 * staged: its vertices (their clip coordinates, as the CPU path makes
 * them) and its triangles go to the scene's GPU draws (gpu_stage, on the
 * second stage when there's one: kinds 4 and 5), each vertex once, and the
 * 3D's thread gives each the screen position and depth the CPU path's
 * would have (port_gx3d_vertex.c: the same functions), without the
 * clipping, the edges moved out, the staging and the drawing order. The
 * others (crossing the near or far plane) go the CPU path's way. */
volatile int NitroPort_Gx3dGpuVertices;
/* The polygons crossing the view's sides on the GPU path too, the PICA's
 * clipping theirs: no flicker or seam at the screen's edges on the console
 * (2026-12-11; the flicker first blamed on it was the fragment state's
 * cache). PORT_GPU_SIDES=0, debug builds: inside the view only. */
int NitroPort_Gx3dGpuSides=1;
/* The GPU path in W-buffered scenes too (a Pokemon Center's: all its 3D on
 * the CPU path, ~11 ms a scene of the 3D's thread on an Old 3DS's core 0,
 * 2026-12-30): each vertex's depth its own W's, as the CPU path's
 * triangles' at their corners (NitroPort_Gx3dGpuPathVerticesRange).
 * PORT_GPU_WBUFFER=0 (debug builds): left out of them, as before. */
int NitroPort_Gx3dGpuWBuffer=1;
static int sGpuRun, sGpuRunOpen, sGpuLastWBuffer, sGpuStoreState;
/* (the scene before W-buffered: the polygons crossing the view's sides
 * left to the CPU path in this one. On the GPU path, a battle's background
 * had a dotted black seam from the screen's left edge in one eye, the
 * PICA's clipping and the CPU's not meeting along a shared edge,
 * 2026-12-31) */
static int sGpuSidesW;
static uint32_t sGpuKeyAttr, sGpuKeyTex, sGpuKeyPltt, sGpuKeySerial;
static unsigned sGpuRunFrom;   /* (sDiag.vertices where the run began: its length) */
#define GPU_HIST 256u
#define GPU_RUN_MIN 17u
typedef struct GpuHist { uint32_t attr, tex, pltt; uint16_t last, cur; uint8_t used, gpu; } GpuHist;
/* (the replay's: runs whose state was on the other path the time before) */
uint32_t NitroPort_Gx3dGpuFlips;
static GpuHist sGpuHist[GPU_HIST];
/* (the [gx3d] line: runs and vertices on the GPU path and on the CPU's) */
uint32_t NitroPort_Gx3dGpuStats[4];

static NitroGx3dGpuSrc *sGpuStoreVerts;
static uint16_t *sGpuStoreIndices;
static NitroGx3dGpuDraw *sGpuStoreDraws;
/* (the three scenes' arrays, made the first time it's needed; 0 when
 * there's no memory: the GPU path stays off) */
static void gpu_store_attach(void)
{
    unsigned i;
    if(sGpuStoreState<=0)return;
    for(i=0;i<3;i++){
        sScenes[i].gpu_verts=sGpuStoreVerts+i*NITRO_GX3D_GPU_VERTS;
        sScenes[i].gpu_indices=sGpuStoreIndices+i*NITRO_GX3D_GPU_INDICES;
        sScenes[i].gpu_draws=sGpuStoreDraws+i*NITRO_GX3D_GPU_DRAWS;
    }
}
static int gpu_store(void)
{
    if(sGpuStoreState)return sGpuStoreState>0;
    sGpuStoreVerts=malloc(3u*NITRO_GX3D_GPU_VERTS*sizeof(*sGpuStoreVerts));
    sGpuStoreIndices=malloc(3u*NITRO_GX3D_GPU_INDICES*sizeof(*sGpuStoreIndices));
    sGpuStoreDraws=malloc(3u*NITRO_GX3D_GPU_DRAWS*sizeof(*sGpuStoreDraws));
    if(!sGpuStoreVerts || !sGpuStoreIndices || !sGpuStoreDraws){
        free(sGpuStoreVerts);free(sGpuStoreIndices);free(sGpuStoreDraws);
        sGpuStoreVerts=NULL;sGpuStoreIndices=NULL;sGpuStoreDraws=NULL;
        sGpuStoreState=-1;
        NitroPort_Log("[gx3d] no memory for the GPU's own vertices: the CPU transforms them all");
        return 0;
    }
    sGpuStoreState=1;
    gpu_store_attach();
    NitroPort_Log("[gx3d] the GPU transforms the long runs of plain opaque polygons (the field's map)");
    return 1;
}
static inline void gpu_reset_scene(NitroGx3dScene *scene)
{
    scene->gpu_vcount=0;scene->gpu_icount=0;scene->gpu_dcount=0;scene->gpu_lost=0;
}
static int gpu_eligible(void)
{
    uint32_t a=s.attr,t=s.texparam;
    unsigned alpha=(a>>16)&31u,mode=(a>>4)&3u,fmt=(t>>26)&7u,texgen=(t>>30)&3u;
    if(!NitroPort_Gx3dGpuVertices || sGpuLastWBuffer || sShadowCapture || sInterp || sInterpWanted || sReplaying)
        return 0;
    if(alpha!=31u || fmt==1u || fmt==6u)return 0;   /* (translucent: the DS sorts those) */
    return mode<=1u && texgen<=1u;
}
static GpuHist *gpu_hist(uint32_t attr,uint32_t tex,uint32_t pltt,int make)
{
    unsigned h=(attr*2654435761u^tex*40503u^pltt*9973u)>>24,k;
    for(k=0;k<4;k++){
        GpuHist *e=&sGpuHist[(h+k)&(GPU_HIST-1u)];
        if(e->used && e->attr==attr && e->tex==tex && e->pltt==pltt)return e;
    }
    if(!make)return NULL;
    for(k=0;k<4;k++){
        GpuHist *e=&sGpuHist[(h+k)&(GPU_HIST-1u)];
        if(!e->used || e->last==0xFFFFu){
            e->used=1;e->attr=attr;e->tex=tex;e->pltt=pltt;e->last=0xFFFFu;e->cur=0xFFFFu;
            return e;
        }
    }
    return NULL;
}
/* (the geometry thread, at each SWAP_BUFFERS it works out) */
static void gpu_scene_end(uint32_t swapParam)
{
    unsigned k;
    if(sGpuRunOpen){
        GpuHist *e=gpu_hist(sGpuKeyAttr,sGpuKeyTex,sGpuKeyPltt,1);
        unsigned len=sDiag.vertices-sGpuRunFrom;
        if(e && len<e->cur)e->cur=(uint16_t)(len<0xFFFEu?len:0xFFFEu);
    }
    for(k=0;k<GPU_HIST;k++){
        sGpuHist[k].last=sGpuHist[k].cur;
        sGpuHist[k].cur=0xFFFFu;
    }
    sGpuRunOpen=0;sGpuRun=0;
    /* (a W-buffered scene: with NitroPort_Gx3dGpuWBuffer off, the CPU path's
     * exact depths, port_gx3d_pica.c, and the next scene all on the CPU
     * path) */
    sGpuLastWBuffer=!NitroPort_Gx3dGpuWBuffer && (swapParam&2u)!=0;
    sGpuSidesW=(swapParam&2u)!=0;
}
/* (the vertex's run changed, or none was open: the one before noted for
 * the history, the new one on the GPU path or not) */
static __attribute__((noinline)) void gpu_run_change(void)
{
    if(sGpuRunOpen){
        GpuHist *e=gpu_hist(sGpuKeyAttr,sGpuKeyTex,sGpuKeyPltt,1);
        unsigned len=sDiag.vertices-sGpuRunFrom;
        if(e && len<e->cur)e->cur=(uint16_t)(len<0xFFFEu?len:0xFFFEu);
    }
    /* (the matrix made now, on either path: its change the run's own) */
    ensure_clip(&s);
    sGpuRunOpen=1;
    sGpuKeyAttr=s.attr;sGpuKeyTex=s.texparam;sGpuKeyPltt=s.plttbase;sGpuKeySerial=s.runSerial;
    sGpuRunFrom=sDiag.vertices;
    sGpuRun=0;
    if(gpu_eligible()){
        GpuHist *e=gpu_hist(s.attr,s.texparam,s.plttbase,0);
        if(e && e->last!=0xFFFFu && e->last>=GPU_RUN_MIN && gpu_store())sGpuRun=1;
        if(e){
            if(e->gpu!=(uint8_t)(sGpuRun+1) && e->gpu)NitroPort_Gx3dGpuFlips++;
            e->gpu=(uint8_t)(sGpuRun+1);
        }
    }
    NitroPort_Gx3dGpuStats[sGpuRun?0:1]++;
}
/* (each vertex, while it's on: the same run, or a new one) */
static inline __attribute__((always_inline)) void gpu_run_check(void)
{
    if(__builtin_expect(!sGpuRunOpen || s.clipDirty || s.runSerial!=sGpuKeySerial,0))gpu_run_change();
}

/* (the scene's side: the second stage, or the geometry thread without
 * one) Each vertex's place in the scene's GPU vertices, by its slot in
 * the ring: a strip's vertices once each in a draw. */
static uint32_t sGpuTag=1, sGpuMapTag[VRING];
static uint16_t sGpuMap[VRING];
static int gpu_vertex_index(NitroGx3dScene *scene,NitroGx3dGpuDraw *d,const GeoVertex *p)
{
    NitroGx3dGpuSrc *v;
    uint32_t slot=(uint32_t)(p-sVring);
    int share=p>=sVring && slot<VRING;
    if(share && sGpuMapTag[slot]==sGpuTag)return sGpuMap[slot];
    if(scene->gpu_vcount>=NITRO_GX3D_GPU_VERTS)return -1;
    v=&scene->gpu_verts[scene->gpu_vcount];
    v->clip[0]=p->clip[0];v->clip[1]=p->clip[1];v->clip[2]=p->clip[2];v->clip[3]=p->clip[3];
    v->color=p->color;
    v->s=p->s;v->t=p->t;
    d->vcount++;
    NitroPort_Gx3dGpuStats[2]++;
    if(share){sGpuMapTag[slot]=sGpuTag;sGpuMap[slot]=(uint16_t)scene->gpu_vcount;}
    return (int)scene->gpu_vcount++;
}
/* A polygon of the GPU path into its scene: kind 0 a triangle p0 p1 p2,
 * 1 a quad (p0 p1 p2 and p0 p2 p3, as stage_polygon stages it). */
static void gpu_stage(unsigned kind,const GeoVertex *const *p,const PolyCtx *pc)
{
    NitroGx3dScene *scene=dest_scene();
    NitroGx3dGpuDraw *d;
    int i[4],k,nv=kind?4:3;
    if(!scene->gpu_draws)return;
    d=scene->gpu_dcount?&scene->gpu_draws[scene->gpu_dcount-1]:NULL;
    if(!d || d->polygon_attr!=pc->attr || d->texture_param!=pc->texparam || d->palette_base!=pc->plttbase ||
       d->viewport[0]!=pc->viewport[0] || d->viewport[1]!=pc->viewport[1] || d->viewport[2]!=pc->viewport[2] ||
       d->viewport[3]!=pc->viewport[3]){
        if(scene->gpu_dcount>=NITRO_GX3D_GPU_DRAWS){scene->gpu_lost++;return;}
        d=&scene->gpu_draws[scene->gpu_dcount++];
        memcpy(d->viewport,pc->viewport,sizeof(d->viewport));
        d->polygon_attr=pc->attr;d->texture_param=pc->texparam;d->palette_base=pc->plttbase;
        d->vfirst=scene->gpu_vcount;d->vcount=0;
        d->ifirst=scene->gpu_icount;d->icount=0;
        sGpuTag++;
    }
    if(scene->gpu_icount+(kind?6u:3u)>NITRO_GX3D_GPU_INDICES){scene->gpu_lost++;return;}
    for(k=0;k<nv;k++){
        i[k]=gpu_vertex_index(scene,d,p[k]);
        if(i[k]<0){scene->gpu_lost++;return;}
    }
    {
        uint16_t *o=&scene->gpu_indices[scene->gpu_icount];
        o[0]=(uint16_t)i[0];o[1]=(uint16_t)i[1];o[2]=(uint16_t)i[2];
        if(kind){o[3]=(uint16_t)i[0];o[4]=(uint16_t)i[2];o[5]=(uint16_t)i[3];}
        scene->gpu_icount+=kind?6u:3u;
        d->icount+=kind?6u:3u;
    }
}
/* (the geometry thread) A polygon of the GPU path, in view and facing a
 * side drawn (the CPU path's tests, made already): lit as the CPU path's
 * would be, then to the scene, through the second stage when there's one.
 * Its clipping, screen position, staging and the GPU build's vertices are
 * the GPU's. */
static void gpu_emit(unsigned kind,GeoVertex *p0,GeoVertex *p1,GeoVertex *p2,GeoVertex *p3)
{
    uint32_t attr=s.attr|s.stereoFlat;
    /* (each vertex: the GPU draws a quad whole. One of a quad across the
     * view's side whose first triangle was all outside it was left unlit,
     * its colour the one before, 2026-12-31) */
    if(!(p0->lit&p1->lit&p2->lit&(kind?p3->lit:1u))){
        light_vertex(p0);light_vertex(p1);light_vertex(p2);
        if(kind)light_vertex(p3);
    }
    if(sStageB){
        PolyJob *j;
        if(sJobWrite>=sJobLimit){
            sJobLimit=__atomic_load_n(&sJobRead,__ATOMIC_ACQUIRE)+PJOBS;
            if(sJobWrite>=sJobLimit){stageb_wait_for(sJobWrite-PJOBS+1u);sJobLimit=sJobWrite+1u;}
        }
        j=&sJobs[sJobWrite&(PJOBS-1u)];
        j->p[0]=p0;j->p[1]=p1;j->p[2]=p2;j->p[3]=p3;
        j->pc.attr=attr;j->pc.texparam=s.texparam;j->pc.plttbase=s.plttbase;
        j->pc.front=sPolygonFront;
        j->pc.viewport[0]=s.viewport[0];j->pc.viewport[1]=s.viewport[1];
        j->pc.viewport[2]=s.viewport[2];j->pc.viewport[3]=s.viewport[3];
        j->vmark=sVHead;
        j->kind=(uint8_t)(4u+kind);j->newVertices=0;
        __atomic_store_n(&sJobWrite,sJobWrite+1u,__ATOMIC_RELEASE);
        if(__atomic_load_n(&sStageBSleeping,__ATOMIC_ACQUIRE) && sStageBWake)sStageBWake();
        return;
    }
    {
        const GeoVertex *p[4]={p0,p1,p2,p3};
        PolyCtx pc;
        pc.attr=attr;pc.texparam=s.texparam;pc.plttbase=s.plttbase;pc.front=sPolygonFront;
        pc.viewport[0]=s.viewport[0];pc.viewport[1]=s.viewport[1];pc.viewport[2]=s.viewport[2];pc.viewport[3]=s.viewport[3];
        gpu_stage(kind,p,&pc);
    }
}
/* (submit_vertex) Whether the polygon is culled: the side it shows not
 * drawn (add_screen_triangle's test, for the GPU path's polygons). */
static inline int gpu_culled(void)
{
    unsigned mask=(s.attr>>6)&3u;
    int front=sPolygonFront^cull_flip();
    return !mask || !(mask&(front?2u:1u));
}
/* (submit_vertex) A polygon in view: the GPU path's, or the CPU path's. */
static inline __attribute__((always_inline)) void emit_any(unsigned kind,GeoVertex *p0,GeoVertex *p1,GeoVertex *p2,GeoVertex *p3,unsigned newVertices)
{
    /* (the GPU path's: all of it inside the view. Not one that crosses its
     * sides either: the PICA's clipping there interpolates the depth
     * otherwise than the triangle's own (build_triangle's screen clamp),
     * and such polygons flickered against those behind them at the
     * screen's left edge, 2026-12-11) */
    if(sGpuRun && !((p0->outside|p1->outside|p2->outside|(kind?p3->outside:0u))&(NitroPort_Gx3dGpuSides && !sGpuSidesW?0x30u:0x3Fu)) &&
       p0->clip[3]>0 && p1->clip[3]>0 && p2->clip[3]>0 && (!kind || p3->clip[3]>0)){
        if(!gpu_culled())gpu_emit(kind,p0,p1,p2,p3);
        else sDiag.polygons++;
        return;
    }
    emit_polygon(kind,p0,p1,p2,p3,newVertices);
}

static void submit_vertex(void)
{
    GeoVertex *vp;
    int32_t src[4];
    int n=s.nverts,slot;
    if(!s.inBegin)return;
    /* Built where it's kept (no copying): a triangle strip's third and
     * later vertices go where the one before the last two was. */
    slot=(s.primitive==2 && n>=2)?3-s.stripOld-s.stripNew:s.primitive==3?((s.quadBase+n)&3):n;
    /* (an Old 3DS: the run on the GPU path, or not) */
    if(__builtin_expect(NitroPort_Gx3dGpuVertices!=0 || sGpuRun,0))gpu_run_check();
    /* (the ring only with the second stage: else the four places, as the
     * polygon being built never needs more) */
    vp=sVtx[slot]=sStageB?vring_next():&s.vertices[slot];
    src[0]=s.coord[0];src[1]=s.coord[1];src[2]=s.coord[2];src[3]=4096;
#ifdef GX3D_CENSUS
    {
        /* (the replay's census, gx3d_replay.c: what the GPU's own vertex
         * transform could take; never in the 3DS program) */
        extern void Gx3dCensusVertex(int matrixChanged,uint32_t attr,uint32_t texparam,uint32_t plttbase,int normal);
        Gx3dCensusVertex(s.clipDirty,s.attr,s.texparam,s.plttbase,(s.attr&15u)!=0);
    }
#endif
    ensure_clip(&s);
    {
        /* transform() of the point (w = 1.0) through the clip matrix,
         * its row 3 shifted already (ensure_clip). */
        /* (written out: the loop cost twice the instructions) */
        /* (worked out into locals, then stored: vp points into the ring,
         * and a store through it would make the compiler read the matrix
         * and the state again after each) */
        const int32_t *m=s.xf.a;
        int32_t x=src[0],y=src[1],z=src[2],c[4];
        c[0]=saturation(((int64_t)x*m[0]+(int64_t)y*m[4]+(int64_t)z*m[8]+s.xfTrans[0])>>12);
        c[1]=saturation(((int64_t)x*m[1]+(int64_t)y*m[5]+(int64_t)z*m[9]+s.xfTrans[1])>>12);
        c[2]=saturation(((int64_t)x*m[2]+(int64_t)y*m[6]+(int64_t)z*m[10]+s.xfTrans[2])>>12);
        c[3]=saturation(((int64_t)x*m[3]+(int64_t)y*m[7]+(int64_t)z*m[11]+s.xfTrans[3])>>12);
        {
            unsigned out=outcode(c);
            uint32_t sv=(uint32_t)s.resolvedTexcoord[0],tv=(uint32_t)s.resolvedTexcoord[1];
            uint16_t rgb=s.rgb;
            uint8_t lit=(uint8_t)!s.rgbPending;
            uint32_t normal=s.normalValue;
            if(((s.texparam>>30)&3u)==3u){
                transform_texcoords(src,3,s.resolvedTexcoord);
                sv=(uint32_t)s.resolvedTexcoord[0];tv=(uint32_t)s.resolvedTexcoord[1];
            }
            vp->clip[0]=c[0];vp->clip[1]=c[1];vp->clip[2]=c[2];vp->clip[3]=c[3];
            vp->outside=(uint8_t)out;
            vp->hasScreen=0;
            vp->s=(int32_t)sv;vp->t=(int32_t)tv;vp->color=rgb;
            vp->lit=lit;vp->normal=normal;
        }
    }
    sDiag.vertices++;
#ifdef GX3D_GROUPCENSUS
    { extern unsigned long long NitroPort_GcAll; NitroPort_GcAll++; }
#endif
    if(vp->clip[3]<=0)sDiag.behind++;
    if(__builtin_expect(sTraceLeft>0,0)){
        NitroPort_Log("[gxtr] vtx src (%d,%d,%d) clip (%d,%d,%d,%d) pos %ld %ld / %ld %ld left %d",
                      s.coord[0],s.coord[1],s.coord[2],
                      vp->clip[0],vp->clip[1],vp->clip[2],vp->clip[3],
                      (long)s.pos.a[0],(long)s.pos.a[5],(long)s.pos.a[10],(long)s.pos.a[15],
                      sTraceLeft);
        sTraceLeft--;
    }
    if(s.primitive==0){
        n++;
        if(n==3){
            if(!polygon_hidden(sVtx[0]->outside|sVtx[1]->outside|sVtx[2]->outside,
                               sVtx[0]->outside&sVtx[1]->outside&sVtx[2]->outside)){
                sPolygonFront=polygon_front(sVtx[0],sVtx[1],sVtx[2]);
                emit_any(0,sVtx[0],sVtx[1],sVtx[2],NULL,3);
            }else sDiag.polygons++;
            n=0;
        }
    }else if(s.primitive==1){
        n++;
        if(n==4){
            if(!polygon_hidden(sVtx[0]->outside|sVtx[1]->outside|sVtx[2]->outside|sVtx[3]->outside,
                               sVtx[0]->outside&sVtx[1]->outside&sVtx[2]->outside&sVtx[3]->outside)){
                sPolygonFront=polygon_front(sVtx[0],sVtx[1],sVtx[2]);
                emit_any(1,sVtx[0],sVtx[1],sVtx[2],sVtx[3],4);
            }else sDiag.polygons++;
            n=0;
        }
    }else if(s.primitive==2){
        /* Triangle strip: vertices[stripOld] the older of the last two,
         * [stripNew] the newer. GBATEK: v0 v1 v2, v2 v1 v3, v2 v3 v4,
         * v4 v3 v5, ...: every other triangle has its first two vertices
         * the other way round. */
        if(n<2){
            n++;
            s.stripOld=0;s.stripNew=1;
        }else{
            /* The two before stay where they are; the new one goes in the
             * third place, and becomes the newer. */
            GeoVertex *older=sVtx[s.stripOld],*newer=sVtx[s.stripNew];
            GeoVertex *first=(n&1)?newer:older;
            GeoVertex *second=(n&1)?older:newer;
            if(!polygon_hidden(first->outside|second->outside|vp->outside,
                               first->outside&second->outside&vp->outside)){
                sPolygonFront=polygon_front(first,second,vp);
                emit_any(0,first,second,vp,NULL,n==2?3:1);
            }else sDiag.polygons++;
            s.stripOld=s.stripNew;s.stripNew=slot;n++;
        }
    }else{
        n++;
        if(n==4){
            /* (the strip's four in their places from quadBase, two of them
             * the quad before's: v2 and v3 become the next quad's v0 and
             * v1 by moving quadBase on) */
            GeoVertex *v0=sVtx[s.quadBase],*v1=sVtx[(s.quadBase+1)&3];
            GeoVertex *v2=sVtx[(s.quadBase+2)&3],*v3=sVtx[(s.quadBase+3)&3];
            if(!polygon_hidden(v0->outside|v1->outside|v2->outside|v3->outside,
                               v0->outside&v1->outside&v2->outside&v3->outside)){
                sPolygonFront=polygon_front(v0,v1,v3);
                /* (staged as v0 v1 v3, then v0 v3 v2) The first quad of a
                 * strip brings 4 vertices, later ones 2. */
                emit_any(1,v0,v1,v3,v2,s.stripStarted?2:4);
            }else sDiag.polygons++;
            s.stripStarted=1;
            s.quadBase=(s.quadBase+2)&3;n=2;
        }
    }
    s.nverts=n;
}
/* How many parameter words each command takes. */
static const uint8_t sParamCount[256]={
    [0x10]=1,[0x12]=1,[0x13]=1,[0x14]=1,
    [0x16]=16,[0x17]=12,[0x18]=16,[0x19]=12,[0x1a]=9,[0x1b]=3,[0x1c]=3,
    [0x20]=1,[0x21]=1,[0x22]=1,[0x23]=2,[0x24]=1,[0x25]=1,[0x26]=1,
    [0x27]=1,[0x28]=1,[0x29]=1,[0x2a]=1,[0x2b]=1,
    [0x30]=1,[0x31]=1,[0x32]=1,[0x33]=1,[0x34]=32,
    [0x40]=1,[0x50]=1,[0x60]=1,[0x70]=3,[0x71]=2,[0x72]=1,
};
static int param_count(unsigned op)
{
    return sParamCount[op&255u];
}
/* Matrix commands (0x10-0x1c) on an engine's matrices: the engine's own
 * (s) or the game thread's shadow of them (sShadow). */
/* (the clip matrix cache, GeoState.clipCache) What a matrix command does to
 * where the position matrix came from, and to the stack slots' and the
 * view's generations; before the command (the levels as they were). */
static void note_matrix_source(GeoState *g,unsigned op,const uint32_t *p)
{
    if(op==0x10)return;
    if(g->mode==0){g->viewEpoch++;return;}   /* (the projection) */
    if(g->mode==3)return;                     /* (the texture matrix) */
    switch(op){
    case 0x11:   /* PUSH: the slot at the level written */
        g->slotGen[g->pvLevel&31]++;   /* (slot pointer & 31: matrix_stack) */
        return;
    case 0x12:{  /* POP: the position from the slot it goes back to */
        int index=(g->pvLevel-signbits(p[0],6))&0x3F;
        g->posSlot=index&31;g->posGen=g->slotGen[index&31];g->posScaled=0;
        return;
    }
    case 0x13:   /* STORE: the slot written */
        g->slotGen[p[0]&31u]++;
        return;
    case 0x14:   /* RESTORE: the position from the slot */
        g->posSlot=(int)(p[0]&31u);g->posGen=g->slotGen[p[0]&31u];g->posScaled=0;
        return;
    case 0x1b:   /* SCALE: one, after a restore, is still known */
        if(g->posSlot>=0 && !g->posScaled){
            g->posScaled=1;
            g->posScale[0]=(int32_t)p[0];g->posScale[1]=(int32_t)p[1];g->posScale[2]=(int32_t)p[2];
        }else{
            g->posSlot=-1;
        }
        return;
    default:     /* anything else made it something else */
        g->posSlot=-1;
        return;
    }
}
static void matrix_command(GeoState *g,unsigned op,const uint32_t *p)
{
    Matrix m;
    note_matrix_source(g,op,p);
    switch(op){
    case 0x10:g->mode=p[0]&3;return;
    case 0x11:case 0x12:case 0x13:case 0x14:
        matrix_stack(g,op,op==0x11?0:(int32_t)p[0]);break;
    case 0x15:identity(&m);set_matrix(g,&m,0);break;
    case 0x16:case 0x17:m=read_matrix(op,p);set_matrix(g,&m,0);break;
    case 0x18:case 0x19:case 0x1a:m=read_matrix(op,p);mul_matrix(g,&m,0);break;
    /* Scale (never the vector matrix) and translation: only the rows they
     * change worked out. */
    case 0x1b:scale_rows(selected(g),p);break;
    case 0x1c:translate_rows(selected(g),p);
        if(g->mode==2)translate_rows(&g->vec,p);
        break;
    default:return;
    }
    /* The clip matrix is worked out again when a vertex, a test or the SDK
     * (NitroPort_Gx3dSyncResults) next needs it: models change matrices
     * several times between vertices. */
    g->clipDirty=1;
}
/* GXSTAT from an engine's state: the box test result, the stack levels
 * and overflow. */
static void refresh_status(const GeoState *g)
{
    uint32_t status=io32(0x600);
    status &= ~((3u<<0)|(31u<<8)|(1u<<13)|(1u<<14)|(1u<<15)|
                (511u<<16)|(1u<<25)|(1u<<26)|(1u<<27));
    status |= ((uint32_t)g->boxVisible<<1) |
              ((uint32_t)(g->pvLevel&31)<<8) |
              ((uint32_t)(g->pjLevel&1)<<13)|
              ((uint32_t)(g->stackError!=0)<<15)|
              (1u<<25)|(1u<<26);
    put32(0x600,status);
}
/* BOX_TEST, POS_TEST and VEC_TEST (0x70-0x72): results in the registers. */
static NitroGx3dRecorder sRecorder;
static void test_command(GeoState *g,unsigned op,const uint32_t *p)
{
    int i;
    switch(op){
    case 0x70: {
        /* 6 packed 4.12 coordinates: XYZ and size XYZ. A box is invisible
         * only when all eight corners are outside the same clip plane.
         * This is conservative for frustum edges, as the DS box test is. */
        int32_t origin[3], size[3], clip[4];
        unsigned mask, all=0x3fu;
        origin[0]=signbits(p[0],16);
        origin[1]=signbits(p[0]>>16,16);
        origin[2]=signbits(p[1],16);
        size[0]=signbits(p[1]>>16,16);
        size[1]=signbits(p[2],16);
        size[2]=signbits(p[2]>>16,16);
        ensure_clip(g);
        {
            /* A corner's sum before the shift is the origin's plus the
             * edges' it adds (exact, in 64 bits): 8 corners for the cost
             * of 4 transforms. */
            int64_t base[4],edge[3][4];
            int j;
            for(j=0;j<4;j++){
                base[j]=(int64_t)origin[0]*g->xf.a[j]+(int64_t)origin[1]*g->xf.a[4+j]+
                        (int64_t)origin[2]*g->xf.a[8+j]+g->xfTrans[j];
                for(i=0;i<3;i++)edge[i][j]=(int64_t)size[i]*g->xf.a[i*4+j];
            }
            for(mask=0;mask<8;mask++){
                for(j=0;j<4;j++){
                    int64_t v=base[j];
                    for(i=0;i<3;i++)if((mask>>i)&1)v+=edge[i][j];
                    clip[j]=saturation(v>>12);
                }
                all&=outcode(clip);
            }
        }
        if(all && !(all&0x30u) && NitroPort_SunShadows()){
            /* Outside only the view's sides: in reach of the shadows? The
             * box's corners against x and y of BOX_GUARD w instead. */
            int64_t base[4],edge[3][4];
            int j;
            unsigned wide=0x0Fu;
            for(j=0;j<4;j++){
                base[j]=(int64_t)origin[0]*g->xf.a[j]+(int64_t)origin[1]*g->xf.a[4+j]+
                        (int64_t)origin[2]*g->xf.a[8+j]+g->xfTrans[j];
                for(i=0;i<3;i++)edge[i][j]=(int64_t)size[i]*g->xf.a[i*4+j];
            }
            for(mask=0;mask<8;mask++){
                int64_t c[4];
                for(j=0;j<4;j++){
                    int64_t v=base[j];
                    for(i=0;i<3;i++)if((mask>>i)&1)v+=edge[i][j];
                    c[j]=v>>12;
                }
                wide&=(unsigned)(c[0]<-BOX_GUARD*c[3])|((unsigned)(c[0]>BOX_GUARD*c[3])<<1)|
                      ((unsigned)(c[1]<-BOX_GUARD*c[3])<<2)|((unsigned)(c[1]>BOX_GUARD*c[3])<<3);
            }
            if(!wide)all=0;
        }
        g->boxVisible=all?0:1;
        refresh_status(g);
        /* (a recording keeps each result the game read: record 8, which
         * the host replay checks its own against) */
        if(sRecorder && g==sResults){
            uint32_t rec=(uint32_t)g->boxVisible;
            sRecorder(8,&rec,1);
        }
        break;
    }
    case 0x71:{
        int32_t src[4],result[4];
        src[0]=signbits(p[0],16);src[1]=signbits(p[0]>>16,16);
        src[2]=signbits(p[1],16);src[3]=4096;
        ensure_clip(g);
        transform(src,&g->clip,result);
        for(i=0;i<4;i++)put32(0x620+i*4,(uint32_t)result[i]);
        break;
    }
    case 0x72:{
        int32_t src[4],res[4];
        for(i=0;i<3;i++)src[i]=signbits(p[0]>>(i*10),10)*8;
        src[3]=0;transform(src,&g->vec,res);
        for(i=0;i<3;i++){
            /* Both the vector input/output are 4.12; no extra >>3. */
            uint16_t val=(uint16_t)res[i];
            memcpy(NitroPort_IoReg+0x630+i*2,&val,sizeof(val));
        }
        break;
    }
    default:break;
    }
}
/* Not a DS command: GXSTAT's stack overflow cleared
 * (NitroPort_Gx3dClearStackError), in the command stream's order. */
#define OP_CLEAR_STACK_ERROR 0xF0u
#define OP_WIDE_VIEW 0xF2u   /* one parameter: the screen width (NitroPort_Gx3dSetWideView) */
#define OP_STEREO_FLAT 0xF4u   /* one parameter: on (NitroPort_Gx3dStereoFlat) */
/* The next SWAP_BUFFERS's time, DISP3DCNT and 3D registers (swap_noted) */
#define OP_SCENE_REGS 0xF3u
#define SCENE_REGS_WORDS (2u+NITRO_GX3D_REGS_SIZE/4u+4u+1u)

/* A command trace (NitroPort_Gx3dTrace, defined with the other exports
 * below): the next N traced commands are logged with the engine's state. */
static volatile int sTraceLeft;
static volatile int sRawLeft;
static volatile int sRbLeft;   /* read-backs logged (set with the trace) */
/* The whole engine (s): one command and its parameters. */
/* The engine's own time per SWAP_BUFFERS on the game thread (the scene's
 * build: its mid scene, publish and draw), one interval each so a coarse
 * clock can't inflate it (Azahar's svcGetSystemTick, 2026-11-25). */
static uint64_t sSwapTicksOwn;

/* ----------------------------------------------------- phase profiling
 * PORT_GX3D_PROFILE: where the engine's time on the game thread goes,
 * summed over each scene and logged every 120 scenes ([gxsec] lines): the
 * matrix commands, the vertices' submit (the transform, and the triangle
 * staging a third vertex completes), the lighting (shade), the triangle
 * staging itself, the SWAP_BUFFERS body, and the rest. Each phase is
 * timed with tick pairs around its work; on Azahar one svcGetSystemTick
 * call costs ~350 ticks (~1.3 us), and each interval carries one such
 * call's cost — the [gxsec] line takes that back (intervals x 353 ticks;
 * negligible on real hardware, where the call is cheap). The units say
 * what each phase did. */
static uint64_t sEntryTicks[2];
static uint32_t sEntryCalls[3];
static uint64_t sSecSum[6], sSecIntervals[6];
static uint32_t sSecUnits[6];
static unsigned sSecScenes;
static int sSecStack[8];
static uint64_t sSecStarts[8];
static int sSecDepth;

static void sec_push_slow(int section)
{
    uint64_t t;

    if (sSecOn < 0) {
        const char *v = getenv("PORT_GX3D_PROFILE");
        sSecOn = v != NULL ? (atoi(v) == 2 ? 2 : 1) : 0;
    }
    if (sSecOn != 1) {
        return;
    }
    t = NitroPortPlatform_Ticks();
    if (sSecDepth > 0) {
        sSecSum[sSecStack[sSecDepth - 1]] += t - sSecStarts[sSecDepth - 1];
    }
    if (sSecDepth >= 8) {
        return;   /* (deeper than the profiler's stack: the outer keeps it) */
    }
    sSecStack[sSecDepth] = section;
    sSecStarts[sSecDepth] = t;
    sSecDepth++;
    sSecUnits[section]++;
}

static void sec_pop_slow(void)
{
    uint64_t t;

    if (sSecOn != 1 || sSecDepth == 0) {
        return;
    }
    t = NitroPortPlatform_Ticks();
    sSecDepth--;
    sSecSum[sSecStack[sSecDepth]] += t - sSecStarts[sSecDepth];
    sSecIntervals[sSecStack[sSecDepth]]++;
    if (sSecDepth > 0) {
        sSecStarts[sSecDepth - 1] = t;
    }
}

static void sec_scene_log(void)
{
    static const char *const names[6] = {"mtx", "verts", "light", "tris", "swap", "other"};
    const double call = NitroPortPlatform_TicksToMs(353);   /* (one clock call) */
    int k;

    if (sSecOn < 0) {
        sec_push(SEC_OTHER);   /* (reads the switch) */
        sec_pop();
    }
    if (!sSecOn) {
        return;
    }
    if (++sSecScenes >= 120) {
        sSecScenes = 0;
        NitroPort_Log("[gxentry] per scene: fifo %.2f ms in %lu bulk calls, %lu single words, direct %.2f ms in %lu writes",
                      NitroPortPlatform_TicksToMs(sEntryTicks[0]) / 120.0, (unsigned long)(sEntryCalls[0] / 120u),
                      (unsigned long)(sEntryCalls[2] / 120u),
                      NitroPortPlatform_TicksToMs(sEntryTicks[1]) / 120.0, (unsigned long)(sEntryCalls[1] / 120u));
        memset(sEntryTicks, 0, sizeof(sEntryTicks));
        memset(sEntryCalls, 0, sizeof(sEntryCalls));
        if (sSecOn == 2) {
            return;
        }
        for (k = 0; k < 6; k++) {
            NitroPort_Log("[gxsec] %s %.2f ms (net %.2f) %u",
                          names[k], NitroPortPlatform_TicksToMs(sSecSum[k]),
                          NitroPortPlatform_TicksToMs(sSecSum[k]) - (double)sSecIntervals[k] * call,
                          sSecUnits[k]);
        }
        memset(sSecSum, 0, sizeof(sSecSum));
        memset(sSecIntervals, 0, sizeof(sSecIntervals));
        memset(sSecUnits, 0, sizeof(sSecUnits));
    }
}
static inline __attribute__((always_inline)) void execute(unsigned op,const uint32_t *p)
{
    int i;
    sec_push(SEC_OTHER);
    if(sTraceLeft>0 && ((op>=0x10u && op<=0x1cu)||op==0x40u||op==0x41u||op==0x50u||op==0x60u)){
        int mode=s.mode;
        NitroPort_Log("[gxtr] op %02x p %08lx mode %d pv %d pj %d tex %d err %d left %d",
                      op,(unsigned long)(p?p[0]:0u),mode,s.pvLevel,s.pjLevel,s.texLevel,
                      s.stackError,sTraceLeft);
        /* The matrix loads/mults' full parameters and the matrix after,
         * so the arithmetic can be replayed. */
        if(op>=0x15u && op<=0x1au && sTraceLeft>0){
            unsigned n=0;
            const Matrix *m=&s.proj;
            if(mode==1||mode==2)m=&s.pos;
            else if(mode==3)m=&s.tex;
            NitroPort_Log("[gxtr] mtx before %ld %ld %ld %ld / %ld %ld %ld %ld pos %ld %ld / %ld %ld",
                          (long)m->a[0],(long)m->a[1],(long)m->a[2],(long)m->a[3],
                          (long)m->a[12],(long)m->a[13],(long)m->a[14],(long)m->a[15],
                          (long)s.pos.a[0],(long)s.pos.a[5],(long)s.pos.a[10],(long)s.pos.a[15]);
            if(op==0x16u||op==0x18u)n=16;
            else if(op==0x17u||op==0x19u)n=12;
            else if(op==0x1au)n=9;
            else if(op==0x1bu)n=3;
            else if(op==0x1cu)n=3;
            if(n && p) NitroPort_Log("[gxtr] params %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx",
                                     (unsigned long)p[0],(unsigned long)(n>1?p[1]:0u),
                                     (unsigned long)(n>2?p[2]:0u),(unsigned long)(n>3?p[3]:0u),
                                     (unsigned long)(n>4?p[4]:0u),(unsigned long)(n>5?p[5]:0u),
                                     (unsigned long)(n>6?p[6]:0u),(unsigned long)(n>7?p[7]:0u));
        }
        sTraceLeft--;
    }
    if(op>=0x10u && op<=0x1cu){
        int before=s.stackError;
        sec_push(SEC_MTX);
        if(s.mode==0){
            if(op>=0x11u && op<=0x14u)sDiag.projStackOps++;
            else if(op==0x15u||op==0x16u||op==0x17u)sDiag.projLoads++;
            else if(op>=0x18u && op<=0x1au)sDiag.projMults++;
        }
        /* The vector matrix (lighting's) changes: colours owed first. */
        if((s.mode==1||s.mode==2) && op!=0x10u && op!=0x11u && op!=0x13u)settle_lighting();
        matrix_command(&s,op,p);
        if((s.mode==1||s.mode==2) && op!=0x10u && op!=0x11u && op!=0x13u)forget_normals();   /* (the vector matrix) */
        if(s.stackError&&!before)sDiag.stackErrors++;
        if(sTraceLeft>0 && op>=0x15u && op<=0x1cu){
            const Matrix *m=&s.proj;
            if(s.mode==1||s.mode==2)m=&s.pos;
            else if(s.mode==3)m=&s.tex;
            NitroPort_Log("[gxtr] mtx after  %ld %ld %ld %ld / %ld %ld %ld %ld pos %ld %ld / %ld %ld",
                          (long)m->a[0],(long)m->a[1],(long)m->a[2],(long)m->a[3],
                          (long)m->a[12],(long)m->a[13],(long)m->a[14],(long)m->a[15],
                          (long)s.pos.a[0],(long)s.pos.a[5],(long)s.pos.a[10],(long)s.pos.a[15]);
        }
        /* Stack commands change GXSTAT (the shadow's, with a thread). */
        if(op>=0x11u && op<=0x14u && sResults==&s)refresh_status(&s);
        sec_pop();
        sec_pop();
        return;
    }
    switch(op){
    case 0x20:s.rgb=p[0]&0x7FFF;s.rgbPending=0;{
        static unsigned sCols;
        if(sCols<16)NitroPort_Log("[gxcol] 0x20 p %08lx -> %04x",(unsigned long)p[0],s.rgb);
        sCols++;
        break;
    }
    case 0x21:
        for(i=0;i<3;i++)s.normal[i]=signbits(p[0]>>(i*10),10)*8;
        s.normalValue=p[0];s.rgbPending=1;
        if(((s.texparam>>30)&3u)==2u)transform_texcoords(s.normal,2,s.resolvedTexcoord);
        break;
    case 0x22:{
        int mode=(int)((s.texparam>>30)&3u);
        s.texcoord[0]=signbits(p[0],16);
        s.texcoord[1]=signbits(p[0]>>16,16);
        if(mode==1)transform_texcoords(s.texcoord,1,s.resolvedTexcoord);
        else if(mode==0){
            s.resolvedTexcoord[0]=s.texcoord[0];
            s.resolvedTexcoord[1]=s.texcoord[1];
        }
        break;
    }
    case 0x23:case 0x24:case 0x25:case 0x26:case 0x27:case 0x28:
        sec_push(SEC_VERTEX);
        set_geo_position(op,p);submit_vertex();
        sec_pop();
        break;
    case 0x29:s.pendingAttr=p[0];break;
    case 0x2a:if(s.texparam!=p[0]){s.texparam=p[0];s.runSerial++;}break;
    case 0x2b:if(s.plttbase!=p[0]){s.plttbase=p[0];s.runSerial++;}break;
    case 0x30:settle_lighting();
        s.diffuse=p[0]&0x7FFF;s.ambient=(p[0]>>16)&0x7FFF;sLightCache.dirty=1;forget_normals();
        if(p[0]&(1u<<15))s.rgb=s.diffuse;
        {
            static unsigned sMats;
            if(sMats<16)NitroPort_Log("[gxcol] 0x30 p %08lx dif %04x amb %04x",(unsigned long)p[0],s.diffuse,s.ambient);
            sMats++;
        }
        break;
    case 0x31:settle_lighting();
        s.specular=p[0]&0x7FFF;s.emission=(p[0]>>16)&0x7FFF;sLightCache.dirty=1;forget_normals();
        s.useShininess=(p[0]&(1u<<15))!=0;break;
    case 0x32:{
        int id=(p[0]>>30)&3;
        int32_t incoming[4],transformed[4];
        settle_lighting();
        for(i=0;i<3;i++)incoming[i]=signbits(p[0]>>(i*10),10)*8;
        incoming[3]=0;
        /* LIGHT_VECTOR samples the directional matrix at command time. */
        transform(incoming,&s.vec,transformed);
        for(i=0;i<3;i++){
            s.lightDir[id][i]=transformed[i];
            s.lightHalf[id][i]=(transformed[i]+(i==2?-4096:0))/2;
        }
        forget_normals();
        break;
    }
    case 0x33:settle_lighting();s.lightColor[(p[0]>>30)&3]=p[0]&0x7FFF;sLightCache.dirty=1;forget_normals();break;
    case 0x34:settle_lighting();memcpy(s.shininess,p,sizeof(s.shininess));forget_normals();break;
    case 0x40:settle_lighting();s.primitive=p[0]&3;s.nverts=0;s.inBegin=1;s.stripStarted=0;s.quadBase=0;
        if((s.attr^s.pendingAttr)&15u)forget_normals();   /* (its lights) */
        if(s.attr!=s.pendingAttr)s.runSerial++;
        s.attr=s.pendingAttr;
        break;
    case 0x41:s.inBegin=0;s.nverts=0;break;
    case 0x50:{
        uint64_t ts;
        gpu_scene_end(p[0]);
#ifdef GX3D_CENSUS
        {
            extern void Gx3dCensusScene(uint32_t swapParam);
            Gx3dCensusScene(p[0]);
        }
#endif
        if(stageb_pipe()){
            /* (the second stage finishes the scene, in its place after
             * its polygons; the geometry thread goes on with the next) */
            stageb_queue_swap(p[0],0);
            sSwapByStageB=1;
            sListOrdinal=0;sListScenes++;LC_SCENE();group_scene_end();
            interp_swap();
            if(++sDiag.scenes>=120)diag_log();
            sec_scene_log();
            break;
        }
        stageb_drain();   /* (the scene whole before it's finished) */
        ts=NitroPortPlatform_Ticks();
        sListOrdinal=0;sListScenes++;LC_SCENE();group_scene_end();   /* (skip_hidden_worth: the next scene's lists) */
        int next=-1;
        uint32_t serial=0;
        NitroGx3dScene *scene=&sScenes[sBuilding];
        sec_push(SEC_SWAP);
        /* All vertex and attribute writes precede the release publication. */
        scene->swap_param=p[0];
        scene->serial=sSerial+1;
        scene->screen_width=(uint32_t)(s.wideNum==s.wideDen?256:s.wideDen);
        scene->screen_height=(uint32_t)(s.tallNum==s.tallDen?192:s.tallDen);
        memcpy(scene->projection,s.proj.a,sizeof(scene->projection));
        /* When the game ended it (with the thread: noted on the game's
         * thread as the SWAP went in; swap_noted). */
        /* (and its registers: as the game had them then) */
        if(sThreaded){
            scene->stamp=sPendingStamp;
            scene->swap_seq=sPendingSeq;
            scene->disp3dcnt=sPendingDisp3d;
            memcpy(scene->regs3d,sPendingRegs3d,NITRO_GX3D_REGS_SIZE);
            memcpy(scene->bg_ofs,sPendingBgOfs,sizeof(scene->bg_ofs));
        }else{
            scene->stamp=NitroPort_Gx3dStamp();
            scene->swap_seq=__atomic_add_fetch(&sSwapsMade,1u,__ATOMIC_RELEASE);
            scene->disp3dcnt=io_disp3dcnt();
            memcpy(scene->regs3d,NitroPort_IoReg+NITRO_GX3D_REGS_AT,NITRO_GX3D_REGS_SIZE);
            io_bg_ofs(scene->bg_ofs);
        }
        scene->stamp_before=scene->stamp;
        scene->swap_seq_before=scene->swap_seq;
        /* Which SWAP_BUFFERS it is (with the geometry thread, counting
         * them as the game's thread does: NitroPort_Gx3dEarlierSceneUnread). */
        NitroPort_MailboxTag(&sMailbox,sSwapsDone+1u);
        interp_mid(scene);   /* (published with it) */
        memcpy(sLastBgOfs,scene->bg_ofs,sizeof(sLastBgOfs));
        sLastStamp=scene->stamp;
        sLastSeq=scene->swap_seq;
        sLastWidth=scene->screen_width;sLastHeight=scene->screen_height;
        sLastBgOfsValid=1;
        sSameChain=0;
        if(NitroPort_MailboxPublish(&sMailbox,&next,&serial)){
            sSameChain=1;
            sDisplayed=sBuilding;
            sBuilding=(unsigned)next;
            sSerial=serial;
            sScenes[sBuilding].count=0;
            sScenes[sBuilding].shadow_count=0;
            sScenes[sBuilding].dropped=0;gpu_reset_scene(&sScenes[sBuilding]);
            NitroPort_Gx3dScenePublished();
        }else{
            /* Keep the newest image and reuse this building slot on the
             * exceptionally slow consumer path; never stall the game. */
            scene->count=0;scene->shadow_count=0;scene->dropped++;gpu_reset_scene(scene);
        }
        sShadowCapture=NitroPort_SunShadows() && shadow_store();
        interp_swap();
        s.frameVertices=0;s.framePolygons=0;
        if(++sDiag.scenes>=120)diag_log();
        __atomic_store_n(&sSwapTicksOwn,sSwapTicksOwn+(NitroPortPlatform_Ticks()-ts),__ATOMIC_RELAXED);
        sec_pop();
        sec_scene_log();
        break;
    }
    case 0x60:
        set_viewport(&s,p[0]);
        break;
    case 0x70:case 0x71:case 0x72:test_command(&s,op,p);break;
    case OP_CLEAR_STACK_ERROR:s.stackError=0;s.pjLevel=0;break;
    case OP_WIDE_VIEW:set_wide_view(&s,(int)(p[0]&0xFFFFu),(int)(p[0]>>16));break;
    case OP_STEREO_FLAT:s.stereoFlat=p[0]?NITRO_GX3D_ATTR_STEREO_FLAT:0u;break;
    case OP_SCENE_REGS:
        sPendingStamp=p[0];
        sPendingDisp3d=p[1];
        memcpy(sPendingRegs3d,&p[2],NITRO_GX3D_REGS_SIZE);
        memcpy(sPendingBgOfs,&p[2+NITRO_GX3D_REGS_SIZE/4],sizeof(sPendingBgOfs));
        sPendingSeq=p[2+NITRO_GX3D_REGS_SIZE/4+4];
        break;
    default:break;
    }
    sec_pop();
    (void)i;
}

/* ---------------------------------------------------- geometry thread */
/* With a geometry thread, the game's thread decodes the commands, keeps
 * the shadow matrices, and hands each command on through this ring of
 * words: a header (command, parameter count, flags) and the parameters,
 * never split by the ring's end (a PAD header skips to the start). The
 * game waits only when the ring is full, or for NitroPort_Gx3dReset. */
#define RING_WORDS (1u<<18)
#define RING_MASK  (RING_WORDS-1u)
#define RING_PAD   0xFFFFFFFFu
/* Flag: the command belongs to a scene left out (see produce): only the
 * state it leaves behind is kept, no vertices are made. */
#define RING_SKIP  (1u<<16)
/* And (with RING_SKIP) left out as the same as the scene before: the one
 * on the screen stands for it (NitroPort_Gx3dSameAs). */
#define RING_SAME  (1u<<17)
/* Words written before the thread is told: fewer, larger hand-overs. */
#define RING_PUBLISH_WORDS 256u
static uint32_t sRing[RING_WORDS];
static uint32_t sRingWrite, sRingRead;     /* shared: words written / done */
static uint32_t sWriteLocal, sWritePublished; /* the game's thread's */
static uint32_t sReadSeen;                    /* sRingRead, as last looked at */
static int sWorkerSleeping, sProducerWaiting;
/* How many scenes behind the thread may be before the next is left out: 3,
 * one more in hand than it was. A scene left out still costs the thread a
 * third of one drawn (its commands but the vertices), and at 2 behind, with
 * the thread a little slower than the frames, every other scene was left
 * out and the thread idle between; at 3 more are drawn. */
int NitroPort_Gx3dSkipBehind=3;
static NitroGx3dThreadOps sOps;
/* Scenes (SWAP_BUFFERS) handed on / finished, and left out. */
static uint32_t sSwapsQueued, sSwapsDone, sSwapsSkipped;
static int sSkipScene;
/* A scene the same as the one before, word for word (the 3D registers
 * too, not its time), while a battle's start plays in the field
 * (NitroPort_FieldEffect): the field stands still, its 3D made again and
 * again on the core that draws the effect's 2D. The next scene is left out
 * then, as one the thread can't keep up with (the one before stays on the
 * screen): if it moved after all, it's on the screen a scene later. Not
 * otherwise: the first step after standing still would be a scene late.
 * sSceneHash: FNV-1a of the scene's words so far (on the game's thread,
 * while sHashScenes). */
static uint32_t sSceneHash=2166136261u, sLastSceneHash;
static int sHashScenes, sSameScene;
static uint32_t sSameLeftOut;   /* scenes left out as the same (for the [gx3d] line) */
static int sSkipSame;           /* (the next scene left out as the same: RING_SAME) */
/* The newest scene left out as the same, on the thread: the serial of the
 * scene on the screen it's the same as, its own time and SWAP_BUFFERS
 * count (NitroPort_Gx3dSameAs; sSameGen odd while written). */
static uint32_t sSameGen, sSameSerial, sSameStamp, sSameSeq;
static inline void hash_words(const uint32_t *p,uint32_t n)
{
    uint32_t h=sSceneHash,i;
    for(i=0;i<n;i++)h=(h^p[i])*16777619u;
    sSceneHash=h;
}
static uint64_t sWorkerBusy;
static uint32_t sWorkerWakeups;      /* stretches of work (each after a sleep) */
static uint64_t sWorkerLongest;      /* the longest of them since last read */

static void publish(void)
{
    sWritePublished=sWriteLocal;
    __atomic_store_n(&sRingWrite,sWriteLocal,__ATOMIC_SEQ_CST);
    if(__atomic_load_n(&sWorkerSleeping,__ATOMIC_SEQ_CST) &&
       __atomic_exchange_n(&sWorkerSleeping,0,__ATOMIC_SEQ_CST))
        sOps.wake_worker(sOps.context);
}
/* Wait until the ring has room for `words` more (or, with RING_WORDS, is
 * empty: everything handed on has been done). */
/* (the game's thread's time waiting for the geometry thread, for the log) */
static uint64_t sProducerWaitNanos;
uint64_t NitroPort_Gx3dProducerWaitMicros(void)
{
    return sProducerWaitNanos/1000u;
}
static void wait_for_room(uint32_t words)
{
    uint64_t start;
    /* Usually there's room as far as the game's thread already knows. */
    if(RING_WORDS-(sWriteLocal-sReadSeen)>=words)return;
    start=NitroPortPlatform_Nanoseconds();
    for(;;){
        uint32_t used=sWriteLocal-(sReadSeen=__atomic_load_n(&sRingRead,__ATOMIC_SEQ_CST));
        if(RING_WORDS-used>=words)break;
        publish();
        __atomic_store_n(&sProducerWaiting,1,__ATOMIC_SEQ_CST);
        used=sWriteLocal-(sReadSeen=__atomic_load_n(&sRingRead,__ATOMIC_SEQ_CST));
        if(RING_WORDS-used>=words){
            __atomic_store_n(&sProducerWaiting,0,__ATOMIC_SEQ_CST);
            break;
        }
        NITRO_WHERE(0,"game: waits for room in the geometry ring");
        sOps.wait_producer(sOps.context);
        NITRO_WHERE(0,"game");
    }
    sProducerWaitNanos+=NitroPortPlatform_Nanoseconds()-start;
}
static void drain(void)
{
    if(sThreaded)wait_for_room(RING_WORDS);
}
static void enqueue(unsigned op,const uint32_t *p,unsigned n,uint32_t flags)
{
    uint32_t need=1u+n, pos=sWriteLocal&RING_MASK;
    if(pos+need>RING_WORDS){
        wait_for_room(RING_WORDS-pos);
        sRing[pos]=RING_PAD;
        sWriteLocal+=RING_WORDS-pos;
        pos=0;
    }
    wait_for_room(need);
    if(sHashScenes && op!=OP_SCENE_REGS){uint32_t h=op|(n<<8);hash_words(&h,1);hash_words(p,n);}
    sRing[pos]=op|(n<<8)|flags;
    {
        uint32_t *out=&sRing[pos+1];
        unsigned i;
        for(i=0;i<n;i++)out[i]=p[i];
    }
    sWriteLocal+=need;
    if(sWriteLocal-sWritePublished>=RING_PUBLISH_WORDS)publish();
}
/* Not a DS command: a block of whole GXFIFO packets (command words and
 * their parameters) as the game sent them; the next word is its length. */
#define OP_PACKETS 0xF1u
#define RING_PACKETS_MAX 8192u
/* ------------------------------------------------ the draw groups' cache
 * Each block of packets the game hands the thread is hashed as it's queued
 * (on the game's thread), into a small table by its place in the ring; the
 * thread keeps, for each draw group (the vertices after a BEGIN_VTXS) of a
 * block it has seen, the group's bounding box, where it ends and what it
 * leaves (group_find, work_packets). A group seen before is then tested
 * by its box's corners alone, every scene, and when it's hidden passed
 * over without reading a word of it; when it isn't, drawn without the
 * look. Before it, a list was looked at (its commands read twice) only
 * when the one in its place had been hidden the scene before, or once in
 * 16 scenes (skip_hidden_worth): in a walk through the field most hidden
 * lists were drawn, and the look cost what it saved. The replay's field
 * recordings: 92-93% of a scene's groups the same as the scene before's,
 * 69% of a town's vertices in hidden groups (2026-12-28). The same scenes,
 * bit for bit (the same test, from the same box). NitroPort_Gx3dGroupCache
 * = 0: as before. */
int NitroPort_Gx3dGroupCache=1;
/* (whether the game's thread hashes the blocks now, group_scene_end: off
 * while the groups' cache skips nothing, as in a battle, whose models are
 * all in view: there the hashing was 12% more of the game's thread's work
 * and the geometry thread gained nothing) */
static volatile int sGroupsActive=1;
#define PH_SLOTS 4096u
typedef struct PacketHash {
    volatile uint32_t pos;   /* (the block's place in the ring, ~0 while it's written) */
    volatile uint32_t h1,h2;
} PacketHash;
static PacketHash sPacketHash[PH_SLOTS];
static inline uint32_t packet_hash_slot(uint32_t pos)
{
    return (pos>>2)&(PH_SLOTS-1u);
}
/* (the game's thread) The block about to be at pos, copied to out as it's
 * hashed (one pass over it). Two lanes of 32 bits: a group taken for
 * another's would draw the wrong thing. */
static void packet_hash_copy(uint32_t pos,const uint32_t *words,uint32_t count,uint32_t *out)
{
    PacketHash *e=&sPacketHash[packet_hash_slot(pos)];
    uint32_t h1=2166136261u^count,h2=0x9E3779B9u+count,i=0;
    /* (four words a turn: the same hash, a third of the loop's own
     * instructions gone; the game's thread copies every packet through
     * here, ~160K instructions a field scene, 2026-12-29) */
    for(;i+4u<=count;i+=4u){
        uint32_t w0=words[i],w1=words[i+1u],w2=words[i+2u],w3=words[i+3u];
        out[i]=w0;out[i+1u]=w1;out[i+2u]=w2;out[i+3u]=w3;
        h1=(h1^w0)*16777619u;h2=(h2+w0)*0x9E3779B1u;
        h1=(h1^w1)*16777619u;h2=(h2+w1)*0x9E3779B1u;
        h1=(h1^w2)*16777619u;h2=(h2+w2)*0x9E3779B1u;
        h1=(h1^w3)*16777619u;h2=(h2+w3)*0x9E3779B1u;
    }
    for(;i<count;i++){
        uint32_t w=words[i];
        out[i]=w;
        h1=(h1^w)*16777619u;
        h2=(h2+w)*0x9E3779B1u;
    }
    __atomic_store_n(&e->pos,~0u,__ATOMIC_RELEASE);
    e->h1=h1;e->h2=h2;
    __atomic_store_n(&e->pos,pos,__ATOMIC_RELEASE);
}
/* (the thread) The hash of the block at r, if it's still in the table. */
static inline int packet_hash_of(uint32_t r,uint32_t *h1,uint32_t *h2)
{
    const PacketHash *e=&sPacketHash[packet_hash_slot(r)];
    if(__atomic_load_n(&e->pos,__ATOMIC_ACQUIRE)!=r)return 0;
    *h1=e->h1;*h2=e->h2;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&e->pos,__ATOMIC_ACQUIRE)==r;
}
static void enqueue_packets(const uint32_t *words,uint32_t count,uint32_t flags)
{
    uint32_t need=2u+count, pos=sWriteLocal&RING_MASK;
    if(pos+need>RING_WORDS){
        wait_for_room(RING_WORDS-pos);
        sRing[pos]=RING_PAD;
        sWriteLocal+=RING_WORDS-pos;
        pos=0;
    }
    wait_for_room(need);
    if(sHashScenes)hash_words(words,count);
    sRing[pos]=OP_PACKETS|flags;
    sRing[pos+1]=count;
    if(NitroPort_Gx3dGroupCache && __atomic_load_n(&sGroupsActive,__ATOMIC_RELAXED) && !(flags&RING_SKIP))packet_hash_copy(sWriteLocal,words,count,&sRing[pos+2]);
    else memcpy(&sRing[pos+2],words,count*sizeof(*words));
    sWriteLocal+=need;
    if(sWriteLocal-sWritePublished>=RING_PUBLISH_WORDS)publish();
}
/* Before a SWAP_BUFFERS is handed on: its time and the 3D registers, in
 * the ring ahead of it (a word written in the ring may be the thread's at
 * once: whatever the SWAP takes must be there before it). */
static void swap_noted(void)
{
    uint32_t w[SCENE_REGS_WORDS];
    w[0]=NitroPort_Gx3dStamp();
    w[1]=io_disp3dcnt();
    memcpy(&w[2],NitroPort_IoReg+NITRO_GX3D_REGS_AT,NITRO_GX3D_REGS_SIZE);
    io_bg_ofs((uint16_t *)&w[2+NITRO_GX3D_REGS_SIZE/4]);
    w[2+NITRO_GX3D_REGS_SIZE/4+4]=__atomic_add_fetch(&sSwapsMade,1u,__ATOMIC_RELEASE);
    if(sHashScenes)hash_words(&w[1],1u+NITRO_GX3D_REGS_SIZE/4u);   /* (not its time, nor the BGs' scroll) */
    enqueue(OP_SCENE_REGS,w,SCENE_REGS_WORDS,0);
}
/* After a SWAP_BUFFERS is handed on: hand it over now, and whether the
 * next scene is to be left out. */
void NitroPort_Gx3dSetView(int screenWidth,int screenHeight);
static volatile int sWideWant=256;   /* (NitroPort_Gx3dRequestWideView: applied between scenes) */
/* (an Old 3DS, NitroPort_Gx3dHalfRate) Scenes made a frame apart, as a
 * battle's are: every other one left out, its 3D at 30 a second as the
 * field's already is (the field makes one every other frame, untouched).
 * There each scene took the geometry and the 3D's drawing most of a frame
 * on core 0, and every frame was late: the game at 30 frames a second, half
 * its speed. A scene left out costs about a third of one drawn. The game's
 * frames are counted by its V-blanks (NitroPort_VBlankSerial), not by the
 * clock, so a slow frame doesn't change what is a frame apart.
 * PORT_GX3D_HALF=0 (debug builds): off. */
int NitroPort_Gx3dHalfRate;
extern volatile uint32_t NitroPort_VBlankSerial;
static uint32_t sHalfLastVBlank,sHalfLeftOut;
uint32_t NitroPort_Gx3dHalfRateLeftOut(void)
{
    return sHalfLeftOut;   /* (the game's thread's own) */
}
/* Whether the game makes a scene every frame (a battle) or every other
 * (the field), once eight in a row have said so: main_3ds.c puts an Old
 * 3DS's geometry thread above or below the game's by it. */
static unsigned sFrameApartRun,sTwoApartRun;
static int sEveryFrame;
int NitroPort_Gx3dScenesEveryFrame(void)
{
    return sEveryFrame;
}
/* Scenes left out because the thread was behind (not as the same, nor by
 * NitroPort_Gx3dHalfRate): main_3ds.c puts an Old 3DS's geometry thread
 * back above the game's for a while when this moves (below it, the game's
 * thread kept core 0 to itself in a town whose 2D was drawn again every
 * other frame, and the thread never caught up: every scene left out, the
 * 3D frozen for minutes, 2026-12-11). */
static uint32_t sBehindLeftOut;
uint32_t NitroPort_Gx3dBehindLeftOut(void)
{
    return sBehindLeftOut;   /* (the game's thread's own) */
}
static void swap_queued(void)
{
    uint32_t behind;
    int thisLeftOut=sSkipScene;   /* (this scene's, decided at the one before) */
    sSwapsQueued++;
    {
        /* (the wanted width from the next scene on: a scene is all one view) */
        int want=__atomic_load_n(&sWideWant,__ATOMIC_RELAXED);
        if(want!=sWideWidth)NitroPort_Gx3dSetView(want,sWideHeight);
    }
    publish();
    behind=sSwapsQueued-__atomic_load_n(&sSwapsDone,__ATOMIC_ACQUIRE);
    /* Still working on the scene before this one: leave out the next. */
    sSkipScene=behind>=(unsigned)NitroPort_Gx3dSkipBehind && !sOps.keep_every_scene;
    if(sSkipScene)sBehindLeftOut++;
    /* The same as the one before, in a battle's start: the next too. */
    sSameScene=sHashScenes && sSceneHash==sLastSceneHash;
    if(sSameScene && !sSkipScene && !sOps.keep_every_scene){
        sSkipScene=1;
        sSameLeftOut++;
    }
    {
        uint32_t vb=NitroPort_VBlankSerial;
        int nextFrame=vb-sHalfLastVBlank<=1u;   /* (this one a frame after the one before) */
        sHalfLastVBlank=vb;
        if(nextFrame){
            sTwoApartRun=0;
            if(++sFrameApartRun>=8u){sFrameApartRun=8u;sEveryFrame=1;}
        }else{
            sFrameApartRun=0;
            if(++sTwoApartRun>=8u){sTwoApartRun=8u;sEveryFrame=0;}
        }
        if(NitroPort_Gx3dHalfRate && nextFrame && !thisLeftOut && !sSkipScene && !sOps.keep_every_scene){
            sSkipScene=1;
            sHalfLeftOut++;
        }
    }
    /* (left out, and the same as the one before: whatever the reason) */
    sSkipSame=sSkipScene && sSameScene;
    sLastSceneHash=sSceneHash;
    sSceneHash=2166136261u;
    sHashScenes=NitroPort_FieldEffect();
}
/* What the game's thread does with a command (the rest is the thread's):
 * bit 0 matrices, 1 tests, 2 SWAP_BUFFERS. */
static uint8_t sShadowOps[256];
/* One command applied to the game thread's shadow of the engine, as
 * scan_packets does for whole packets. The shadow is what the registers
 * (0x600, 0x620, 0x630, and via ensure_clip 0x640 and 0x680) read: the
 * game's direct register writes and partial FIFO packets must reach it
 * too, or its state drifts from the engine's and the game reads results
 * for commands it never sent. */
static void shadow_apply(unsigned op,const uint32_t *p)
{
    unsigned what=sShadowOps[op];
    /* With the geometry thread, run() has given the command to produce(),
     * which applies the matrix commands and the tests to the shadow
     * itself: done again here, every translation, scale and multiply sent
     * through a command port or in pieces (the field's buildings and
     * billboards) was applied twice, and the box tests the game culls
     * with read a shadow far from the engine (the town's houses vanished).
     * Only the viewport is left to do. */
    if(sThreaded){
        if(what&8u)set_viewport(&sShadow,p[0]);
        return;
    }
    if(what&1u){
        matrix_command(&sShadow,op,p);
        if(op>=0x11u && op<=0x14u)refresh_status(&sShadow);
    }else if(what&2u){
        test_command(&sShadow,op,p);
    }else if(what&8u){
        set_viewport(&sShadow,p[0]);
    }
}
/* Whole packets at the start of `words` (up to a SWAP_BUFFERS, which ends
 * a block): the shadow's commands done, the length returned. */
static size_t scan_packets(const uint32_t *words,size_t count,int *swapped)
{
    size_t i=0;
    if(count>RING_PACKETS_MAX)count=RING_PACKETS_MAX;
    *swapped=0;
    while(i<count){
        uint32_t word=words[i];
        unsigned o0=word&255u,o1=(word>>8)&255u,o2=(word>>16)&255u,o3=word>>24;
        size_t total=1u+sParamCount[o0]+sParamCount[o1]+sParamCount[o2]+sParamCount[o3];
        if(i+total>count)break;
        if(sShadowOps[o0]|sShadowOps[o1]|sShadowOps[o2]|sShadowOps[o3]){
            const uint32_t *p=&words[i+1];
            int k;
            for(k=0;k<4;k++){
                unsigned op=(word>>(k*8))&255u, what=sShadowOps[op];
                if(what&1u){
                    matrix_command(&sShadow,op,p);
                    if(op>=0x11u && op<=0x14u)refresh_status(&sShadow);
                }else if(what&2u){
                    test_command(&sShadow,op,p);
                }else if(what&8u){
                    set_viewport(&sShadow,p[0]);
                }else if(what&4u){
                    *swapped=1;
                }
                p+=sParamCount[op];
            }
        }
        i+=total;
        if(*swapped)break;
    }
    return i;
}
/* A decoded command, on the game's thread with a geometry thread. */
static void produce(unsigned op,const uint32_t *p)
{
    unsigned n=(unsigned)param_count(op);
    uint32_t flags=0;
    if(op>=0x70u && op<=0x72u){
        /* Tests only give results to the game: the shadow's matrices. */
        test_command(&sShadow,op,p);
        return;
    }
    if(op>=0x10u && op<=0x1cu){
        matrix_command(&sShadow,op,p);
        if(op>=0x11u && op<=0x14u)refresh_status(&sShadow);
    }else if(!n && op!=0x41u){
        return; /* NOP, or not a command */
    }
    /* A scene the thread can't keep up with is left out (its vertices and
     * normals aren't worked out, and it isn't shown): the game keeps its
     * speed, and the sound its time, whatever the 3D costs. */
    if(sSkipScene && ((op>=0x21u && op<=0x28u && op!=0x22u) || op==0x50u))
        flags=RING_SKIP|(sSkipSame?RING_SAME:0u);
    if(op==0x50u)swap_noted();
    enqueue(op,p,n,flags);
    if(op==0x50u)swap_queued();
}
/* A command on the thread; skip: its scene is left out (2: as the same
 * as the one before). */
static inline __attribute__((always_inline)) void work_op(unsigned op,const uint32_t *p,int skip)
{
    if(skip){
        if(op==0x21u){
            int j;
            for(j=0;j<3;j++)s.normal[j]=signbits(p[0]>>(j*10),10)*8;
            return;
        }
        if(op>=0x23u && op<=0x28u){
            set_geo_position(op,p);
            return;
        }
        if(op==0x50u && stageb_pipe()){
            stageb_queue_swap(p[0],skip);   /* (the second stage leaves it out, in its place) */
            return;
        }
        if(op==0x50u){
            if(skip==2 && sThreaded && sSameChain){
                /* The same as the scene on the screen: that one stands for
                 * this frame too (its time and SWAP_BUFFERS count, for what
                 * the 2D shows with it: NitroPort_Gx3dSameAs), and the next
                 * in-between scene starts from this frame. */
                uint32_t g=sSameGen;
                __atomic_store_n(&sSameGen,g+1u,__ATOMIC_RELEASE);
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                __atomic_store_n(&sSameSerial,sSerial,__ATOMIC_RELAXED);
                __atomic_store_n(&sSameStamp,sPendingStamp,__ATOMIC_RELAXED);
                __atomic_store_n(&sSameSeq,sPendingSeq,__ATOMIC_RELAXED);
                __atomic_store_n(&sSameGen,g+2u,__ATOMIC_RELEASE);
                if(sLastBgOfsValid){
                    memcpy(sLastBgOfs,sPendingBgOfs,sizeof(sLastBgOfs));
                    sLastStamp=sPendingStamp;
                    sLastSeq=sPendingSeq;
                }
            }
            /* (left out for the thread's time: the scene on the screen is
             * older than the one before this) */
            if(skip!=2)sSameChain=0;
            /* Nothing published: the scene being built starts again. */
            stageb_drain();
            sScenes[sBuilding].count=0;
            sScenes[sBuilding].shadow_count=0;
            sScenes[sBuilding].dropped=0;gpu_reset_scene(&sScenes[sBuilding]);
            s.frameVertices=0;s.framePolygons=0;
            __atomic_store_n(&sSwapsSkipped,sSwapsSkipped+1u,__ATOMIC_RELAXED);
            __atomic_store_n(&sSwapsDone,sSwapsDone+1u,__ATOMIC_RELEASE);
            return;
        }
    }
    if(op==0x50u && sOps.ticks){
        uint64_t t=sOps.ticks(sOps.context);
        execute(op,p);
        __atomic_store_n(&sSwapTicks,sSwapTicks+(sOps.ticks(sOps.context)-t),__ATOMIC_RELAXED);
    }else{
        execute(op,p);
    }
    if(op==0x50u){
        if(sSwapByStageB)sSwapByStageB=0;   /* (counted by the second stage as it finishes it) */
        else __atomic_store_n(&sSwapsDone,sSwapsDone+1u,__ATOMIC_RELEASE);
    }
}
/* ------------------------------------------- polygons out of the view
 *
 * Most of a big map is off the screen: in the field about three in four
 * vertices belong to a BEGIN_VTXS whose polygons are all outside the view
 * volume, worked out only to be thrown away. Such a list of vertices
 * (from BEGIN_VTXS to the next END_VTXS or BEGIN_VTXS, nothing among them
 * but vertices and what goes with them: TEXCOORD, NORMAL, COLOR) shows
 * itself by its coordinates' bounding box: if all eight corners are
 * outside one clip plane, so is every vertex in it (clip coordinates are
 * linear in a vertex's), and every polygon of them is one the engine
 * throws away whole (polygon_hidden). Then only what the list leaves
 * behind is worked out: the last coordinates, texture coordinates, normal
 * and colour, and the [gx3d] counts. The same scene as without.
 *
 * The game sends its display lists in pieces (NitroSystem's geometry
 * buffer, ~118 words; commands written one at a time), so a list goes on
 * over several ring entries: it's followed through them, as far as the
 * game's thread has written. */

/* Walking a block of packets command by command: the next command word at
 * w[i], what's left of the current one in `word`. */
typedef struct OpCursor {
    const uint32_t *w;
    uint32_t count, i, word;
} OpCursor;
static inline int next_op(OpCursor *c,unsigned *op,const uint32_t **p)
{
    for(;;){
        while(!c->word){
            if(c->i>=c->count)return 0;
            c->word=c->w[c->i++];
        }
        *op=c->word&255u;
        c->word>>=8;
        if(*op)break;
    }
    *p=&c->w[c->i];
    c->i+=sParamCount[*op];
    return 1;
}
/* A ring entry's length in words. */
static inline uint32_t entry_length(const uint32_t *entry)
{
    return (entry[0]&255u)==OP_PACKETS?2u+entry[1]:1u+((entry[0]>>8)&255u);
}
/* Walking the ring's commands across entries, up to `end` (what the game's
 * thread has written): the entry at r, and in it c (a block of packets),
 * or `single` (a command of its own, not taken yet). */
typedef struct StreamCursor {
    uint32_t r, end;
    OpCursor c;
    int single;
} StreamCursor;
/* The next command; 0 at the end of what's written, or at a left-out
 * scene's entry (RING_SKIP): nothing is known beyond. */
static int stream_next(StreamCursor *sc,unsigned *op,const uint32_t **p)
{
    for(;;){
        const uint32_t *entry;
        uint32_t next,header;
        if(sc->single){
            entry=&sRing[sc->r&RING_MASK];
            sc->single=0;
            sc->c.count=sc->c.i=sc->c.word=0;   /* taken: the entry is done */
            *op=entry[0]&255u;
            *p=entry+1;
            return 1;
        }
        if(next_op(&sc->c,op,p))return 1;
        next=sc->r+entry_length(&sRing[sc->r&RING_MASK]);
        if(next==sc->end)return 0;
        header=sRing[next&RING_MASK];
        if(header==RING_PAD){
            next=(next|RING_MASK)+1u;
            if(next==sc->end)return 0;
            header=sRing[next&RING_MASK];
        }
        if(header&RING_SKIP)return 0;
        sc->r=next;
        if((header&255u)==OP_PACKETS){
            sc->c.w=&sRing[(next+2u)&RING_MASK];
            sc->c.count=sRing[(next+1u)&RING_MASK];
            sc->c.i=sc->c.word=0;
        }else{
            sc->single=1;
        }
    }
}
/* A vertex command's coordinates into xyz (as set_geo_position). */
static inline void vertex_coords(unsigned op,const uint32_t *p,int32_t xyz[3])
{
    switch(op){
    case 0x23:xyz[0]=signbits(p[0],16);xyz[1]=signbits(p[0]>>16,16);xyz[2]=signbits(p[1],16);break;
    case 0x24:xyz[0]=signbits(p[0],10)*64;xyz[1]=signbits(p[0]>>10,10)*64;xyz[2]=signbits(p[0]>>20,10)*64;break;
    case 0x25:xyz[0]=signbits(p[0],16);xyz[1]=signbits(p[0]>>16,16);break;
    case 0x26:xyz[0]=signbits(p[0],16);xyz[2]=signbits(p[0]>>16,16);break;
    case 0x27:xyz[1]=signbits(p[0],16);xyz[2]=signbits(p[0]>>16,16);break;
    default:xyz[0]+=signbits(p[0],10);xyz[1]+=signbits(p[0]>>10,10);xyz[2]+=signbits(p[0]>>20,10);break;
    }
}
/* The polygons n vertices of a primitive make (as submit_vertex does). */
static unsigned polygons_of(int primitive,unsigned n)
{
    switch(primitive){
    case 0:return n/3u;
    case 1:return n/4u;
    case 2:return n>=3u?n-2u:0u;
    default:return n>=4u?1u+(n-4u)/2u:0u;
    }
}
/* Right after a BEGIN_VTXS (done), with *sc where it was: if the vertices
 * that follow are all outside one clip plane, what they'd leave behind is
 * done instead of them, *sc is moved to the command that ends them (not
 * taken), and 1 returned. */
/* What a list of vertices leaves behind, and their bounding box, as
 * they're looked through (skip_hidden_vertices). */
typedef struct VertexScan {
    int32_t xyz[3],lo[3],hi[3];
    unsigned n;
    uint32_t texcoord,normal,color;
    int haveTexcoord,haveNormal,haveColor,normalLast;
} VertexScan;
/* One command of the list: 0 to go on, 1 if it ends the list, -1 if it's
 * something else (then the list is done as usual). */
static inline int scan_op(VertexScan *v,unsigned op,const uint32_t *p)
{
    if(op>=0x23u && op<=0x28u){
        vertex_coords(op,p,v->xyz);
        if(!v->n){
            v->lo[0]=v->hi[0]=v->xyz[0];v->lo[1]=v->hi[1]=v->xyz[1];v->lo[2]=v->hi[2]=v->xyz[2];
        }else{
            if(v->xyz[0]<v->lo[0])v->lo[0]=v->xyz[0];else if(v->xyz[0]>v->hi[0])v->hi[0]=v->xyz[0];
            if(v->xyz[1]<v->lo[1])v->lo[1]=v->xyz[1];else if(v->xyz[1]>v->hi[1])v->hi[1]=v->xyz[1];
            if(v->xyz[2]<v->lo[2])v->lo[2]=v->xyz[2];else if(v->xyz[2]>v->hi[2])v->hi[2]=v->xyz[2];
        }
        v->n++;
        return 0;
    }
    switch(op){
    case 0x22u:v->texcoord=p[0];v->haveTexcoord=1;return 0;
    case 0x21u:v->normal=p[0];v->haveNormal=1;v->normalLast=1;return 0;
    case 0x20u:v->color=p[0];v->haveColor=1;v->normalLast=0;return 0;
    case 0x40u:case 0x41u:return 1;
    default:return -1;
    }
}
#ifdef GX3D_LISTCENSUS
/* (the replay's list census, gx3d_replay.c; never in the 3DS program) Each
 * draw group skip_hidden_vertices looks at: its vertices, hidden or not,
 * and a hash of its commands, against the scene before's: what a cache of
 * the groups' boxes and decoded commands would save */
#define LC_SET 16384u
#define HIDDEN_LISTS_LC 4096u
static uint32_t sLcSet[2][LC_SET];          /* (each scene's group hashes, open addressing; 0 = empty) */
static uint32_t sLcAt[2][HIDDEN_LISTS_LC];  /* (by the group's place in the scene) */
static int sLcCur;
static int sLcFound;
static uint32_t sLcHash, sLcN;
unsigned long NitroPort_LcScenes, NitroPort_LcGroups, NitroPort_LcLooked, NitroPort_LcHidden, NitroPort_LcVertsHidden,
    NitroPort_LcVertsShown, NitroPort_LcSameAnywhere, NitroPort_LcSameVertsAnywhere, NitroPort_LcSamePlace,
    NitroPort_LcNotFound, NitroPort_LcScanWords;
static void lc_scene(void)
{
    sLcCur^=1;
    memset(sLcSet[sLcCur],0,sizeof(sLcSet[0]));
    memset(sLcAt[sLcCur],0,sizeof(sLcAt[0]));
    NitroPort_LcScenes++;
}
static void lc_group(unsigned ordinal,int hidden)
{
    uint32_t h=sLcHash|1u,k;
    const uint32_t *prev=sLcSet[sLcCur^1];
    NitroPort_LcLooked++;
    if(hidden){NitroPort_LcHidden++;NitroPort_LcVertsHidden+=sLcN;}
    else NitroPort_LcVertsShown+=sLcN;
    for(k=h&(LC_SET-1u);prev[k];k=(k+1u)&(LC_SET-1u)){
        if(prev[k]==h){NitroPort_LcSameAnywhere++;NitroPort_LcSameVertsAnywhere+=sLcN;break;}
    }
    if(ordinal<HIDDEN_LISTS_LC && sLcAt[sLcCur^1][ordinal]==h)NitroPort_LcSamePlace++;
    for(k=h&(LC_SET-1u);sLcSet[sLcCur][k] && sLcSet[sLcCur][k]!=h;k=(k+1u)&(LC_SET-1u)){}
    sLcSet[sLcCur][k]=h;
    if(ordinal<HIDDEN_LISTS_LC)sLcAt[sLcCur][ordinal]=h;
}
#define LC_HASH(x) (sLcHash=(sLcHash^(uint32_t)(x))*16777619u)
#else
#define LC_HASH(x) ((void)0)
#endif
static int skip_hidden_vertices_look(StreamCursor *sc);
static int skip_hidden_vertices(StreamCursor *sc)
{
#ifdef GX3D_LISTCENSUS
    int r;
    sLcFound=0;sLcHash=2166136261u;sLcN=0;
    r=skip_hidden_vertices_look(sc);
    if(sLcFound)lc_group(sListOrdinal,r);
    else NitroPort_LcNotFound++;
    return r;
#else
    return skip_hidden_vertices_look(sc);
#endif
}
/* (skip_hidden_vertices' first half) The vertices' bounding box after a
 * BEGIN_VTXS at *sc, where they end (*endp, the command that ends them not
 * taken) and what they leave (*vp): 1 if there are some; else 0, with
 * *definite 1 if that's for good (another command among them, or none),
 * 0 if the rest isn't written yet. *crossed: 1 if it read past the block
 * of packets it started in (what it found then isn't the block's alone).
 * Reads the commands only. */
static int hidden_scan(const StreamCursor *sc,VertexScan *vp,StreamCursor *endp,int *definite,int *crossed)
{
    StreamCursor scan=*sc,end;
    VertexScan v;
    unsigned op;
    const uint32_t *p;

    *definite=1;
    *crossed=0;
    memset(&v,0,sizeof(v));
    v.xyz[0]=s.coord[0];v.xyz[1]=s.coord[1];v.xyz[2]=s.coord[2];
    for(;;){
        /* Through the block of packets it's in (most of the way). */
        const uint32_t *w=scan.c.w;
        uint32_t count=scan.c.count,i=scan.c.i,word=scan.c.word;
        int r;
        for(;;){
            if(!word){
                if(i>=count)break;
                word=w[i++];
                continue;
            }
            op=word&255u;
            if(!op){word>>=8;continue;}
            r=scan_op(&v,op,&w[i]);
            if(r>0){
                end=scan;
                end.c.i=i;end.c.word=word;   /* (that command not taken) */
                goto found;
            }
            if(r<0)return 0;
#ifdef GX3D_LISTCENSUS
            {unsigned q;LC_HASH(op);for(q=0;q<sParamCount[op];q++)LC_HASH(w[i+q]);NitroPort_LcScanWords+=1u+sParamCount[op];}
#endif
            word>>=8;
            i+=sParamCount[op];
        }
        scan.c.i=i;scan.c.word=word;
        /* On into the next entry (or a command of its own). */
        end=scan;
        *crossed=1;
        if(!stream_next(&scan,&op,&p)){*definite=0;return 0;}   /* the rest isn't known yet */
        r=scan_op(&v,op,p);
        if(r>0)goto found;
        if(r<0)return 0;
#ifdef GX3D_LISTCENSUS
        {unsigned q;LC_HASH(op);for(q=0;q<sParamCount[op];q++)LC_HASH(p[q]);}
#endif
    }
found:
#ifdef GX3D_LISTCENSUS
    sLcFound=1;sLcN=v.n;
#endif
    if(!v.n)return 0;
    *vp=v;
    *endp=end;
    return 1;
}
/* (skip_hidden_vertices' second half) The box of *vp through the clip
 * matrix: if it's all outside one clip plane, what the vertices leave
 * behind is done instead of them, *sc moved to *endp, and 1 returned. */
static int hidden_test(const VertexScan *vp,StreamCursor *sc,const StreamCursor *endp)
{
    unsigned n=vp->n,polys,k,j,outside=0;
    unsigned mode=(s.texparam>>30)&3u;
    const int32_t *xyz=vp->xyz,*lo=vp->lo,*hi=vp->hi;
    const VertexScan *v=vp;
    int behind;

    /* Each corner through the clip matrix, before the >> 12 (S): with
     * a = S >> 12, S_v + S_w < 0 makes v + w < 0, and S_v - S_w >= 4096
     * makes v > w: outside that plane (outcode). */
    ensure_clip(&s);
    {
        /* The corner at lo, and what each edge of the box adds (exact,
         * in 64 bits). Each test is of a linear function of the corner
         * (a component, or one plus or minus w), so over the eight corners
         * its largest value is lo's with each edge's part that adds, and its
         * smallest lo's with each that takes away: the same answers as the
         * eight corners one by one, for a sixth of the work (every group is
         * tested every scene with the groups' cache: 1,500 instructions a
         * group that way, 2026-12-28). */
        int64_t base[4],edge[3][4],mx[4],mn[4];
        for(j=0;j<4;j++){
            base[j]=(int64_t)lo[0]*s.xf.a[j]+(int64_t)lo[1]*s.xf.a[4+j]+
                    (int64_t)lo[2]*s.xf.a[8+j]+s.xfTrans[j];
            mx[j]=mn[j]=base[j];
            for(k=0;k<3;k++){
                int64_t e=((int64_t)hi[k]-lo[k])*s.xf.a[k*4+j];
                edge[k][j]=e;
                if(e>0)mx[j]+=e;else mn[j]+=e;
            }
            /* Far from saturation() for every point of the box. */
            if(mx[j]>=((int64_t)1<<42)||mn[j]<=-((int64_t)1<<42))return 0;
        }
#define PLANE_MAX(a,ka,b,kb) ({int64_t m_=(a)*(int64_t)(ka)+(b)*(int64_t)(kb);unsigned q_;          \
            for(q_=0;q_<3;q_++){int64_t e_=edge[q_][ja]*(int64_t)(ka)+edge[q_][jb]*(int64_t)(kb);   \
                if(e_>0)m_+=e_;} m_;})
        {
            /* (the planes as v + g w and v - g w: g = 1, or the sun
             * shadows' reach, keep_for_shadow, with a margin for the
             * rounding) */
            const int64_t g=sShadowCapture?SHADOW_GUARD:1;
            const int64_t marginLo=sShadowCapture?-(int64_t)4096*8:0;
            const int64_t marginHi=sShadowCapture?(int64_t)4096*8:4096;
            unsigned ja,jb;
            /* all corners v + g w < marginLo: max(v + g w) < marginLo;
             * all corners v - g w >= marginHi: min(v - g w) = -max(g w - v) >= marginHi */
            ja=0;jb=3;if(PLANE_MAX(base[0],1,base[3],g)<marginLo)outside|=1u;
            if(-PLANE_MAX(base[0],-1,base[3],g)>=marginHi)outside|=2u;
            ja=1;jb=3;if(PLANE_MAX(base[1],1,base[3],g)<marginLo)outside|=4u;
            if(-PLANE_MAX(base[1],-1,base[3],g)>=marginHi)outside|=8u;
            ja=2;jb=3;if(PLANE_MAX(base[2],1,base[3],1)<0)outside|=16u;
            if(-PLANE_MAX(base[2],-1,base[3],1)>=4096)outside|=32u;
        }
#undef PLANE_MAX
        if(!outside)return 0;
        /* w <= 0 (behind the camera; a [gx3d] count): all or none. */
        behind=mn[3]<4096;
        if(behind && mx[3]>=4096)return 0;
    }
    /* Hidden: what the commands leave behind, without the vertices (each
     * command only sets state; the last one of each kind is what stays). */
    s.coord[0]=xyz[0];s.coord[1]=xyz[1];s.coord[2]=xyz[2];
    if(v->haveTexcoord){
        s.texcoord[0]=signbits(v->texcoord,16);
        s.texcoord[1]=signbits(v->texcoord>>16,16);
        if(mode==0){
            s.resolvedTexcoord[0]=s.texcoord[0];
            s.resolvedTexcoord[1]=s.texcoord[1];
        }else{
            transform_texcoords(s.texcoord,1,s.resolvedTexcoord);
        }
    }
    if(v->haveNormal){
        for(j=0;j<3;j++)s.normal[j]=signbits(v->normal>>(j*10),10)*8;
        s.normalValue=v->normal;
    }
    if(v->haveColor)s.rgb=v->color&0x7FFF;
    if(v->haveNormal||v->haveColor)s.rgbPending=v->normalLast;
    polys=polygons_of(s.primitive,n);
    sDiag.vertices+=n;
    __atomic_add_fetch(&sSkippedVertices,n,__ATOMIC_RELAXED);
    if(behind)sDiag.behind+=n;
    sDiag.polygons+=polys;
    sDiag.clipped+=polys;
    /* Its END_VTXS or BEGIN_VTXS is next; no vertex of it is kept. */
    s.nverts=0;
    *sc=*endp;
    return 1;
}
/* (the thread) The draw groups seen: by the block's hash, the group's place
 * in it and where its first vertex starts from (a relative vertex adds to
 * it). state 1: no box (another command among the vertices, or none);
 * 2: the box; 3: it ends past its block (as before: skip_hidden_worth). */
#ifdef GX3D_GROUPCENSUS
#include <stdio.h>
#include <stdlib.h>
/* (the replay's census of the vertices drawn, never in the 3DS program: by
 * the kind of draw group they're in, for compiled groups' worth, 2026-12-30)
 * 1 a known group with a box, in view; 2 one with a box seen first now;
 * 3 another command among its vertices; 4 it ends past its block; 5 no
 * record (the cache off); 6 texture coordinates from normals or vertices;
 * 0 outside any group seen by work_packets' BEGIN_VTXS. And shade()'s
 * misses that the same transformed normal and lights had given before
 * (GC_PER_SCENE=1: in the same scene). Printed at the replay's exit. */
static int sGcLast,sGcCat;
static unsigned long long sGcVerts[8],sGcOps[8][256],sGcGroups[8];
unsigned NitroPort_GcScene;
unsigned long long NitroPort_GcAll,NitroPort_GcShadeMiss,NitroPort_GcShadeWould;
#define sGcAll NitroPort_GcAll
static void gc_report(void) __attribute__((destructor));
static void gc_report(void)
{
    int c,o;
    static const char *names[8]={"no BEGIN seen","repeat, box, in view","new, box, in view","other command inside",
                                 "past its block","no record","texgen 2/3","?"};
    fprintf(stderr,"[gcensus] vertices transformed %llu\n",sGcAll);
    fprintf(stderr,"[gcensus] shade misses %llu, of them the same transformed normal and lights before %llu\n",
            NitroPort_GcShadeMiss,NitroPort_GcShadeWould);
    for(c=0;c<7;c++){
        fprintf(stderr,"[gcensus] %-22s groups %8llu vertices %9llu (%.1f%%)",names[c],sGcGroups[c],sGcVerts[c],
                sGcAll?100.0*sGcVerts[c]/sGcAll:0.0);
        for(o=0;o<256;o++)if(sGcOps[c][o])fprintf(stderr," %02x:%llu",o,sGcOps[c][o]);
        fprintf(stderr,"\n");
    }
}
#define GC_LAST(c) (sGcLast=(c))
#else
#define GC_LAST(c) ((void)0)
#endif
typedef struct GroupRec {
    uint32_t h1,h2,count,i,word,endI,endWord;
    int32_t start[3];
    uint32_t state;
    VertexScan v;
    uint32_t seen;   /* (scenes it's still drawn untested: group_skip) */
} GroupRec;
#define GROUP_SLOTS 4096u
static GroupRec sGroups[GROUP_SLOTS];
uint32_t NitroPort_Gx3dGroupStats[4];   /* (hits, looks, hidden, groups past their block) */
static unsigned sGroupSkipsScene;   /* (the vertices of the groups the cache skipped in this scene: group_scene_end) */
/* (group_skip) A group in view at its box test: tested again only every
 * this many scenes it's drawn (1: every scene, as before). PORT_GX3D_SEEN
 * (debug builds) sets it. */
int NitroPort_Gx3dSeenRetest=4;
static inline GroupRec *group_slot(uint32_t h1,uint32_t h2,uint32_t i,uint32_t word)
{
    uint32_t k=h1^(h2*31u)^(i*0x9E3779B1u)^(word*0x85EBCA6Bu);
    k^=k>>15;
    return &sGroups[k&(GROUP_SLOTS-1u)];
}
static inline int group_is(const GroupRec *g,uint32_t h1,uint32_t h2,uint32_t count,uint32_t i,uint32_t word)
{
    return g->state && g->h1==h1 && g->h2==h2 && g->count==count && g->i==i && g->word==word &&
           g->start[0]==s.coord[0] && g->start[1]==s.coord[1] && g->start[2]==s.coord[2];
}
/* Right after a BEGIN_VTXS in the block at sc->r (hashed h1, h2): as
 * skip_hidden_vertices, from the group's record (made now if there's
 * none). -1: no record to go by (as before). */
static int group_skip(StreamCursor *sc,uint32_t h1,uint32_t h2)
{
    GroupRec *g;
    StreamCursor end;
    VertexScan v;
    int definite,crossed;

    if(((s.texparam>>30)&3u)>=2u){GC_LAST(6);return 0;}
    g=group_slot(h1,h2,sc->c.i,sc->c.word);
    if(group_is(g,h1,h2,sc->c.count,sc->c.i,sc->c.word)){
        NitroPort_Gx3dGroupStats[0]++;
        if(g->state==1){GC_LAST(3);return 0;}
        if(g->state==3){GC_LAST(4);return -1;}
        GC_LAST(1);
        /* (in view at its last test: drawn without one for the next
         * NitroPort_Gx3dSeenRetest - 1 scenes. The same picture: a group
         * gone out of view is drawn to nothing, each polygon outside the
         * plane its box was; a Pokemon Center's ~310 groups a scene were
         * nearly all in view, ~1,150 instructions a test, 2026-12-30) */
        if(g->seen){g->seen--;return 0;}
        end=*sc;
        end.c.i=g->endI;end.c.word=g->endWord;
        if(hidden_test(&g->v,sc,&end)){NitroPort_Gx3dGroupStats[2]++;sGroupSkipsScene+=g->v.n;return 1;}
        if(NitroPort_Gx3dSeenRetest>1)g->seen=(uint32_t)NitroPort_Gx3dSeenRetest-1u;
        return 0;
    }
    NitroPort_Gx3dGroupStats[1]++;
    if(!hidden_scan(sc,&v,&end,&definite,&crossed)){
        if(definite && !crossed){
            g->h1=h1;g->h2=h2;g->count=sc->c.count;g->i=sc->c.i;g->word=sc->c.word;
            g->start[0]=s.coord[0];g->start[1]=s.coord[1];g->start[2]=s.coord[2];
            g->state=1;
            g->seen=0;
        }
        GC_LAST(3);
        return 0;
    }
    g->h1=h1;g->h2=h2;g->count=sc->c.count;g->i=sc->c.i;g->word=sc->c.word;
    g->start[0]=s.coord[0];g->start[1]=s.coord[1];g->start[2]=s.coord[2];
    g->seen=0;
    /* (a box only when the command that ends it is in the block: the next
     * entry, past the block's hash, may go on with more vertices) */
    if(crossed || end.r!=sc->r || end.single || !end.c.word){
        g->state=3;
        NitroPort_Gx3dGroupStats[3]++;
        GC_LAST(4);
    }else{
        g->state=2;
        GC_LAST(2);
        g->v=v;
        g->endI=end.c.i;g->endWord=end.c.word;
    }
    if(hidden_test(&v,sc,&end)){NitroPort_Gx3dGroupStats[2]++;sGroupSkipsScene+=v.n;return 1;}
    return 0;
}
/* (the thread, at each scene's SWAP_BUFFERS) The game's thread told to hash
 * the blocks or not: after 30 scenes with fewer than 256 vertices a scene
 * in groups skipped, not; then 2 scenes again in every 64 to see. (In the
 * field's recordings 1,500-5,700 a scene; a battle's few small groups kept
 * it on for nothing with a count of groups) */
/* (the [groups] line, main_3ds.c) Whether the game's thread hashes now. */
int NitroPort_Gx3dGroupsActive(void)
{
    return NitroPort_Gx3dGroupCache && __atomic_load_n(&sGroupsActive,__ATOMIC_RELAXED);
}
static void group_scene_end(void)
{
    static unsigned quiet,idle;
#ifdef GX3D_GROUPCENSUS
    { extern unsigned NitroPort_GcScene; NitroPort_GcScene++; }
#endif
    if(!NitroPort_Gx3dGroupCache)return;
    if(sGroupSkipsScene>=256u){
        quiet=0;idle=0;
        if(!sGroupsActive)__atomic_store_n(&sGroupsActive,1,__ATOMIC_RELAXED);
    }else if(sGroupsActive){
        if(++quiet>=30u){quiet=0;idle=0;__atomic_store_n(&sGroupsActive,0,__ATOMIC_RELAXED);}
    }else if(++idle>=62u){
        idle=0;quiet=28u;   /* (two scenes to see) */
        __atomic_store_n(&sGroupsActive,1,__ATOMIC_RELAXED);
    }
    sGroupSkipsScene=0;
}
static int skip_hidden_vertices_look(StreamCursor *sc)
{
    VertexScan v;
    StreamCursor end;
    int definite,crossed;

    /* Texture coordinates from normals or vertices: done as usual. */
    if(((s.texparam>>30)&3u)>=2u)return 0;
    if(!hidden_scan(sc,&v,&end,&definite,&crossed))return 0;
    return hidden_test(&v,sc,&end);
}

/* Whether to look a list over at all (skip_hidden_vertices). The look is
 * a second pass over the list's commands, as costly as most of what a
 * hidden list saves; where lists are mostly in view (the title's Kyurem)
 * looking at every one cost more than it saved. A scene's lists come in
 * the same order scene after scene: a list is looked at when the one in
 * its place was hidden the scene before, and every list once in 16 scenes
 * (a list that has just gone out of view). Either way the scene is the
 * same: a hidden list's polygons make no triangles. */
#define HIDDEN_LISTS 4096u
static uint8_t sHiddenLast[HIDDEN_LISTS / 8u];   /* (bit: the list in this place was hidden) */
int NitroPort_Gx3dHiddenAlwaysLook;   /* (the replay's comparison: look at every list) */
static inline int skip_hidden_worth(void)
{
    unsigned k=sListOrdinal;
    if(NitroPort_Gx3dHiddenAlwaysLook || k>=HIDDEN_LISTS)return 1;
    return (sHiddenLast[k>>3]>>(k&7u))&1u || ((k+sListScenes)&15u)==0u;
}
static inline int skip_hidden_noted(int skipped)
{
    unsigned k=sListOrdinal;
    if(k<HIDDEN_LISTS){
        if(skipped)sHiddenLast[k>>3]|=(uint8_t)(1u<<(k&7u));
        else sHiddenLast[k>>3]&=(uint8_t)~(1u<<(k&7u));
    }
    return skipped;
}

/* Where the worker goes on after a skip that ended in a later entry: in
 * the block of packets there, from (sResumeI, sResumeWord). */
static int sResume;
static uint32_t sResumeI,sResumeWord;

/* A block of whole packets of a scene that's kept (the ring entry at r,
 * up to `end` written), from command word i / the rest of the current one
 * `word`: as work_op would do each command, with what's in nearly every
 * vertex (TEXCOORD, NORMAL, COLOR, the VTX commands) done here, one branch
 * away; a command word's commands after its last non-NOP are NOPs, and
 * aren't looked at. After a BEGIN_VTXS, vertices all out of the view are
 * passed over (skip_hidden_vertices), maybe into later entries: returns
 * the entry to go on with. */
static uint32_t work_packets(uint32_t r,uint32_t end,uint32_t i,uint32_t word)
{
    const uint32_t *w=&sRing[(r+2u)&RING_MASK];
    uint32_t count=sRing[(r+1u)&RING_MASK];
    uint32_t gh1=0,gh2=0;
    int groups=NitroPort_Gx3dGroupCache && packet_hash_of(r,&gh1,&gh2);
    for(;;){
        if(!word){
            if(i>=count)break;
            word=w[i++];
            continue;
        }
        {
            unsigned o=word&255u;
            const uint32_t *p=&w[i];
            word>>=8;
#ifdef GX3D_GROUPCENSUS
            if(o>=0x23u && o<=0x28u)sGcVerts[sGcCat]++;
            else if(o==0x41u){sGcOps[sGcCat][o]++;sGcCat=0;}
            else if(o!=0x40u && o)sGcOps[sGcCat][o]++;
#endif
            switch(o){
            case 0x00:break;
            case 0x20:s.rgb=p[0]&0x7FFF;s.rgbPending=0;i++;break;
            case 0x21:{
                int j;
                for(j=0;j<3;j++)s.normal[j]=signbits(p[0]>>(j*10),10)*8;
                s.normalValue=p[0];s.rgbPending=1;
                if(((s.texparam>>30)&3u)==2u)transform_texcoords(s.normal,2,s.resolvedTexcoord);
                i++;
                break;
            }
            case 0x22:{
                unsigned mode=(s.texparam>>30)&3u;
                s.texcoord[0]=signbits(p[0],16);
                s.texcoord[1]=signbits(p[0]>>16,16);
                if(mode==0){
                    s.resolvedTexcoord[0]=s.texcoord[0];
                    s.resolvedTexcoord[1]=s.texcoord[1];
                }else if(mode==1){
                    transform_texcoords(s.texcoord,1,s.resolvedTexcoord);
                }
                i++;
                break;
            }
            case 0x23:
                s.coord[0]=signbits(p[0],16);s.coord[1]=signbits(p[0]>>16,16);s.coord[2]=signbits(p[1],16);
                submit_vertex();i+=2;break;
            case 0x24:
                s.coord[0]=signbits(p[0],10)*64;s.coord[1]=signbits(p[0]>>10,10)*64;
                s.coord[2]=signbits(p[0]>>20,10)*64;
                submit_vertex();i++;break;
            case 0x25:s.coord[0]=signbits(p[0],16);s.coord[1]=signbits(p[0]>>16,16);submit_vertex();i++;break;
            case 0x26:s.coord[0]=signbits(p[0],16);s.coord[2]=signbits(p[0]>>16,16);submit_vertex();i++;break;
            case 0x27:s.coord[1]=signbits(p[0],16);s.coord[2]=signbits(p[0]>>16,16);submit_vertex();i++;break;
            case 0x28:
                s.coord[0]+=signbits(p[0],10);s.coord[1]+=signbits(p[0]>>10,10);s.coord[2]+=signbits(p[0]>>20,10);
                submit_vertex();i++;break;
            case 0x40:{
                StreamCursor sc;
                work_op(o,p,0);
                i++;
                sc.r=r;sc.end=end;sc.single=0;
                sc.c.w=w;sc.c.count=count;sc.c.i=i;sc.c.word=word;
                sListOrdinal++;
#ifdef GX3D_LISTCENSUS
                NitroPort_LcGroups++;
#endif
                {
#ifdef GX3D_GROUPCENSUS
                    sGcLast=5;
#endif
                    int skipped=groups?group_skip(&sc,gh1,gh2):-1;
                    if(skipped<0)skipped=skip_hidden_worth() && skip_hidden_noted(skip_hidden_vertices(&sc));
                    else skip_hidden_noted(skipped);
#ifdef GX3D_GROUPCENSUS
                    sGcCat=skipped?0:sGcLast;
                    if(!skipped)sGcGroups[sGcCat]++;
#endif
                    if(!skipped)break;
                }
                {
                    if(sc.r!=r){
                        /* Ended in a later entry: go on there; in a block
                         * of packets where it stopped, a command of its own
                         * from the start unless it was taken already. */
                        if(sc.single)return sc.r;
                        if((sRing[sc.r&RING_MASK]&255u)!=OP_PACKETS)
                            return sc.r+entry_length(&sRing[sc.r&RING_MASK]);
                        sResume=1;
                        sResumeI=sc.c.i;
                        sResumeWord=sc.c.word;
                        return sc.r;
                    }
                    i=sc.c.i;word=sc.c.word;
                }
                break;
            }
            case 0x70:case 0x71:case 0x72:
                /* Tests are the game's (the shadow's) only. */
                i+=sParamCount[o];break;
            default:
                work_op(o,p,0);
                i+=sParamCount[o];
                break;
            }
        }
    }
    return r+2u+count;
}
/* The ring entry at r (up to `end` written): returns the entry to go on
 * with (usually the next). */
static uint32_t work(uint32_t r,uint32_t end)
{
    const uint32_t *entry=&sRing[r&RING_MASK];
    uint32_t header=entry[0];
    unsigned op=header&255u;
    int skip=(header&RING_SKIP)?((header&RING_SAME)?2:1):0;
    if(op==OP_PACKETS && !skip){
        uint32_t i=0,word=0;
        if(sResume){i=sResumeI;word=sResumeWord;sResume=0;}
        return work_packets(r,end,i,word);
    }
    sResume=0;
    if(op==OP_PACKETS){
        uint32_t count=entry[1], i=0;
        const uint32_t *w=entry+2;
        while(i<count){
            uint32_t word=w[i++];
            int k;
            for(k=0;k<4;k++){
                unsigned o=(word>>(k*8))&255u;
                /* Tests are the game's (the shadow's) only. */
                if(o && (o<0x70u || o>0x72u))work_op(o,&w[i],skip);
                i+=sParamCount[o];
            }
        }
        return r+2u+count;
    }
    work_op(op,entry+1,skip);
    return r+1u+((header>>8)&255u);
}
/* (the second stage, pipelined) execute's SWAP_BUFFERS, its scene's part:
 * the header the geometry thread took (stageb_queue_swap), the scene
 * published, the next one begun, the SWAP counted done. */
static void stageb_finish_scene(const SwapJob *j)
{
    int next=-1;
    uint32_t serial=0;
    NitroGx3dScene *scene=&sScenes[sBuilding];
    scene->swap_param=j->param;
    scene->serial=sSerial+1;
    scene->screen_width=j->width;
    scene->screen_height=j->height;
    memcpy(scene->projection,j->projection,sizeof(scene->projection));
    scene->stamp=j->stamp;
    scene->swap_seq=j->seq;
    scene->disp3dcnt=j->disp3d;
    memcpy(scene->regs3d,j->regs3d,NITRO_GX3D_REGS_SIZE);
    memcpy(scene->bg_ofs,j->bgOfs,sizeof(scene->bg_ofs));
    scene->stamp_before=scene->stamp;
    scene->swap_seq_before=scene->swap_seq;
    NitroPort_MailboxTag(&sMailbox,sSwapsDone+1u);
    memcpy(sLastBgOfs,scene->bg_ofs,sizeof(sLastBgOfs));
    sLastStamp=scene->stamp;
    sLastSeq=scene->swap_seq;
    sLastWidth=scene->screen_width;sLastHeight=scene->screen_height;
    sLastBgOfsValid=1;
    sSameChain=0;
    if(NitroPort_MailboxPublish(&sMailbox,&next,&serial)){
        sSameChain=1;
        sDisplayed=sBuilding;
        sBuilding=(unsigned)next;
        sSerial=serial;
        sScenes[sBuilding].count=0;
        sScenes[sBuilding].shadow_count=0;
        sScenes[sBuilding].dropped=0;gpu_reset_scene(&sScenes[sBuilding]);
        NitroPort_Gx3dScenePublished();
    }else{
        scene->count=0;scene->shadow_count=0;scene->dropped++;gpu_reset_scene(scene);
    }
    s.frameVertices=0;s.framePolygons=0;
    __atomic_store_n(&sSwapsDone,sSwapsDone+1u,__ATOMIC_RELEASE);
}
/* (the second stage, pipelined) work_op's scene left out, its scene's part. */
static void stageb_skip_scene(const SwapJob *j)
{
    if(j->skip==2 && sThreaded && sSameChain){
        uint32_t g=sSameGen;
        __atomic_store_n(&sSameGen,g+1u,__ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        __atomic_store_n(&sSameSerial,sSerial,__ATOMIC_RELAXED);
        __atomic_store_n(&sSameStamp,j->stamp,__ATOMIC_RELAXED);
        __atomic_store_n(&sSameSeq,j->seq,__ATOMIC_RELAXED);
        __atomic_store_n(&sSameGen,g+2u,__ATOMIC_RELEASE);
        if(sLastBgOfsValid){
            memcpy(sLastBgOfs,j->bgOfs,sizeof(sLastBgOfs));
            sLastStamp=j->stamp;
            sLastSeq=j->seq;
        }
    }
    if(j->skip!=2)sSameChain=0;
    sScenes[sBuilding].count=0;
    sScenes[sBuilding].shadow_count=0;
    sScenes[sBuilding].dropped=0;gpu_reset_scene(&sScenes[sBuilding]);
    s.frameVertices=0;s.framePolygons=0;
    __atomic_store_n(&sSwapsSkipped,sSwapsSkipped+1u,__ATOMIC_RELAXED);
    __atomic_store_n(&sSwapsDone,sSwapsDone+1u,__ATOMIC_RELEASE);
}
void NitroPort_Gx3dThreadMain(const volatile int *running)
{
    uint32_t r=__atomic_load_n(&sRingRead,__ATOMIC_SEQ_CST);
    for(;;){
        uint32_t w=__atomic_load_n(&sRingWrite,__ATOMIC_SEQ_CST), stored=r;
        uint64_t start;
        if(r==w){
            if(!*running)break;
            __atomic_store_n(&sWorkerSleeping,1,__ATOMIC_SEQ_CST);
            NITRO_WHERE(1,"geometry: idle (ring empty)");
            if(__atomic_load_n(&sRingWrite,__ATOMIC_SEQ_CST)==r && *running)
                sOps.wait_worker(sOps.context);
            NITRO_WHERE(1,"geometry: working");
            __atomic_store_n(&sWorkerSleeping,0,__ATOMIC_SEQ_CST);
            continue;
        }
        start=sOps.ticks?sOps.ticks(sOps.context):0;
        while(r!=w){
            uint32_t header=sRing[r&RING_MASK];
            if(header==RING_PAD){r=(r|RING_MASK)+1u;continue;}
            r=work(r,w);
            if(r-stored>=4096u){
                /* Room for the game as soon as there is some. */
                stored=r;
                __atomic_store_n(&sRingRead,r,__ATOMIC_SEQ_CST);
                if(__atomic_load_n(&sProducerWaiting,__ATOMIC_SEQ_CST) &&
                   __atomic_exchange_n(&sProducerWaiting,0,__ATOMIC_SEQ_CST))
                    sOps.wake_producer(sOps.context);
            }
        }
        __atomic_store_n(&sRingRead,r,__ATOMIC_SEQ_CST);
        if(sOps.ticks){
            uint64_t took=sOps.ticks(sOps.context)-start;
            __atomic_store_n(&sWorkerBusy,sWorkerBusy+took,__ATOMIC_RELAXED);
            if(took>__atomic_load_n(&sWorkerLongest,__ATOMIC_RELAXED))
                __atomic_store_n(&sWorkerLongest,took,__ATOMIC_RELAXED);
        }
        __atomic_store_n(&sWorkerWakeups,sWorkerWakeups+1u,__ATOMIC_RELAXED);
        if(__atomic_load_n(&sProducerWaiting,__ATOMIC_SEQ_CST) &&
           __atomic_exchange_n(&sProducerWaiting,0,__ATOMIC_SEQ_CST))
            sOps.wake_producer(sOps.context);
    }
}
static void initialize(void);
void NitroPort_Gx3dStartThread(const NitroGx3dThreadOps *ops)
{
    initialize();
    if(sThreaded)return;
    sOps=*ops;
    {
        unsigned op;
        for(op=0x10u;op<=0x1cu;op++)sShadowOps[op]=1u;
        for(op=0x70u;op<=0x72u;op++)sShadowOps[op]=2u;
        sShadowOps[0x60]=8u;   /* the viewport: its width (a wide view) */
        sShadowOps[0x50]=4u;
    }
    sShadow=s;
    sResults=&sShadow;
    sThreaded=1;
}
void NitroPort_Gx3dStopThread(void)
{
    if(!sThreaded)return;
    drain();
    stageb_drain();
    sThreaded=0;
    sResults=&s;    /* the same matrices as the shadow's */
    sSkipScene=0;
    refresh_status(&s);
}
void NitroPort_Gx3dFlush(void)
{
    if(sThreaded && sWriteLocal!=sWritePublished)publish();
}
int NitroPort_Gx3dEarlierSceneUnread(void)
{
    uint32_t last,unread;
    if(!sThreaded)return 0;      /* scenes are read before the game goes on */
    last=sSwapsQueued;           /* the game's newest SWAP_BUFFERS */
    if(last==0)return 0;
    /* The thread hasn't got to the one before it yet. */
    if(__atomic_load_n(&sSwapsDone,__ATOMIC_ACQUIRE)+1u<last)return 1;
    unread=NitroPort_MailboxUnread(&sMailbox);
    return unread!=0 && unread<last;
}
void NitroPort_Gx3dThreadWakeups(uint32_t *wakeups,uint64_t *longest)
{
    if(wakeups)*wakeups=__atomic_load_n(&sWorkerWakeups,__ATOMIC_RELAXED);
    if(longest)*longest=__atomic_exchange_n(&sWorkerLongest,0,__ATOMIC_RELAXED);
}
void NitroPort_Gx3dThreadWork(uint64_t *swapTicks,uint32_t *vertices,uint32_t *polygons,uint32_t *skipped)
{
    if(skipped)*skipped=__atomic_load_n(&sSkippedVertices,__ATOMIC_RELAXED);
    if(swapTicks)*swapTicks=__atomic_load_n(&sSwapTicks,__ATOMIC_RELAXED);
    /* (the [gx3d] line's counts so far too: read as they are, for a log) */
    if(vertices)*vertices=__atomic_load_n(&sTotalVertices,__ATOMIC_RELAXED)+*(volatile unsigned *)&sDiag.vertices;
    if(polygons)*polygons=__atomic_load_n(&sTotalPolygons,__ATOMIC_RELAXED)+*(volatile unsigned *)&sDiag.polygons;
}
uint32_t NitroPort_Gx3dSameScenesLeftOut(void)
{
    return sSameLeftOut;   /* (the game's thread's own) */
}
int NitroPort_Gx3dSameAs(uint32_t serial,uint32_t *stamp,uint32_t *swapSeq)
{
    int tries;
    for(tries=0;tries<8;tries++){
        uint32_t g=__atomic_load_n(&sSameGen,__ATOMIC_ACQUIRE),sr,st,sq;
        if(g==0u)return 0;   /* (none yet) */
        if(g&1u)continue;
        sr=__atomic_load_n(&sSameSerial,__ATOMIC_RELAXED);
        st=__atomic_load_n(&sSameStamp,__ATOMIC_RELAXED);
        sq=__atomic_load_n(&sSameSeq,__ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if(__atomic_load_n(&sSameGen,__ATOMIC_ACQUIRE)!=g)continue;
        if(sr!=serial)return 0;
        if(stamp)*stamp=st;
        if(swapSeq)*swapSeq=sq;
        return 1;
    }
    return 0;
}
void NitroPort_Gx3dThreadStats(uint64_t *busy,uint32_t *scenes,uint32_t *skipped)
{
    if(busy)*busy=__atomic_load_n(&sWorkerBusy,__ATOMIC_RELAXED);
    if(scenes)*scenes=__atomic_load_n(&sSwapsDone,__ATOMIC_ACQUIRE);
    if(skipped)*skipped=__atomic_load_n(&sSwapsSkipped,__ATOMIC_RELAXED);
}

/* ------------------------------------------------- the game's side */
void NitroPort_Gx3dSetRecorder(NitroGx3dRecorder recorder){sRecorder=recorder;}
void NitroPort_Gx3dSetView(int screenWidth,int screenHeight)
{
    uint32_t p;
    initialize();
    if(screenWidth<=0||screenWidth>1024)screenWidth=256;
    if(screenHeight<=0||screenHeight>1024)screenHeight=192;
    p=(uint32_t)screenWidth|((uint32_t)screenHeight<<16);
    sWideWidth=screenWidth;sWideHeight=screenHeight;
    if(sResults->wideDen==(screenWidth==256?1:screenWidth) && sResults->wideNum==(screenWidth==256?1:256) &&
       sResults->tallDen==(screenHeight==192?1:screenHeight) && sResults->tallNum==(screenHeight==192?1:192))
        return;   /* (as it is) */
    /* The shadow now (the game's box tests); the thread at this point of
     * its stream. */
    set_wide_view(sResults,screenWidth,screenHeight);
    if(sThreaded)enqueue(OP_WIDE_VIEW,&p,1,0);
    else if(sResults!=&s)set_wide_view(&s,screenWidth,screenHeight);
}
void NitroPort_Gx3dStereoFlat(int on)
{
    uint32_t p=on!=0;
    initialize();
    if(sThreaded)enqueue(OP_STEREO_FLAT,&p,1,0);
    else s.stereoFlat=p?NITRO_GX3D_ATTR_STEREO_FLAT:0u;
}
void NitroPort_Gx3dRequestWideView(int screenWidth)
{
    __atomic_store_n(&sWideWant,screenWidth,__ATOMIC_RELAXED);
}
int NitroPort_Gx3dWideViewWanted(void)
{
    return __atomic_load_n(&sWideWant,__ATOMIC_RELAXED);
}
void NitroPort_Gx3dSetWideView(int screenWidth)
{
    NitroPort_Gx3dSetView(screenWidth,192);
}
#define RECORD(type,words,count) do{if(sRecorder)sRecorder((type),(words),(count));}while(0)
/* A decoded command: done here, or handed to the geometry thread. */
/* The engine's own time per SWAP_BUFFERS on the game thread (the scene's
 * build: its mid scene, publish and draw), in ms, cumulative: the [perf]
 * line's scene split. */
double NitroPort_Gx3dSwapMs(void)
{
    return NitroPortPlatform_TicksToMs(__atomic_load_n(&sSwapTicksOwn,__ATOMIC_RELAXED));
}
static void run(unsigned op,const uint32_t *p)
{
    if(sThreaded)produce(op,p);
    else execute(op,p);
}
void NitroPort_Gx3dClearStackError(void)
{
    RECORD(4,NULL,0);
    initialize();
    sResults->stackError=0;
    sResults->pjLevel=0;
    if(sThreaded)enqueue(OP_CLEAR_STACK_ERROR,NULL,0,0);
    refresh_status(sResults);
}

/* A command trace (NitroPort_Gx3dTrace): the next N traced commands are
 * logged with the engine's state, for chasing matrix drift. */
void NitroPort_Gx3dTrace(unsigned n)
{
    sTraceLeft=(int)n;
    sRawLeft=(int)n*4;   /* the raw stream around the traced commands */
    sRbLeft=48;          /* and the next read-backs, for comparison */
}
void NitroPort_Gx3dReset(void)
{
    stageb_drain();
    RECORD(7,NULL,0);
    drain();
    memset(&s,0,sizeof(s));memset(sScenes,0,sizeof(sScenes));
    shadow_store_attach();
    gpu_store_attach();
    memset(&sDec,0,sizeof(sDec));
    sLightCache.dirty=1;
    forget_normals();
    make_products();
    NitroPort_MailboxInit(&sMailbox);
    sBuilding=0;sDisplayed=1;sSerial=0;
    sGpuRun=0;sGpuRunOpen=0;
    sRecCount[0]=sRecCount[1]=0;sRecBeforeValid=0;sMidOk[0]=sMidOk[1]=sMidOk[2]=0;sDest=NULL;sReplaying=0;
    sPrevMotionValid=0;
    identity(&s.proj);identity(&s.pos);identity(&s.vec);identity(&s.tex);
    s.posSlot=-1;   /* (the position matrix from no slot: ensure_clip's cache) */
    set_wide_view(&s,sWideWidth,sWideHeight);   /* (kept across resets) */
    s.viewport[0]=0;s.viewport[1]=0;s.viewport[2]=255;s.viewport[3]=191;
    s.rgb=0x7fff;s.diffuse=0x7fff;s.attr=(3u<<6)|(31u<<16);
    s.pendingAttr=s.attr;
    s.boxVisible=1;s.ready=1;
    s.clipDirty=1;
    {
        int i;
        for(i=0;i<4;i++)s.lightHalf[i][2]=-4096/2; /* light vectors (0,0,0) */
    }
    sShadow=s;
    sSkipScene=0;
    refresh_status(sResults);
}
static void initialize(void){if(!s.ready)NitroPort_Gx3dReset();}
static void direct_write(int opcode,uint32_t value)
{
    int needed;
    if(sRecorder){uint32_t rec[2]={(uint32_t)opcode,value};sRecorder(3,rec,2);}
    initialize();
    if(sDec.directNeed && sDec.directOpcode==opcode){
        sDec.directParams[sDec.directUsed++]=value;
        if(sDec.directUsed>=sDec.directNeed){
            run((unsigned)opcode,sDec.directParams);
            shadow_apply((unsigned)opcode,sDec.directParams);
            sDec.directNeed=0;sDec.directUsed=0;
        }
        return;
    }
    if(sDec.directNeed){sDec.directNeed=0;sDec.directUsed=0;} /* incorrect partial stream */
    needed=param_count((unsigned)opcode);
    if(!needed){
        run((unsigned)opcode,sDec.directParams);
        shadow_apply((unsigned)opcode,sDec.directParams);
        return;
    }
    sDec.directOpcode=opcode;sDec.directNeed=needed;sDec.directUsed=0;
    sDec.directParams[sDec.directUsed++]=value;
    if(sDec.directUsed>=needed){
        run((unsigned)opcode,sDec.directParams);
        shadow_apply((unsigned)opcode,sDec.directParams);
        sDec.directNeed=0;sDec.directUsed=0;
    }
}
/* After a command: the next command of the packed word that needs
 * parameters (running those that don't), or none left. */
static void next_packed(void)
{
    while(sDec.packedIndex<4){
        unsigned op=sDec.packed[sDec.packedIndex];
        int need=param_count(op);
        if(need){sDec.need=need;sDec.used=0;return;}
        run(op,sDec.params);
        shadow_apply(op,sDec.params);
        sDec.packedIndex++;
    }
    sDec.packedIndex=0;sDec.packedCount=0;sDec.need=0;sDec.used=0;
}
/* Words written to GXFIFO: packed command words (up to four commands),
 * each followed by its commands' parameters. A command's parameters may
 * arrive in several calls (DMA bursts). */
static void fifo_words(const uint32_t *words,size_t count)
{
    RECORD(1,words,count);
    initialize();
    if(sRawLeft>0){
        size_t i,n=count<(size_t)sRawLeft?count:(size_t)sRawLeft;
        for(i=0;i<n;i++){
            if(words[i]!=0u)NitroPort_Log("[gxraw] %08lx",(unsigned long)words[i]);
        }
        sRawLeft-=(int)n;
    }
    while(count){
        /* The usual case: no command half-collected, no geometry thread, and
         * a whole packed word here with every parameter of its commands.
         * They run straight from the stream (no decoder state, no shadow:
         * there's none without the thread), which is what next_packed
         * does for them one call at a time. A command 0 (NOP) is nothing. */
        if(sDec.need==0 && !sThreaded){
            uint32_t word=words[0];
            unsigned o0=word&255u,o1=(word>>8)&255u,o2=(word>>16)&255u,o3=word>>24;
            size_t total=1u+sParamCount[o0]+sParamCount[o1]+sParamCount[o2]+sParamCount[o3];
            if(total<=count){
                const uint32_t *p=words+1;
                for(;word;word>>=8){
                    unsigned op=word&255u;
                    if(op){execute(op,p);p+=sParamCount[op];}
                }
                words+=total;count-=total;
                continue;
            }
        }
        if(sDec.need>0){
            unsigned op=sDec.packed[sDec.packedIndex];
            size_t take=(size_t)(sDec.need-sDec.used);
            if(sDec.used==0 && count>=take){
                /* All of them here: straight from the stream. */
                run(op,words);
                shadow_apply(op,words);
            }else{
                if(take>count)take=count;
                memcpy(&sDec.params[sDec.used],words,take*sizeof(*words));
                sDec.used+=(int)take;
                words+=take;count-=take;
                if(sDec.used<sDec.need)return;
                run(op,sDec.params);
                shadow_apply(op,sDec.params);
                take=0;
            }
            words+=take;count-=take;
            sDec.packedIndex++;sDec.need=0;sDec.used=0;
            next_packed();
        }else{
            uint32_t word;
            if(sThreaded){
                /* Whole packets go to the thread as they are. */
                int swapped;
                size_t n=scan_packets(words,count,&swapped);
                if(n){
                    if(swapped)swap_noted();
                    enqueue_packets(words,(uint32_t)n,sSkipScene?RING_SKIP|(sSkipSame?RING_SAME:0u):0u);
                    words+=n;count-=n;
                    if(swapped)swap_queued();
                    continue;
                }
            }
            word=*words++;
            count--;
            sDec.packed[0]=(uint8_t)word;sDec.packed[1]=(uint8_t)(word>>8);
            sDec.packed[2]=(uint8_t)(word>>16);sDec.packed[3]=(uint8_t)(word>>24);
            sDec.packedCount=4;sDec.packedIndex=0;
            next_packed();
        }
    }
}
/* ------------------------------------------- a display list cut to a slab
 *
 * NitroPort_Gx3dTrimList: a model's shape's display list with only the
 * polygons that reach into a slab of its coordinates (lo <= x, y or z <=
 * hi), made once (Route 206's river, mirrored past the scenery: a strip of
 * the map by the border, not the whole map, each scene). Its lists of
 * triangles and quads are looked through polygon by polygon (a strip
 * whole): one with no vertex in the slab is left out, and what it leaves
 * behind goes instead: its last TEXCOORD, NORMAL and COLOR, in their order,
 * before the next command kept; the next vertex kept, if it's one relative
 * to the one before, as its own coordinates (VTX_16); and before the
 * list's BEGIN_VTXS or END_VTXS, its last coordinates as a vertex alone
 * (no polygon: the list's polygons are whole). The polygons kept are drawn
 * the same, bit for bit. */
typedef struct DlGroup {
    uint32_t begin, end;          /* its commands: ops[begin..end) */
    int32_t lo[3], hi[3];
    uint32_t texcoord, normal, color, vertices;
    uint8_t haveTexcoord, haveNormal, haveColor, normalLast;
} DlGroup;
typedef struct DlInfo {
    uint32_t nops, ngroups;
    uint32_t *ops;                /* op | (its parameters' word index << 8) */
    int32_t (*xyz)[3];            /* the coordinates after each command */
    DlGroup *groups;
} DlInfo;

static void dl_free(DlInfo *info)
{
    if(info){free(info->ops);free(info->xyz);free(info->groups);free(info);}
}
static int dl_s16(const int32_t xyz[3])
{
    return xyz[0]>=-32768 && xyz[0]<=32767 && xyz[1]>=-32768 && xyz[1]<=32767 &&
           xyz[2]>=-32768 && xyz[2]<=32767;
}
static int dl_add_group(DlInfo *info,uint32_t *cap,const DlGroup *g)
{
    if(info->ngroups>=*cap){
        DlGroup *more=realloc(info->groups,(*cap*=2)*sizeof(*more));
        if(!more)return 0;
        info->groups=more;
    }
    info->groups[info->ngroups++]=*g;
    return 1;
}
/* A list's commands and its groups of polygons (perGroup polygons each);
 * NULL if it isn't whole packets, or there's no room. */
static DlInfo *dl_survey(const uint32_t *w,uint32_t n,uint32_t perGroup)
{
    DlInfo *info=calloc(1,sizeof(*info));
    uint32_t i=0,cap=n+4u,k,o,groupCap=16;
    int32_t xyz[3]={0,0,0};
    int known=0;
    if(!info)return NULL;
    info->ops=malloc(cap*sizeof(*info->ops));
    info->groups=malloc(groupCap*sizeof(*info->groups));
    if(!info->ops || !info->groups){dl_free(info);return NULL;}
    while(i<n){
        uint32_t word=w[i++],params=i;
        for(k=0;k<4;k++){
            unsigned op=(word>>(k*8))&255u;
            if(!op)continue;
            if(params+sParamCount[op]>n || info->nops>=cap){dl_free(info);return NULL;}
            info->ops[info->nops++]=op|(params<<8);
            params+=sParamCount[op];
        }
        i=params;
    }
    info->xyz=malloc((info->nops?info->nops:1u)*sizeof(*info->xyz));
    if(!info->xyz){dl_free(info);return NULL;}
    /* The coordinates after each command. */
    for(o=0;o<info->nops;o++){
        unsigned op=info->ops[o]&255u;
        if(op>=0x23u && op<=0x28u)vertex_coords(op,&w[info->ops[o]>>8],xyz);
        info->xyz[o][0]=xyz[0];info->xyz[o][1]=xyz[1];info->xyz[o][2]=xyz[2];
    }
    /* Its lists of vertices (after a BEGIN_VTXS: nothing but vertices,
     * TEXCOORD, NORMAL, COLOR, then BEGIN_VTXS or END_VTXS in this list),
     * in groups. */
    for(o=0;o<info->nops;o++){
        unsigned op=info->ops[o]&255u;
        uint32_t e,per,count=0,ok=1;
        if(op>=0x23u && op<=0x24u)known=1;
        if(op!=0x40u)continue;
        per=(w[info->ops[o]>>8]&3u)==0?3u:(w[info->ops[o]>>8]&3u)==1?4u:0u;
        for(e=o+1;e<info->nops;e++){
            unsigned q=info->ops[e]&255u;
            if(q>=0x23u && q<=0x28u){
                if(q<=0x24u)known=1;
                else if(!known)ok=0;
                if(!dl_s16(info->xyz[e]))ok=0;
                count++;
            }else if(q<0x20u || q>0x22u){
                break;
            }
        }
        if(ok && count && e<info->nops && ((info->ops[e]&255u)==0x40u || (info->ops[e]&255u)==0x41u)){
            DlGroup g;
            uint32_t q,inGroup=0,limit=per?per*perGroup:0xFFFFFFFFu;
            memset(&g,0,sizeof(g));
            g.begin=o+1;
            for(q=o+1;q<e;q++){
                unsigned c=info->ops[q]&255u;
                const uint32_t *pp=&w[info->ops[q]>>8];
                if(c>=0x23u && c<=0x28u){
                    const int32_t *v=info->xyz[q];
                    int j;
                    if(!g.vertices){
                        for(j=0;j<3;j++)g.lo[j]=g.hi[j]=v[j];
                    }else{
                        for(j=0;j<3;j++){if(v[j]<g.lo[j])g.lo[j]=v[j];if(v[j]>g.hi[j])g.hi[j]=v[j];}
                    }
                    g.vertices++;
                    if(++inGroup==limit){
                        g.end=q+1;
                        if(!dl_add_group(info,&groupCap,&g)){dl_free(info);return NULL;}
                        memset(&g,0,sizeof(g));
                        g.begin=q+1;
                        inGroup=0;
                    }
                }else if(c==0x22u){g.texcoord=pp[0];g.haveTexcoord=1;}
                else if(c==0x21u){g.normal=pp[0];g.haveNormal=1;g.normalLast=1;}
                else{g.color=pp[0];g.haveColor=1;g.normalLast=0;}
            }
            if(g.vertices){
                g.end=e;
                if(!dl_add_group(info,&groupCap,&g)){dl_free(info);return NULL;}
            }
        }
        o=e-1;
    }
    return info;
}
/* Commands into a buffer, packed as the DS has them (up to four to a word). */
typedef struct DlWriter {
    uint32_t *out;
    uint32_t cap, n, header;   /* room, words written, the packed word being filled (index) */
    unsigned slots;            /* commands in it */
    int full;
} DlWriter;
static void dl_put(DlWriter *wr,unsigned op,const uint32_t *p)
{
    unsigned k,np=sParamCount[op];
    if(wr->slots==0 || wr->slots==4){
        if(wr->n+1u+np>wr->cap){wr->full=1;return;}
        wr->header=wr->n++;
        wr->out[wr->header]=0;
        wr->slots=0;
    }else if(wr->n+np>wr->cap){
        wr->full=1;
        return;
    }
    wr->out[wr->header]|=(uint32_t)op<<(wr->slots*8);
    wr->slots++;
    for(k=0;k<np;k++)wr->out[wr->n++]=p[k];
}
/* What left-out groups leave behind, still to send. */
typedef struct DlOwed {
    uint32_t texcoord, normal, color;
    uint8_t texcoordOwed, normalOwed, colorOwed, normalLast, coordOwed;
    int32_t xyz[3];
} DlOwed;
static void dl_owe(DlOwed *ow,const DlGroup *g,const int32_t last[3])
{
    if(g->haveTexcoord){ow->texcoord=g->texcoord;ow->texcoordOwed=1;}
    if(g->haveNormal){ow->normal=g->normal;ow->normalOwed=1;}
    if(g->haveColor){ow->color=g->color;ow->colorOwed=1;}
    if(g->haveNormal && g->haveColor)ow->normalLast=g->normalLast;
    else if(g->haveNormal)ow->normalLast=1;
    else if(g->haveColor)ow->normalLast=0;
    ow->coordOwed=1;
    ow->xyz[0]=last[0];ow->xyz[1]=last[1];ow->xyz[2]=last[2];
}
static void dl_pay_state(DlWriter *wr,DlOwed *ow)
{
    if(ow->texcoordOwed)dl_put(wr,0x22u,&ow->texcoord);
    if(ow->normalOwed && ow->colorOwed){
        if(ow->normalLast){dl_put(wr,0x20u,&ow->color);dl_put(wr,0x21u,&ow->normal);}
        else{dl_put(wr,0x21u,&ow->normal);dl_put(wr,0x20u,&ow->color);}
    }else if(ow->normalOwed){
        dl_put(wr,0x21u,&ow->normal);
    }else if(ow->colorOwed){
        dl_put(wr,0x20u,&ow->color);
    }
    ow->texcoordOwed=ow->normalOwed=ow->colorOwed=0;
}
static void dl_vtx16(DlWriter *wr,const int32_t xyz[3])
{
    uint32_t v[2];
    v[0]=((uint32_t)xyz[0]&0xFFFFu)|((uint32_t)xyz[1]<<16);
    v[1]=(uint32_t)xyz[2]&0xFFFFu;
    dl_put(wr,0x23u,v);
}
/* (a group kept: reaching into lo..hi on each axis, or for those in
 * `starts`, starting there, lo <= its lowest < hi (each polygon in one of
 * two lists cut side by side); for those in `outside` too, starting
 * anywhere but there) */
static int dl_group_kept(const DlGroup *grp,const int32_t lo[3],const int32_t hi[3],unsigned starts,unsigned outside)
{
    int a;
    for(a=0;a<3;a++){
        if(starts&(1u<<a)){
            int in=grp->lo[a]>=lo[a] && grp->lo[a]<hi[a];
            if(in==!!(outside&(1u<<a)))return 0;
        }else if(grp->hi[a]<lo[a] || grp->lo[a]>hi[a])return 0;
    }
    return 1;
}
static uint32_t dl_trim_surveyed(const DlInfo *info,const uint32_t *w,void *dst,uint32_t dstBytes,
                                 const int32_t lo[3],const int32_t hi[3],unsigned starts,unsigned outside,const uint8_t *keep,uint32_t nkeep)
{
    uint32_t o,g=0;
    DlWriter wr;
    DlOwed ow;
    int open=0;                    /* (with keep: a BEGIN_VTXS sent, its END not yet) */
    if(!dst)return 0;
    memset(&wr,0,sizeof(wr));
    wr.out=dst;wr.cap=dstBytes/4u;
    memset(&ow,0,sizeof(ow));
    for(o=0;o<info->nops && !wr.full;){
        unsigned op=info->ops[o]&255u;
        const uint32_t *p=&w[info->ops[o]>>8];
        while(g<info->ngroups && info->groups[g].begin<o)g++;
        if(g<info->ngroups && info->groups[g].begin==o){
            const DlGroup *grp=&info->groups[g];
            if(keep ? (g>=nkeep || !keep[g]) : !dl_group_kept(grp,lo,hi,starts,outside)){
                dl_owe(&ow,grp,info->xyz[grp->end-1u]);
                o=grp->end;
                g++;
                continue;
            }
        }
        if(keep && op==0x40u){
            /* (groups chosen one by one: a BEGIN_VTXS whose commands are
             * all in groups left out, left out with them, and an END_VTXS
             * after nothing sent; the coordinates they leave owed sent only
             * for a vertex relative to them, as its own) */
            uint32_t e,h=g,at=o+1u;
            int any=0;
            for(e=o+1u;e<info->nops;e++){
                unsigned q=info->ops[e]&255u;
                if(q==0x40u || q==0x41u)break;
            }
            while(h<info->ngroups && info->groups[h].begin==at && info->groups[h].end<=e){
                if(h<nkeep && keep[h])any=1;
                at=info->groups[h].end;
                h++;
            }
            if(at==e && !any){o++;continue;}
        }
        if(keep && op==0x41u && !open){o++;continue;}
        dl_pay_state(&wr,&ow);
        if(ow.coordOwed){
            if(op==0x40u || op==0x41u){
                if(!keep){
                    dl_vtx16(&wr,ow.xyz);          /* (a vertex alone: no polygon) */
                    ow.coordOwed=0;
                }
            }else if(op>=0x23u && op<=0x28u){
                ow.coordOwed=0;
                if(op>=0x25u){
                    dl_vtx16(&wr,info->xyz[o]);    /* (relative to one left out: its own coordinates) */
                    o++;
                    continue;
                }
            }
        }
        if(op==0x40u)open=1;
        else if(op==0x41u)open=0;
        dl_put(&wr,op,p);
        o++;
    }
    if(!keep){
        dl_pay_state(&wr,&ow);
        if(ow.coordOwed)dl_vtx16(&wr,ow.xyz);      /* (not reached: groups end before a BEGIN or END) */
    }else if(wr.n==0u && wr.cap>0u){
        wr.out[wr.n++]=0u;                         /* (nothing kept: a word of NOPs) */
    }
    return wr.full?0:wr.n*4u;
}
static uint32_t dl_trim(const void *src,uint32_t bytes,void *dst,uint32_t dstBytes,
                        const int32_t lo[3],const int32_t hi[3],unsigned starts,unsigned outside,const uint8_t *keep,uint32_t nkeep)
{
    DlInfo *info;
    uint32_t r;
    if((bytes&3u) || !dst)return 0;
    info=dl_survey(src,bytes/4u,1u);
    if(!info)return 0;
    r=dl_trim_surveyed(info,src,dst,dstBytes,lo,hi,starts,outside,keep,nkeep);
    dl_free(info);
    return r;
}
uint32_t NitroPort_Gx3dTrimList(const void *src,uint32_t bytes,void *dst,uint32_t dstBytes,
                                int axis,int32_t lo,int32_t hi)
{
    int32_t l[3]={INT32_MIN,INT32_MIN,INT32_MIN},h[3]={INT32_MAX,INT32_MAX,INT32_MAX};
    if(axis<0 || axis>2)return 0;
    l[axis]=lo;h[axis]=hi;
    return dl_trim(src,bytes,dst,dstBytes,l,h,0u,0u,NULL,0u);
}
struct NitroGx3dListSurvey {
    const uint32_t *w;
    DlInfo *info;
};
NitroGx3dListSurvey *NitroPort_Gx3dSurveyList(const void *src,uint32_t bytes)
{
    NitroGx3dListSurvey *sv;
    if((bytes&3u) || !src)return NULL;
    sv=malloc(sizeof(*sv));
    if(!sv)return NULL;
    sv->w=src;
    sv->info=dl_survey(src,bytes/4u,1u);
    if(!sv->info){free(sv);return NULL;}
    return sv;
}
void NitroPort_Gx3dFreeSurvey(NitroGx3dListSurvey *sv)
{
    if(!sv)return;
    dl_free(sv->info);
    free(sv);
}
uint32_t NitroPort_Gx3dSurveyGroups(const NitroGx3dListSurvey *sv,int32_t (*box)[6],uint8_t *slopes,uint32_t max)
{
    const DlInfo *info;
    uint32_t g,n,q;
    int a;
    if(!sv)return 0;
    info=sv->info;
    n=info->ngroups;
    for(g=0;g<n && g<max;g++){
        const DlGroup *grp=&info->groups[g];
        for(a=0;a<3;a++){box[g][a]=grp->lo[a];box[g][3+a]=grp->hi[a];}
        if(slopes){
            /* (along x, then z: its vertices at the lowest and at the
             * highest each at one height, the two different) */
            uint8_t sl=0;
            for(a=0;a<3;a+=2){
                int32_t y0=0,y1=0;
                int have0=0,have1=0,one=1;
                if(grp->lo[a]==grp->hi[a])continue;
                for(q=grp->begin;q<grp->end && one;q++){
                    unsigned c=info->ops[q]&255u;
                    const int32_t *v=info->xyz[q];
                    if(c<0x23u || c>0x28u)continue;
                    if(v[a]==grp->lo[a]){if(!have0){y0=v[1];have0=1;}else if(v[1]!=y0)one=0;}
                    else if(v[a]==grp->hi[a]){if(!have1){y1=v[1];have1=1;}else if(v[1]!=y1)one=0;}
                }
                if(one && have0 && have1 && y0!=y1)sl|=(uint8_t)(a==0?1u:2u);
            }
            slopes[g]=sl;
        }
    }
    return n;
}
int NitroPort_Gx3dSurveyAllGrouped(const NitroGx3dListSurvey *sv)
{
    uint32_t o,g,vertices=0,grouped=0;
    if(!sv)return 0;
    for(o=0;o<sv->info->nops;o++){
        unsigned op=sv->info->ops[o]&255u;
        if(op>=0x23u && op<=0x28u)vertices++;
    }
    for(g=0;g<sv->info->ngroups;g++)grouped+=sv->info->groups[g].vertices;
    return vertices==grouped;
}
/* (a list sent twice in a row drawing the same twice: TEXCOORD, NORMAL and
 * COLOR each either not in it or set before its first vertex) */
static int dl_repeatable(const uint32_t *w,uint32_t n)
{
    uint32_t i=0,k;
    unsigned set=0,seen=0;
    int vertex=0;
    while(i<n){
        uint32_t word=w[i++],params=i;
        for(k=0;k<4;k++){
            unsigned op=(word>>(k*8))&255u,bit;
            if(!op)continue;
            params+=sParamCount[op];
            if(op>=0x23u && op<=0x28u){vertex=1;continue;}
            if(op<0x20u || op>0x22u)continue;
            bit=1u<<(op-0x20u);
            if(!vertex)set|=bit;
            else if(!(set&bit))return 0;
            seen|=bit;
        }
        i=params;
    }
    (void)seen;
    return 1;
}
uint32_t NitroPort_Gx3dSurveyTrim(const NitroGx3dListSurvey *sv,void *dst,uint32_t dstBytes,const uint8_t *keep,uint32_t nkeep,int *repeatable)
{
    int32_t l[3]={INT32_MIN,INT32_MIN,INT32_MIN},h[3]={INT32_MAX,INT32_MAX,INT32_MAX};
    uint32_t r;
    if(!sv || !keep)return 0;
    r=dl_trim_surveyed(sv->info,sv->w,dst,dstBytes,l,h,0u,0u,keep,nkeep);
    if(repeatable)*repeatable=r?dl_repeatable(dst,r/4u):0;
    return r;
}
uint32_t NitroPort_Gx3dSurveyRuns(const NitroGx3dListSurvey *sv,const uint8_t *mark,uint32_t nmark,
                                  void *dst,uint32_t dstBytes,uint32_t *sizes,uint8_t *runMark,uint32_t maxRuns)
{
    const DlInfo *info;
    uint32_t o,g,runs=0,at=0,begin=0;
    uint32_t value[3]={0,0,0},when[3]={0,0,0};  /* (COLOR, NORMAL, TEXCOORD: last set, and at which command, +1) */
    if(!sv || !mark || !dst || !sizes || !runMark)return 0;
    info=sv->info;
    if(!info->ngroups || nmark<info->ngroups || !NitroPort_Gx3dSurveyAllGrouped(sv))return 0;
    for(o=0;o<info->nops;o++){
        unsigned op=info->ops[o]&255u;
        if(!(op>=0x20u && op<=0x28u) && op!=0x40u && op!=0x41u)return 0;
    }
    for(g=0,o=0;g<info->ngroups;){
        const DlGroup *first=&info->groups[g];
        uint32_t last=g,k,s;
        DlWriter wr;
        unsigned order[3]={0,1,2};
        /* (its groups: up to the next with another mark) */
        while(last+1u<info->ngroups && mark[last+1u]==mark[g])last++;
        if(runs>=maxRuns)return 0;
        /* (the state set before it, and the BEGIN_VTXS it starts in) */
        for(;o<first->begin;o++){
            unsigned op=info->ops[o]&255u;
            if(op>=0x20u && op<=0x22u){value[op-0x20u]=sv->w[info->ops[o]>>8];when[op-0x20u]=o+1u;}
            else if(op==0x40u)begin=o;
        }
        memset(&wr,0,sizeof(wr));
        wr.out=(uint32_t *)((uint8_t *)dst+at);
        wr.cap=(dstBytes-at)/4u;
        /* (after its BEGIN_VTXS: a NORMAL's colour is worked out with the
         * lights the polygon attributes give at the BEGIN before it, and
         * before this one the shape's own aren't yet) */
        dl_put(&wr,0x40u,&sv->w[info->ops[begin]>>8]);
        for(k=0;k<3;k++)for(s=k+1u;s<3;s++)if(when[order[s]]<when[order[k]]){unsigned t=order[k];order[k]=order[s];order[s]=t;}
        for(k=0;k<3;k++)if(when[order[k]])dl_put(&wr,0x20u+order[k],&value[order[k]]);
        /* (its commands, the first vertex its own coordinates) */
        {
            int vertex=0;
            for(;o<info->groups[last].end;o++){
                unsigned op=info->ops[o]&255u;
                const uint32_t *p=&sv->w[info->ops[o]>>8];
                if(op>=0x20u && op<=0x22u){value[op-0x20u]=p[0];when[op-0x20u]=o+1u;}
                else if(op==0x40u)begin=o;
                if(op>=0x23u && op<=0x28u && !vertex){
                    vertex=1;
                    if(op>=0x25u){dl_vtx16(&wr,info->xyz[o]);continue;}
                }
                dl_put(&wr,op,p);
            }
        }
        dl_put(&wr,0x41u,NULL);
        if(wr.full)return 0;
        sizes[runs]=wr.n*4u;
        runMark[runs]=mark[g];
        at+=wr.n*4u;
        runs++;
        g=last+1u;
    }
    /* (and what it leaves set, after its last vertex too: what's sent after
     * it takes that, whichever runs were sent) */
    for(;o<info->nops;o++){
        unsigned op=info->ops[o]&255u;
        if(op>=0x20u && op<=0x22u){value[op-0x20u]=sv->w[info->ops[o]>>8];when[op-0x20u]=o+1u;}
    }
    if(when[0] || when[1] || when[2]){
        DlWriter wr;
        unsigned order[3]={0,1,2},k,s;
        if(runs>=maxRuns)return 0;
        memset(&wr,0,sizeof(wr));
        wr.out=(uint32_t *)((uint8_t *)dst+at);
        wr.cap=(dstBytes-at)/4u;
        /* (in a BEGIN_VTXS of its own, no vertex: its NORMAL lit with the
         * shape's lights, whether or not any of its runs were sent) */
        dl_put(&wr,0x40u,&sv->w[info->ops[begin]>>8]);
        for(k=0;k<3;k++)for(s=k+1u;s<3;s++)if(when[order[s]]<when[order[k]]){unsigned t=order[k];order[k]=order[s];order[s]=t;}
        for(k=0;k<3;k++)if(when[order[k]])dl_put(&wr,0x20u+order[k],&value[order[k]]);
        dl_put(&wr,0x41u,NULL);
        if(wr.full)return 0;
        sizes[runs]=wr.n*4u;
        runMark[runs]=0xFFu;
        runs++;
    }
    return runs;
}
uint32_t NitroPort_Gx3dSurveyMoved(const NitroGx3dListSurvey *sv,void *dst,uint32_t dstBytes,const uint8_t *keep,uint32_t nkeep,
                                   int32_t originX,int32_t num,int32_t den,int32_t dx,int32_t dy,int32_t dz)
{
    uint32_t n,o,room;
    uint32_t *tmp;
    DlInfo *info;
    DlWriter wr;
    uint32_t held[3]={0,0,0},heldWhen[3]={0,0,0};
    unsigned k,s;
    int inside=0;
    if(!sv || !keep || !dst || den<=0)return 0;
    /* (the groups kept, as a trim has them: every vertex's coordinates
     * known from the list itself) */
    room=sv->info->nops*3u+16u;
    tmp=malloc(room*4u);
    if(!tmp)return 0;
    n=dl_trim_surveyed(sv->info,sv->w,tmp,room*4u,NULL,NULL,0u,0u,keep,nkeep);
    info=n?dl_survey(tmp,n/4u,1u):NULL;
    if(!info){free(tmp);return 0;}
    memset(&wr,0,sizeof(wr));
    wr.out=dst;wr.cap=dstBytes/4u;
    for(o=0;o<info->nops && !wr.full;o++){
        unsigned op=info->ops[o]&255u;
        const uint32_t *p=&tmp[info->ops[o]>>8];
        if(op>=0x23u && op<=0x28u){
            int32_t xyz[3];
            int64_t x=(int64_t)info->xyz[o][0]-originX;
            xyz[0]=(int32_t)(originX+(x*num+(x>=0?den/2:-den/2))/den+dx);
            xyz[1]=info->xyz[o][1]+dy;
            xyz[2]=info->xyz[o][2]+dz;
            if(!dl_s16(xyz)){dl_free(info);free(tmp);return 0;}
            dl_vtx16(&wr,xyz);
        }else if(op>=0x20u && op<=0x22u && !inside){
            /* (outside a BEGIN_VTXS: sent after the next one, a NORMAL lit
             * with the polygon's own lights) */
            held[op-0x20u]=p[0];
            heldWhen[op-0x20u]=o+1u;
        }else{
            dl_put(&wr,op,p);
            if(op==0x40u){
                unsigned order[3]={0,1,2};
                inside=1;
                for(k=0;k<3;k++)for(s=k+1u;s<3;s++)if(heldWhen[order[s]]<heldWhen[order[k]]){unsigned t=order[k];order[k]=order[s];order[s]=t;}
                for(k=0;k<3;k++)if(heldWhen[order[k]])dl_put(&wr,0x20u+order[k],&held[order[k]]);
                heldWhen[0]=heldWhen[1]=heldWhen[2]=0;
            }else if(op==0x41u){
                inside=0;
            }
        }
    }
    dl_free(info);
    free(tmp);
    if(wr.full || wr.n==0u)return 0;
    return wr.n*4u;
}
/* A NORMAL's x and z turned a quarter clockwise (seen from above, north up:
 * east to south), turn times; y kept. 10-bit signed fields. */
static uint32_t dl_normal_turned(uint32_t n,unsigned turn)
{
    int32_t x=(int32_t)(n<<22)>>22,y=(int32_t)(n<<12)>>22,z=(int32_t)(n<<2)>>22;
    unsigned t;
    for(t=0;t<(turn&3u);t++){int32_t nx=-z;z=x;x=nx>511?511:nx;}
    return (uint32_t)(x&0x3FF)|((uint32_t)(y&0x3FF)<<10)|((uint32_t)(z&0x3FF)<<20);
}
uint32_t NitroPort_Gx3dSurveyTurned(const NitroGx3dListSurvey *sv,void *dst,uint32_t dstBytes,const uint8_t *keep,uint32_t nkeep,
                                    unsigned turn,int32_t pivotX,int32_t pivotZ,int32_t dx,int32_t dy,int32_t dz)
{
    uint32_t n,o,room;
    uint32_t *tmp;
    DlInfo *info;
    DlWriter wr;
    uint32_t held[3]={0,0,0},heldWhen[3]={0,0,0};
    unsigned k,s,t;
    int inside=0;
    if(!sv || !keep || !dst)return 0;
    /* (the groups kept, as NitroPort_Gx3dSurveyMoved has them) */
    room=sv->info->nops*3u+16u;
    tmp=malloc(room*4u);
    if(!tmp)return 0;
    n=dl_trim_surveyed(sv->info,sv->w,tmp,room*4u,NULL,NULL,0u,0u,keep,nkeep);
    info=n?dl_survey(tmp,n/4u,1u):NULL;
    if(!info){free(tmp);return 0;}
    memset(&wr,0,sizeof(wr));
    wr.out=dst;wr.cap=dstBytes/4u;
    for(o=0;o<info->nops && !wr.full;o++){
        unsigned op=info->ops[o]&255u;
        const uint32_t *p=&tmp[info->ops[o]>>8];
        uint32_t normal;
        if(op>=0x23u && op<=0x28u){
            int32_t xyz[3];
            int64_t x=(int64_t)info->xyz[o][0]-pivotX,z=(int64_t)info->xyz[o][2]-pivotZ;
            for(t=0;t<(turn&3u);t++){int64_t nx=-z;z=x;x=nx;}
            xyz[0]=(int32_t)(pivotX+x+dx);
            xyz[1]=info->xyz[o][1]+dy;
            xyz[2]=(int32_t)(pivotZ+z+dz);
            if(!dl_s16(xyz)){dl_free(info);free(tmp);return 0;}
            dl_vtx16(&wr,xyz);
            continue;
        }
        /* (a NORMAL turned with its polygon) */
        if(op==0x21u){normal=dl_normal_turned(p[0],turn);p=&normal;}
        if(op>=0x20u && op<=0x22u && !inside){
            held[op-0x20u]=p[0];
            heldWhen[op-0x20u]=o+1u;
        }else{
            dl_put(&wr,op,p);
            if(op==0x40u){
                unsigned order[3]={0,1,2};
                inside=1;
                for(k=0;k<3;k++)for(s=k+1u;s<3;s++)if(heldWhen[order[s]]<heldWhen[order[k]]){unsigned u=order[k];order[k]=order[s];order[s]=u;}
                for(k=0;k<3;k++)if(heldWhen[order[k]])dl_put(&wr,0x20u+order[k],&held[order[k]]);
                heldWhen[0]=heldWhen[1]=heldWhen[2]=0;
            }else if(op==0x41u){
                inside=0;
            }
        }
    }
    dl_free(info);
    free(tmp);
    if(wr.full || wr.n==0u)return 0;
    return wr.n*4u;
}
uint32_t NitroPort_Gx3dTranslateCommand(void *dst,uint32_t dstBytes,int32_t x,int32_t y,int32_t z)
{
    uint32_t *w=dst;
    if(!dst || dstBytes<16u)return 0;
    w[0]=0x1Cu;                                    /* (MTX_TRANS, then three NOPs) */
    w[1]=(uint32_t)x;w[2]=(uint32_t)y;w[3]=(uint32_t)z;
    return 16u;
}
uint32_t NitroPort_Gx3dTrimListRows(const void *src,uint32_t bytes,void *dst,uint32_t dstBytes,
                                    int32_t xlo,int32_t xhi,int32_t zlo,int32_t zhi,int inside)
{
    int32_t l[3]={xlo,INT32_MIN,zlo},h[3]={xhi,INT32_MAX,zhi};
    return dl_trim(src,bytes,dst,dstBytes,l,h,4u,inside?0u:4u,NULL,0u);
}
/* (the entries, timed for PORT_GX3D_PROFILE's [gxentry] line) */
void NitroPort_GxDirectWrite(int opcode,uint32_t value)
{
    if(sSecOn>0){
        uint64_t t=NitroPortPlatform_Ticks();
        direct_write(opcode,value);
        sEntryTicks[1]+=NitroPortPlatform_Ticks()-t;
        sEntryCalls[1]++;
        return;
    }
    direct_write(opcode,value);
}
void NitroPort_GxFifoWords(const uint32_t *words,size_t count)
{
    if(sSecOn>0){
        uint64_t t=NitroPortPlatform_Ticks();
        fifo_words(words,count);
        sEntryTicks[0]+=NitroPortPlatform_Ticks()-t;
        sEntryCalls[0]++;
        return;
    }
    fifo_words(words,count);
}
void NitroPort_GxFifoWord(uint32_t word)
{
    sEntryCalls[2]++;
    /* Most words are a command's parameters: just keep them. */
    if(sDec.need>0 && sDec.used+1<sDec.need && !sRecorder){
        sDec.params[sDec.used++]=word;
        return;
    }
    NitroPort_GxFifoWords(&word,1);
}
const NitroGx3dScene *NitroPort_Gx3dScene(void)
{
    initialize();
    drain();
    NitroPort_MailboxMarkTaken(&sMailbox);
    return &sScenes[sDisplayed];
}
const NitroGx3dScene *NitroPort_Gx3dAcquireScene(uint32_t *serial)
{
    int slot;
    initialize();
    slot=NitroPort_MailboxAcquire(&sMailbox,serial);
    return slot<0?NULL:&sScenes[slot];
}
int NitroPort_Gx3dNewerScene(uint32_t serial)
{
    initialize();
    return NitroPort_MailboxNewer(&sMailbox,serial);
}
unsigned NitroPort_Gx3dNewerScenes(uint32_t serial)
{
    initialize();
    return NitroPort_MailboxNewerCount(&sMailbox,serial);
}
void NitroPort_Gx3dReleaseScene(const NitroGx3dScene *scene)
{
    int i;
    if(!scene)return;
    for(i=0;i<3;i++)if(scene==&sScenes[i]){
        NitroPort_MailboxRelease(&sMailbox,i);
        break;
    }
}
/* GXSTAT and the matrix result registers, for the SDK to read. The port
 * can't see register reads, so GXSTAT is brought up to date after stack
 * commands and box tests and at every interrupt check, and the matrix
 * results when the SDK reads them (NitroPort_Gx3dSyncResults). With a
 * geometry thread they come from the shadow matrices, so they're up to
 * date without waiting for the thread. */
/* (the [gx3dwait] line) The game's read-backs that waited for the geometry
 * thread to finish all it had (drain), and how long. */
static uint64_t sDrainNanos;
static uint32_t sDrains;
void NitroPort_Gx3dDrainStats(uint32_t *drains,uint64_t *micros)
{
    *drains=sDrains;
    *micros=sDrainNanos/1000u;
}
/* The game's matrix read-backs from the shadow, without waiting for the
 * geometry thread: 1 drains it first and takes its state, as before.
 * (The skinning's NODEMIX reads after each joint's commands. The shadow
 * sees every matrix command: the replay's check, GX3D_SYNCCHECK, found
 * its answers the drained engine's at every read-back of all 14
 * recordings; a Pokemon Center's 8 a frame had the game waiting ~17 ms of
 * its frame for core 1 on an Old 3DS, 2026-12-30.) PORT_GX3D_RBDRAIN=1
 * (debug builds) for an A/B. */
#ifdef GX3D_SYNCCHECK
int NitroPort_Gx3dReadbackDrain=1;
#else
int NitroPort_Gx3dReadbackDrain=0;
#endif
void NitroPort_Gx3dSyncResults(void)
{
    RECORD(5,NULL,0);
    initialize();
    if(sThreaded && NitroPort_Gx3dReadbackDrain){
        /* Drained: the read-back exactly what the engine computed, its state
         * taken as the shadow's, so the registers (0x640, 0x680) hold it. */
#ifdef GX3D_SYNCCHECK
        /* (the replay's check: what the shadow would answer, against the
         * drained engine's, at every read-back) */
        static GeoState sCheckA,sCheckB;
        static unsigned long sChecks,sCheckBad;
        sCheckA=sShadow;sCheckA.clipDirty=1;ensure_clip(&sCheckA);
#endif
        {
            uint64_t t=NitroPortPlatform_Nanoseconds();
            drain();
            sDrainNanos+=NitroPortPlatform_Nanoseconds()-t;
            sDrains++;
        }
#ifdef GX3D_SYNCCHECK
        sCheckB=s;sCheckB.clipDirty=1;ensure_clip(&sCheckB);
        sChecks++;
        if(memcmp(&sCheckA.clip,&sCheckB.clip,sizeof(Matrix))||memcmp(&sCheckA.vec,&sCheckB.vec,sizeof(Matrix))||
           memcmp(&sCheckA.pos,&sCheckB.pos,sizeof(Matrix))||memcmp(&sCheckA.proj,&sCheckB.proj,sizeof(Matrix))||
           sCheckA.pvLevel!=sCheckB.pvLevel||sCheckA.pjLevel!=sCheckB.pjLevel||sCheckA.stackError!=sCheckB.stackError||
           sCheckA.mode!=sCheckB.mode){
            if(sCheckBad<8)fprintf(stderr,"[synccheck] read-back %lu: the shadow differs (clip %d vec %d pos %d proj %d levels %d/%d %d/%d)\n",
                                   sChecks,!!memcmp(&sCheckA.clip,&sCheckB.clip,sizeof(Matrix)),
                                   !!memcmp(&sCheckA.vec,&sCheckB.vec,sizeof(Matrix)),!!memcmp(&sCheckA.pos,&sCheckB.pos,sizeof(Matrix)),
                                   !!memcmp(&sCheckA.proj,&sCheckB.proj,sizeof(Matrix)),sCheckA.pvLevel,sCheckB.pvLevel,
                                   sCheckA.pjLevel,sCheckB.pjLevel);
            sCheckBad++;
        }
        if((sChecks&(sChecks-1u))==0||sCheckBad==1)fprintf(stderr,"[synccheck] %lu read-backs, %lu differ\n",sChecks,sCheckBad);
#endif
        sShadow=s;
        sShadow.clipDirty=1;
    }else if(sThreaded){
        /* (worked out from the shadow's matrices, as the check did) */
        sShadow.clipDirty=1;
    }
    ensure_clip(sResults);
    refresh_status(sResults);
    /* What the game's next G3X_GetClipMtx reads: the first 48 are logged
     * whenever the trace is armed (NitroPort_Gx3dTrace), so the skinning's
     * read-backs can be compared with the commands it sent. */
    if(sRbLeft>0){
        sRbLeft--;
        NitroPort_Log("[gxrb] clip %ld %ld %ld %ld / %ld %ld %ld %ld pos %ld %ld / %ld %ld proj %ld %ld / %ld %ld",
                      (long)sResults->clip.a[0],(long)sResults->clip.a[1],
                      (long)sResults->clip.a[2],(long)sResults->clip.a[3],
                      (long)sResults->clip.a[12],(long)sResults->clip.a[13],
                      (long)sResults->clip.a[14],(long)sResults->clip.a[15],
                      (long)sResults->pos.a[0],(long)sResults->pos.a[5],
                      (long)sResults->pos.a[10],(long)sResults->pos.a[15],
                      (long)sResults->proj.a[0],(long)sResults->proj.a[5],
                      (long)sResults->proj.a[10],(long)sResults->proj.a[15]);
    }
}
/* (the host replay's box-test check) The last box test's result, as the
 * game would read it now. */
int NitroPort_Gx3dBoxResult(void)
{
    return sResults->boxVisible;
}
void NitroPort_Gx3dRefreshStatus(void)
{
    RECORD(6,NULL,0);
    initialize();
    refresh_status(sResults);
}

const char *volatile NitroPort_Where[8];
void NitroPort_Gx3dStateDump(void)
{
    NitroPort_Log("[gx3dstate] ring write %u read %u (seen %u), worker sleeping %d, producer waiting %d; swaps queued %u done %u skipped %u",
                  (unsigned)sRingWrite,(unsigned)sRingRead,(unsigned)sReadSeen,sWorkerSleeping,sProducerWaiting,
                  (unsigned)sSwapsQueued,(unsigned)sSwapsDone,(unsigned)sSwapsSkipped);
    NitroPort_Log("[gx3dstate] stage B %d (sleeping %d): jobs write %u read %u, swap jobs made %u done %u, vertices head %u done %u",
                  sStageB,sStageBSleeping,(unsigned)sJobWrite,(unsigned)sJobRead,
                  (unsigned)sSwapJobsMade,(unsigned)sSwapJobsDone,(unsigned)sVHead,(unsigned)sVDone);
}
