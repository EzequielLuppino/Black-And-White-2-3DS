/*
 * The compositor: the DS's two screens, with the 3D between the 2D layers.
 *
 * The 2D renderer (port_render2d.c) draws each engine's picture in two
 * layers: what is behind the 3D (under) and what is in front of it (over,
 * with each covering pixel's alpha over the 3D). This file puts the 3D
 * between them, applies the brightness effects and the master brightness,
 * and writes the DS's 256x192 picture. The 3DS program then blits it to
 * the framebuffer, at the screen's size.
 *
 * Plain C types only: the 3DS program includes this next to libctru, where
 * NitroSDK's headers can't go.
 */
#ifndef PORT_COMPOSE_H
#define PORT_COMPOSE_H

#include <stdint.h>

#include "nitro_port_render2d.h"

#ifdef __cplusplus
extern "C" {
#endif

#define COMPOSE_W 256
#define COMPOSE_H 192
/* The biggest screen a picture is blitted to (the upper screen's 400x240
 * at the DS's pixel size, or 320x240 at 1.25x). */
#define COMPOSE_MAX_W 400
#define COMPOSE_MAX_H 240

/* One screen's picture: under (the 2D behind the 3D), the 3D image
 * (RGB555 | 0x8000 where it covers, alpha 0-31 per pixel) and over (the 2D
 * in front, colour | 0x8000 where it covers, alpha 0-16 per pixel) into out
 * (256x192 RGB555). split's has3d, scroll3d, tint3d, eva, evb, evy and
 * masterBright decide how the 3D and the brightness effects go in. img3d
 * and alpha3d may be NULL (no 3D image yet). */
void NitroPort_ComposeScreen(const uint16_t *under, const NitroRender2DSplit *split,
                             const uint16_t *img3d, const uint8_t *alpha3d, uint16_t *out);

/* A 256x192 picture into a 3DS framebuffer, drawn at (left, top) `width` x
 * `height` screen pixels big (256x192 for the DS's size, 320x240 for the
 * 1.25x one). Each framebuffer pixel is the nearest picture pixel, through
 * `table` (DS RGB555 to the framebuffer's colour).
 *
 * The 3DS's framebuffer is stored rotated: each column of the screen,
 * bottom to top, is a run of 240 pixels (the screen's height). fbWidth is
 * that run (gfxGetFramebuffer's width, 240), not the screen's width: the
 * horizontal position picks the run, the vertical one the pixel in it. */
void NitroPort_ComposeBlit(uint16_t *fb, int fbWidth, const uint16_t *ds,
                           const uint16_t *table, int left, int top, int width, int height);

/* The same, for the two eyes of a stereo screen: the left eye's picture at
 * (left, top) and the right eye's at (right, top), each `width` x `height`
 * screen pixels big. */
void NitroPort_ComposeBlitStereo(uint16_t *fbLeft, uint16_t *fbRight, int fbWidth,
                                 const uint16_t *dsLeft, const uint16_t *dsRight, const uint16_t *table,
                                 int left, int right, int top, int width, int height);

#ifdef __cplusplus
}
#endif
#endif
