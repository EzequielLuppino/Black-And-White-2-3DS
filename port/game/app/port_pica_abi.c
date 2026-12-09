/*
 * libctru's structs, as libctru itself lays them out.
 *
 * The port is compiled with -fno-short-enums (the DS's code expects enums
 * the size of an int); devkitARM's libraries, libctru among them, with the
 * toolchain's default, short enums (ARM EABI: as small as their values
 * allow). A struct with an enum field is then a different size on the two
 * sides: DVLE_s is (its type, its geometry shader mode). The port's own
 * &dvlb->DVLE[1] pointed into the middle of libctru's DVLE[0..1], whose
 * "type" there wasn't a vertex shader's: shaderProgramSetVsh failed with
 * -2, and the sun shadows' two programs (DVLE 1 and 2) never set up on a
 * 3DS (DVLE 0, at the start of the array, did).
 *
 * This file is compiled without -fno-short-enums (game/Makefile), so its
 * DVLE_s is libctru's.
 */
#include <3ds.h>
#include <citro3d.h>
#include <string.h>

/* (declared in port_pica.h, not included here: its headers are the port's) */
void *NitroPort_PicaDvle(void *dvlb, unsigned index);
unsigned NitroPort_PicaDvleSize(void);
unsigned NitroPort_PicaFrameBufSize(void);
int NitroPort_PicaFrameBufWithDepth(void *out, unsigned outSize, const void *target, void *depth);
int NitroPort_PicaTargetSetDepth(void *target, void *depth, unsigned height);
int NitroPort_PicaFrameBufMake(void *out, unsigned outSize, void *color, void *depth, unsigned width,
                               unsigned height, int rgb565);

void *NitroPort_PicaDvle(void *dvlb, unsigned index)
{
    DVLB_s *b = dvlb;
    return b && index < b->numDVLE ? &b->DVLE[index] : NULL;
}

unsigned NitroPort_PicaDvleSize(void)
{
    return (unsigned)sizeof(DVLE_s);
}

/* C3D_FrameBuf has enum fields too (its colour and depth formats): 16
 * bytes here, 24 in the port. A copy of a render target's, with another
 * depth/stencil buffer (D24S8), in libctru's layout: into out (outSize
 * bytes, NitroPort_PicaFrameBufSize or more). */
unsigned NitroPort_PicaFrameBufSize(void)
{
    return (unsigned)sizeof(C3D_FrameBuf);
}

int NitroPort_PicaFrameBufWithDepth(void *out, unsigned outSize, const void *target, void *depth)
{
    const C3D_RenderTarget *t = target;
    C3D_FrameBuf *fb = out;
    if (!out || !t || outSize < sizeof(C3D_FrameBuf)) return 0;
    *fb = t->frameBuf;
    C3D_FrameBufDepth(fb, depth, GPU_RB_DEPTH24_STENCIL8);
    return 1;
}

/* One of buffers the caller has: RGBA8 (rgb565: RGB565) colour, D24S8
 * depth/stencil. */
int NitroPort_PicaFrameBufMake(void *out, unsigned outSize, void *color, void *depth, unsigned width,
                               unsigned height, int rgb565)
{
    C3D_FrameBuf *fb = out;
    if (!out || !color || !depth || outSize < sizeof(C3D_FrameBuf)) return 0;
    memset(fb, 0, sizeof(*fb));
    C3D_FrameBufAttrib(fb, (u16)width, (u16)height, false);
    C3D_FrameBufColor(fb, color, rgb565 ? GPU_RB_RGB565 : GPU_RB_RGBA8);
    C3D_FrameBufDepth(fb, depth, GPU_RB_DEPTH24_STENCIL8);
    return 1;
}

/* A render target's own depth/stencil buffer (D24S8), and its rows (fewer
 * than its texture's: the 3D's ring at twice the width), in libctru's
 * layout. citro3d's inline C3D_FrameBufDepth compiled in the port wrote
 * the format and the write mask where the port's layout has them, past
 * libctru's: the depth taken as another format, never written, and on a
 * 3DS no 3D at all (Azahar drew it), 2026-12-09. */
int NitroPort_PicaTargetSetDepth(void *target, void *depth, unsigned height)
{
    C3D_RenderTarget *t = target;
    if (!t || !depth) return 0;
    t->frameBuf.height = (u16)height;
    C3D_FrameBufDepth(&t->frameBuf, depth, GPU_RB_DEPTH24_STENCIL8);
    return 1;
}
