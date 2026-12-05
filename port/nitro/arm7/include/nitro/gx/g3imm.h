#ifndef NITRO_G3IMM_H_
#define NITRO_G3IMM_H_

#include <nitro/hw/ARM9/mmap_global.h>
#include <nitro/gx/g3.h>
#include <nitro/fx/fx_const.h>

#if defined(SDK_PORT_3DS)
/* The 3DS has no DS geometry command ports. Model their write side effects. */
void NitroPort_GxDirectWrite(int opcode, u32 parameter);
#endif

#ifdef __cplusplus
extern "C" {
#endif

static void G3_Direct0(int op);
static void G3_Direct1(int op, u32 param0);
static void G3_Direct2(int op, u32 param0, u32 param1);
static void G3_Direct3(int op, u32 param0, u32 param1, u32 param2);

static void G3_MtxMode(GXMtxMode mode);
static void G3_PushMtx(void);
static void G3_PopMtx(int num);
static void G3_StoreMtx(int num);
static void G3_RestoreMtx(int num);
static void G3_Identity(void);

void G3_LoadMtx44(const MtxFx44 * m);
void G3_LoadMtx43(const MtxFx43 * m);
void G3_MultMtx44(const MtxFx44 * m);
void G3_MultMtx43(const MtxFx43 * m);
void G3_MultMtx33(const MtxFx33 * m);
void G3_MultTransMtx33(const MtxFx33 * mtx, const VecFx32 * trans);

static void G3_Scale(fx32 x, fx32 y, fx32 z);
static void G3_Translate(fx32 x, fx32 y, fx32 z);
static void G3_Color(GXRgb rgb);
static void G3_Normal(fx16 x, fx16 y, fx16 z);
static void G3_TexCoord(fx32 s, fx32 t);
static void G3_Vtx(fx16 x, fx16 y, fx16 z);
static void G3_Vtx10(fx16 x, fx16 y, fx16 z);
static void G3_VtxXY(fx16 x, fx16 y);
static void G3_VtxXZ(fx16 x, fx16 z);
static void G3_VtxYZ(fx16 y, fx16 z);
static void G3_VtxDiff(fx16 x, fx16 y, fx16 z);
static void G3_PolygonAttr(int light, GXPolygonMode polyMode, GXCull cullMode, int polygonID, int alpha, int misc);
static void G3_TexImageParam(GXTexFmt texFmt,
                             GXTexGen texGen,
                             GXTexSizeS s,
                             GXTexSizeT t,
                             GXTexRepeat repeat, GXTexFlip flip, GXTexPlttColor0 pltt0, u32 addr);

static void G3_TexPlttBase(u32 addr, GXTexFmt texfmt);
static void G3_MaterialColorDiffAmb(GXRgb diffuse, GXRgb ambient, BOOL IsSetVtxColor);
static void G3_MaterialColorSpecEmi(GXRgb specular, GXRgb emission, BOOL IsShininess);
static void G3_LightVector(GXLightId lightID, fx16 x, fx16 y, fx16 z);
static void G3_LightColor(GXLightId lightID, GXRgb rgb);
void G3_Shininess(const u32 * table);
static void G3_Begin(GXBegin primitive);
static void G3_End(void);
static void G3_SwapBuffers(GXSortMode am, GXBufferMode zw);
static void G3_ViewPort(int x1, int y1, int x2, int y2);
static void G3_BoxTest(const GXBoxTestParam * box);
static void G3_PositionTest(fx16 x, fx16 y, fx16 z);
static void G3_VectorTest(fx16 x, fx16 y, fx16 z);

static inline void G3_Direct0 (int op)
{
	#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(op, 0);
#else
	*(REGType32v *)(REG_MTX_MODE_ADDR + ((op - G3OP_MTX_MODE) * 4)) = 0;
#endif
}

static inline void G3_Direct1 (int op, u32 param0)
{
	#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(op, param0);
#else
	*(REGType32v *)(REG_MTX_MODE_ADDR + ((op - G3OP_MTX_MODE) * 4)) = param0;
#endif
}

static inline void G3_Direct2 (int op, u32 param0, u32 param1)
{
	#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(op, param0);
#else
	*(REGType32v *)(REG_MTX_MODE_ADDR + ((op - G3OP_MTX_MODE) * 4)) = param0;
#endif
	#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(op, param1);
#else
	*(REGType32v *)(REG_MTX_MODE_ADDR + ((op - G3OP_MTX_MODE) * 4)) = param1;
#endif
}

static inline void G3_Direct3 (int op, u32 param0, u32 param1, u32 param2)
{
	#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(op, param0);
#else
	*(REGType32v *)(REG_MTX_MODE_ADDR + ((op - G3OP_MTX_MODE) * 4)) = param0;
#endif
	#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(op, param1);
#else
	*(REGType32v *)(REG_MTX_MODE_ADDR + ((op - G3OP_MTX_MODE) * 4)) = param1;
#endif
	#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(op, param2);
#else
	*(REGType32v *)(REG_MTX_MODE_ADDR + ((op - G3OP_MTX_MODE) * 4)) = param2;
#endif
}

static inline void G3_MtxMode (GXMtxMode mode)
{
	GX_MTXMODE_ASSERT(mode);
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_MTX_MODE, GX_PACK_MTXMODE_PARAM(mode));
#else
	reg_G3_MTX_MODE = GX_PACK_MTXMODE_PARAM(mode);
#endif
}

static inline void G3_PushMtx ()
{
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_MTX_PUSH, 0);
#else
	reg_G3_MTX_PUSH = 0;
#endif
}

static inline void G3_PopMtx (int num)
{
	GX_MTX_POP_NUM_ASSERT(num);
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_MTX_POP, GX_PACK_POPMTX_PARAM(num));
#else
	reg_G3_MTX_POP = GX_PACK_POPMTX_PARAM(num);
#endif
}

static inline void G3_StoreMtx (int num)
{
	GX_MTX_STORE_NUM_ASSERT(num);
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_MTX_STORE, GX_PACK_STOREMTX_PARAM(num));
#else
	reg_G3_MTX_STORE = GX_PACK_STOREMTX_PARAM(num);
#endif
}

static inline void G3_RestoreMtx (int num)
{
	GX_MTX_RESTORE_NUM_ASSERT(num);
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_MTX_RESTORE, GX_PACK_RESTOREMTX_PARAM(num));
#else
	reg_G3_MTX_RESTORE = GX_PACK_RESTOREMTX_PARAM(num);
#endif
}

static inline void G3_Identity ()
{
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_MTX_IDENTITY, 0);
#else
	reg_G3_MTX_IDENTITY = 0;
#endif
}

static inline void G3_Scale (fx32 x, fx32 y, fx32 z)
{
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_MTX_SCALE, (u32)x);
#else
	reg_G3_MTX_SCALE = (u32)x;
#endif
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_MTX_SCALE, (u32)y);
#else
	reg_G3_MTX_SCALE = (u32)y;
#endif
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_MTX_SCALE, (u32)z);
#else
	reg_G3_MTX_SCALE = (u32)z;
#endif
}

static inline void G3_Translate (fx32 x, fx32 y, fx32 z)
{
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_MTX_TRANS, (u32)x);
#else
	reg_G3_MTX_TRANS = (u32)x;
#endif
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_MTX_TRANS, (u32)y);
#else
	reg_G3_MTX_TRANS = (u32)y;
#endif
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_MTX_TRANS, (u32)z);
#else
	reg_G3_MTX_TRANS = (u32)z;
#endif
}

static inline void G3_Color (GXRgb rgb)
{
	GXRGB_ASSERT(rgb);
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_COLOR, GX_PACK_COLOR_PARAM(rgb));
#else
	reg_G3_COLOR = GX_PACK_COLOR_PARAM(rgb);
#endif
}

static inline void G3_Normal (fx16 x, fx16 y, fx16 z)
{
	SDK_MINMAX_ASSERT(x, -FX16_ONE, FX16_ONE - 1);
	SDK_MINMAX_ASSERT(y, -FX16_ONE, FX16_ONE - 1);
	SDK_MINMAX_ASSERT(z, -FX16_ONE, FX16_ONE - 1);

#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_NORMAL, GX_PACK_NORMAL_PARAM(x, y, z));
#else
	reg_G3_NORMAL = GX_PACK_NORMAL_PARAM(x, y, z);
#endif
}

static inline void G3_TexCoord (fx32 s, fx32 t)
{
	SDK_MINMAX_ASSERT(s, -2048 * FX32_ONE, 2048 * FX32_ONE - 1);
	SDK_MINMAX_ASSERT(t, -2048 * FX32_ONE, 2048 * FX32_ONE - 1);

#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_TEXCOORD, GX_PACK_TEXCOORD_PARAM(s, t));
#else
	reg_G3_TEXCOORD = GX_PACK_TEXCOORD_PARAM(s, t);
#endif
}

static inline void G3_Vtx (fx16 x, fx16 y, fx16 z)
{
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_VTX_16, GX_FX16PAIR(x, y));
#else
	reg_G3_VTX_16 = GX_FX16PAIR(x, y);
#endif
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_VTX_16, (u32)(u16)z);
#else
	reg_G3_VTX_16 = (u32)(u16)z;
#endif
}

static inline void G3_Vtx10 (fx16 x, fx16 y, fx16 z)
{
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_VTX_10, GX_PACK_VTX10_PARAM(x, y, z));
#else
	reg_G3_VTX_10 = GX_PACK_VTX10_PARAM(x, y, z);
#endif
}

static inline void G3_VtxXY (fx16 x, fx16 y)
{
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_VTX_XY, GX_PACK_VTXXY_PARAM(x, y));
#else
	reg_G3_VTX_XY = GX_PACK_VTXXY_PARAM(x, y);
#endif
}

static inline void G3_VtxXZ (fx16 x, fx16 z)
{
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_VTX_XZ, GX_PACK_VTXXZ_PARAM(x, z));
#else
	reg_G3_VTX_XZ = GX_PACK_VTXXZ_PARAM(x, z);
#endif
}

static inline void G3_VtxYZ (fx16 y, fx16 z)
{
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_VTX_YZ, GX_PACK_VTXYZ_PARAM(y, z));
#else
	reg_G3_VTX_YZ = GX_PACK_VTXYZ_PARAM(y, z);
#endif
}

static inline void G3_VtxDiff (fx16 x, fx16 y, fx16 z)
{
	SDK_MINMAX_ASSERT(x, (fx16)0xfe00, (fx16)0x1ff);
	SDK_MINMAX_ASSERT(y, (fx16)0xfe00, (fx16)0x1ff);
	SDK_MINMAX_ASSERT(z, (fx16)0xfe00, (fx16)0x1ff);

#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_VTX_DIFF, GX_PACK_VTXDIFF_PARAM(x, y, z));
#else
	reg_G3_VTX_DIFF = GX_PACK_VTXDIFF_PARAM(x, y, z);
#endif
}

static inline void G3_PolygonAttr (int light, GXPolygonMode polyMode, GXCull cullMode, int polygonID, int alpha, int misc
                                   )
{
	GX_LIGHTMASK_ASSERT(light);
	GX_POLYGONMODE_ASSERT(polyMode);
	GX_CULL_ASSERT(cullMode);
	GX_POLYGON_ATTR_POLYGONID_ASSERT(polygonID);
	GX_POLYGON_ATTR_ALPHA_ASSERT(alpha);

#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_POLYGON_ATTR, GX_PACK_POLYGONATTR_PARAM(light,
	                                                polyMode, cullMode, polygonID, alpha, misc));
#else
	reg_G3_POLYGON_ATTR = GX_PACK_POLYGONATTR_PARAM(light,
	                                                polyMode, cullMode, polygonID, alpha, misc);
#endif
}

static inline void G3_TexImageParam (GXTexFmt texFmt,
                                     GXTexGen texGen,
                                     GXTexSizeS s,
                                     GXTexSizeT t,
                                     GXTexRepeat repeat,
                                     GXTexFlip flip, GXTexPlttColor0 pltt0, u32 addr)
{
	GX_TEXREPEAT_ASSERT(repeat);
	GX_TEXFLIP_ASSERT(flip);
	GX_TEXSIZE_S_ASSERT(s);
	GX_TEXSIZE_T_ASSERT(t);
	GX_TEXFMT_ASSERT(texFmt);
	GX_TEXPLTTCOLOR0_ASSERT(pltt0);
	GX_TEXGEN_ASSERT(texGen);
	GX_TEXIMAGE_PARAM_ADDR_ASSERT(addr);

#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_TEXIMAGE_PARAM, GX_PACK_TEXIMAGE_PARAM(texFmt, texGen, s, t, repeat, flip, pltt0, addr));
#else
	reg_G3_TEXIMAGE_PARAM = GX_PACK_TEXIMAGE_PARAM(texFmt, texGen, s, t, repeat, flip, pltt0, addr);
#endif
}

static inline void G3_TexPlttBase (u32 addr, GXTexFmt texfmt)
{
	u32 param = GX_PACK_TEXPLTTBASE_PARAM(addr, texfmt);
	GX_TEXPLTTBASEPARAM_ASSERT(param);

#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_TEXPLTT_BASE, param);
#else
	reg_G3_TEXPLTT_BASE = param;
#endif
}

static inline void G3_MaterialColorDiffAmb (GXRgb diffuse, GXRgb ambient, BOOL IsSetVtxColor)
{
	GXRGB_ASSERT(diffuse);
	GXRGB_ASSERT(ambient);

#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_DIF_AMB, GX_PACK_DIFFAMB_PARAM(diffuse, ambient, IsSetVtxColor));
#else
	reg_G3_DIF_AMB = GX_PACK_DIFFAMB_PARAM(diffuse, ambient, IsSetVtxColor);
#endif
}

static inline void G3_MaterialColorSpecEmi (GXRgb specular, GXRgb emission, BOOL IsShininess)
{
	GXRGB_ASSERT(specular);
	GXRGB_ASSERT(emission);

#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_SPE_EMI, GX_PACK_SPECEMI_PARAM(specular, emission, IsShininess));
#else
	reg_G3_SPE_EMI = GX_PACK_SPECEMI_PARAM(specular, emission, IsShininess);
#endif
}

static inline void G3_LightVector (GXLightId lightID, fx16 x, fx16 y, fx16 z)
{
	GX_LIGHTID_ASSERT(lightID);
	SDK_MINMAX_ASSERT(x, -FX16_ONE, FX16_ONE - 1);
	SDK_MINMAX_ASSERT(y, -FX16_ONE, FX16_ONE - 1);
	SDK_MINMAX_ASSERT(z, -FX16_ONE, FX16_ONE - 1);

#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_LIGHT_VECTOR, GX_PACK_LIGHTVECTOR_PARAM(lightID, x, y, z));
#else
	reg_G3_LIGHT_VECTOR = GX_PACK_LIGHTVECTOR_PARAM(lightID, x, y, z);
#endif
}

static inline void G3_LightColor (GXLightId lightID, GXRgb rgb)
{
	GX_LIGHTID_ASSERT(lightID);
	GXRGB_ASSERT(rgb);

#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_LIGHT_COLOR, GX_PACK_LIGHTCOLOR_PARAM(lightID, rgb));
#else
	reg_G3_LIGHT_COLOR = GX_PACK_LIGHTCOLOR_PARAM(lightID, rgb);
#endif
}

static inline void G3_Begin (GXBegin primitive)
{
	GX_BEGIN_ASSERT(primitive);
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_BEGIN, GX_PACK_BEGIN_PARAM(primitive));
#else
	reg_G3_BEGIN_VTXS = GX_PACK_BEGIN_PARAM(primitive);
#endif
}

static inline void G3_End (void)
{
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_END, 0);
#else
	reg_G3_END_VTXS = 0;
#endif
}

static inline void G3_SwapBuffers (GXSortMode am, GXBufferMode zw)
{
	GX_SORTMODE_ASSERT(am);
	GX_BUFFERMODE_ASSERT(zw);

#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_SWAP_BUFFERS, GX_PACK_SWAPBUFFERS_PARAM(am, zw));
#else
	reg_G3_SWAP_BUFFERS = GX_PACK_SWAPBUFFERS_PARAM(am, zw);
#endif
}

static inline void G3_ViewPort (int x1, int y1, int x2, int y2)
{
	GX_VIEWPORT_ASSERT(x1, y1, x2, y2);
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_VIEWPORT, GX_PACK_VIEWPORT_PARAM(x1, y1, x2, y2));
#else
	reg_G3_VIEWPORT = GX_PACK_VIEWPORT_PARAM(x1, y1, x2, y2);
#endif
}

static inline void G3_BoxTest (const GXBoxTestParam * box)
{
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_BOX_TEST, box->val[0]);
#else
	reg_G3_BOX_TEST = box->val[0];
#endif
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_BOX_TEST, box->val[1]);
#else
	reg_G3_BOX_TEST = box->val[1];
#endif
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_BOX_TEST, box->val[2]);
#else
	reg_G3_BOX_TEST = box->val[2];
#endif
}

static inline void G3_PositionTest (fx16 x, fx16 y, fx16 z)
{
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_POS_TEST, GX_FX16PAIR(x, y));
#else
	reg_G3_POS_TEST = GX_FX16PAIR(x, y);
#endif
#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_POS_TEST, (u32)(u16)z);
#else
	reg_G3_POS_TEST = (u32)(u16)z;
#endif
}

static inline void G3_VectorTest (fx16 x, fx16 y, fx16 z)
{
	SDK_MINMAX_ASSERT(x, -FX16_ONE, FX16_ONE - 1);
	SDK_MINMAX_ASSERT(y, -FX16_ONE, FX16_ONE - 1);
	SDK_MINMAX_ASSERT(z, -FX16_ONE, FX16_ONE - 1);

#if defined(SDK_PORT_3DS)
	NitroPort_GxDirectWrite(G3OP_VEC_TEST, GX_PACK_VECTORTEST_PARAM(x, y, z));
#else
	reg_G3_VEC_TEST = GX_PACK_VECTORTEST_PARAM(x, y, z);
#endif
}

#ifdef __cplusplus
}
#endif

#endif
