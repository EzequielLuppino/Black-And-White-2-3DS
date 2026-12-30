/*
 * The compositor: the DS's two screens, with the 3D between the 2D layers.
 * See port_compose.h. The formulas are the DS's own (melonDS's
 * ColorBlend5/ColorBlend4/ColorBrightnessUp/ColorBrightnessDown):
 *
 *   a 3D pixel's own alpha a (0-31) blends it with the 2D behind it by
 *   (a + 1) / 32: (src * (a + 1) + dst * (31 - a) + 16) >> 5;
 *   BLDCNT's effect 1 blends two layers by eva and evb, each 0-16:
 *   (src * eva + dst * evb) >> 4;
 *   effects 2 and 3 take a colour towards white or black by evy / 16;
 *   MASTER_BRIGHT fades the whole picture the same way, by its factor
 *   (clamped to 16).
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "port_compose.h"

#define W COMPOSE_W
#define H COMPOSE_H

/* The DS's 3D-layer blend (melonDS's ColorBlend5): the 3D pixel's alpha
 * (0-31) over the 2D behind it. */
static uint16_t Blend3D(uint16_t src, uint16_t dst, int a)
{
    int eva = a + 1;
    int evb = 32 - eva;
    int r, g, b;

    if (eva >= 32) {
        return src;
    }
    r = ((src & 31) * eva + (dst & 31) * evb + 16) >> 5;
    g = (((src >> 5) & 31) * eva + ((dst >> 5) & 31) * evb + 16) >> 5;
    b = (((src >> 10) & 31) * eva + ((dst >> 10) & 31) * evb + 16) >> 5;
    return (uint16_t)(r | (g << 5) | (b << 10));
}

/* BLDCNT's effect 1: a and b by ea and eb sixteenths, each part clamped. */
static uint16_t Blend16(uint16_t a, uint16_t b, int ea, int eb)
{
    int r = ((a & 31) * ea + (b & 31) * eb) >> 4;
    int g = (((a >> 5) & 31) * ea + ((b >> 5) & 31) * eb) >> 4;
    int bl = (((a >> 10) & 31) * ea + ((b >> 10) & 31) * eb) >> 4;

    if (r > 31) {
        r = 31;
    }
    if (g > 31) {
        g = 31;
    }
    if (bl > 31) {
        bl = 31;
    }
    return (uint16_t)(r | (g << 5) | (bl << 10));
}

/* BLDCNT's effect 2: towards white by evy / 16. */
static uint16_t Brighten(uint16_t c, int evy)
{
    int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;

    r += ((31 - r) * evy) >> 4;
    g += ((31 - g) * evy) >> 4;
    b += ((31 - b) * evy) >> 4;
    return (uint16_t)(r | (g << 5) | (b << 10));
}

/* BLDCNT's effect 3: towards black by evy / 16. */
static uint16_t Darken(uint16_t c, int evy)
{
    int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;

    r -= (r * evy) >> 4;
    g -= (g * evy) >> 4;
    b -= (b * evy) >> 4;
    return (uint16_t)(r | (g << 5) | (b << 10));
}

/* (the CPU's composes by kind: the 2D as it is, a whole fade's fill, a fade
 * over the 2D alone, the rest; main_3ds.c's [present] line) */
unsigned NitroPort_ComposeKinds[4];
/* (the last compose's kind (0-3, as NitroPort_ComposeKinds), its fade's
 * mode and factor, a fill's colour: for the present's tag, main_3ds.c) */
int NitroPort_ComposeLastKind, NitroPort_ComposeLastMode, NitroPort_ComposeLastFactor;
unsigned NitroPort_ComposeLastColor;

void NitroPort_ComposeScreen(const uint16_t *under, const NitroRender2DSplit *split,
                             const uint16_t *img3d, const uint8_t *alpha3d, uint16_t *out)
{
    int has3d = split->has3d != 0;
    int hasImage = has3d && img3d != NULL && alpha3d != NULL;
    int hasOver = has3d && split->over != NULL && split->overAlpha != NULL;
    int mbMode = (split->masterBright >> 14) & 3;
    int mbFactor = split->masterBright & 31;
    int y, x;

    if (mbFactor > 16) {
        mbFactor = 16;
    }
    if (!hasImage && !hasOver && (mbFactor == 0 || (mbMode != 1 && mbMode != 2))) {
        /* (nothing over the 2D and no fade: the picture is the 2D) */
        memcpy(out, under, (size_t)W * H * sizeof(*out));
        NitroPort_ComposeKinds[0]++;
        NitroPort_ComposeLastKind = 0;
        return;
    }
    if (mbFactor == 16 && (mbMode == 1 || mbMode == 2)) {
        /* (a whole fade: white or black, whatever is under it, as Brighten
         * and Darken give at 16. Each pixel worked out was 2-3 ms of each
         * of a fade's frames on an Old 3DS, 2026-12-29) */
        uint16_t c = mbMode == 1 ? 0x7FFFu : 0u;
        int i;

        if (c == 0) {
            memset(out, 0, (size_t)W * H * sizeof(*out));
        } else {
            for (i = 0; i < W * H; i++) {
                out[i] = c;
            }
        }
        NitroPort_ComposeKinds[1]++;
        NitroPort_ComposeLastKind = 1;
        NitroPort_ComposeLastColor = c;
        return;
    }
    if (!hasImage && !hasOver) {
        /* (a fade over the 2D alone: Brighten or Darken through tables made
         * for this frame's factor, red and green together, then blue: the
         * same colours, two look-ups a pixel) */
        static uint16_t rg[1024], bl[32];
        static int tabMode = -1, tabFactor = -1;
        int i;

        if (tabMode != mbMode || tabFactor != mbFactor) {
            for (i = 0; i < 1024; i++) {
                uint16_t v = mbMode == 1 ? Brighten((uint16_t)i, mbFactor) : Darken((uint16_t)i, mbFactor);

                rg[i] = (uint16_t)(v & 0x3FFu);
            }
            for (i = 0; i < 32; i++) {
                uint16_t v = mbMode == 1 ? Brighten((uint16_t)(i << 10), mbFactor) : Darken((uint16_t)(i << 10), mbFactor);

                bl[i] = (uint16_t)(v & 0x7C00u);
            }
            tabMode = mbMode;
            tabFactor = mbFactor;
        }
        for (i = 0; i < W * H; i++) {
            uint16_t c = under[i];

            out[i] = (uint16_t)(rg[c & 0x3FFu] | bl[(c >> 10) & 31u]);
        }
        NitroPort_ComposeKinds[2]++;
        NitroPort_ComposeLastKind = 2;
        NitroPort_ComposeLastMode = mbMode;
        NitroPort_ComposeLastFactor = mbFactor;
        return;
    }
    NitroPort_ComposeKinds[3]++;
    NitroPort_ComposeLastKind = 3;
    for (y = 0; y < H; y++) {
        int scroll = split->scroll3dLines && y < H ? split->scroll3dLine[y] : split->scroll3d;

        for (x = 0; x < W; x++) {
            int i = y * W + x;
            uint16_t c = under[i];

            if (hasImage) {
                int sx = (x + scroll) & 0x1FF;

                if (sx < W) {
                    int j = y * W + sx;

                    if (img3d[j] & 0x8000) {
                        c = Blend3D((uint16_t)(img3d[j] & 0x7FFF), c, alpha3d[j]);
                        if (split->tint3d == 2) {
                            c = Brighten(c, split->evy);
                        } else if (split->tint3d == 3) {
                            c = Darken(c, split->evy);
                        }
                        /* (BLDCNT's alpha blending, effect 1, isn't done
                         * again by EVA and EVB: a 3D pixel blends with the
                         * layer behind by its own alpha alone, as the DS
                         * does (GBATEK; the GPU compositor's the same). With
                         * EVA = EVB = 0, the professor and her Pokemon in
                         * the introduction came out black.) */
                    }
                }
            }
            if (hasOver && (split->over[i] & 0x8000)) {
                uint16_t o = (uint16_t)(split->over[i] & 0x7FFF);
                int a = split->overAlpha[i];

                c = a >= 16 ? o : Blend16(o, c, a, 16 - a);
            }
            if (mbFactor != 0 && (mbMode == 1 || mbMode == 2)) {
                c = mbMode == 1 ? Brighten(c, mbFactor) : Darken(c, mbFactor);
            }
            out[i] = c;
        }
    }
}

/* One picture into a framebuffer of fbHeight rows (the framebuffer is
 * stored rotated: each column, bottom to top): each screen pixel the
 * nearest picture pixel, through the colour table. The nearest-pixel
 * columns and rows are worked out once (the ARM11 has no divide
 * instruction, and a divide a pixel was most of a frame). */
/* BlitOne at the port's own size, 1.25 times (320x240 from 256x192, from
 * the framebuffer's first row): the same nearest pixels, worked out in
 * groups. Five screen columns take source columns 4k, 4k, 4k+1, 4k+2,
 * 4k+3 (x * 4 / 5), so the repeated one is the column before, copied; down
 * a column, five screen pixels take source rows 4k, 4k, 4k+1, 4k+2, 4k+3
 * the same way. Four table lookups make five pixels, with no index tables:
 * the blit was a lookup and two index loads a screen pixel. */
static void BlitFiveFourths(uint16_t *fb, int fbWidth, const uint16_t *ds, const uint16_t *table, int left)
{
    int x;

    for (x = 0; x < 320; x++) {
        uint16_t *column = fb + (size_t)(left + x) * (size_t)fbWidth;

        if (x % 5 == 1) {
            /* (the same source column as the one before) */
            memcpy(column + fbWidth - 240, column - fbWidth + fbWidth - 240, 240 * sizeof(uint16_t));
        } else {
            const uint16_t *src = ds + x * 4 / 5;
            uint16_t *p = column + fbWidth - 1;   /* (the screen's top row: the column's end) */
            int k;

            for (k = 0; k < 48; k++) {
                uint16_t c0 = table[src[0] & 0x7FFF];
                uint16_t c1 = table[src[W] & 0x7FFF];
                uint16_t c2 = table[src[2 * W] & 0x7FFF];
                uint16_t c3 = table[src[3 * W] & 0x7FFF];

                p[0] = c0;
                p[-1] = c0;
                p[-2] = c1;
                p[-3] = c2;
                p[-4] = c3;
                p -= 5;
                src += 4 * W;
            }
        }
    }
}

static void BlitOne(uint16_t *fb, int fbWidth, const uint16_t *ds, const uint16_t *table, int left, int top,
                    int width, int height)
{
    uint8_t xs[COMPOSE_MAX_W], ys[COMPOSE_MAX_H];
    int x, y;

    if (width == 320 && height == 240 && top == 0 && fbWidth >= 240) {
        BlitFiveFourths(fb, fbWidth, ds, table, left);
        return;
    }
    if (width > COMPOSE_MAX_W) {
        width = COMPOSE_MAX_W;
    }
    if (height > COMPOSE_MAX_H) {
        height = COMPOSE_MAX_H;
    }
    for (x = 0; x < width; x++) {
        xs[x] = (uint8_t)(x * W / width);
    }
    for (y = 0; y < height; y++) {
        ys[y] = (uint8_t)(y * H / height);
    }
    for (x = 0; x < width; x++) {
        uint16_t *column = fb + (size_t)(left + x) * (size_t)fbWidth;
        int px = xs[x];

        for (y = 0; y < height; y++) {
            column[fbWidth - 1 - (top + y)] = table[ds[ys[y] * W + px] & 0x7FFF];
        }
    }
}

void NitroPort_ComposeBlit(uint16_t *fb, int fbWidth, const uint16_t *ds,
                           const uint16_t *table, int left, int top, int width, int height)
{
    BlitOne(fb, fbWidth, ds, table, left, top, width, height);
}

void NitroPort_ComposeBlitStereo(uint16_t *fbLeft, uint16_t *fbRight, int fbWidth,
                                 const uint16_t *dsLeft, const uint16_t *dsRight, const uint16_t *table,
                                 int left, int right, int top, int width, int height)
{
    BlitOne(fbLeft, fbWidth, dsLeft, table, left, top, width, height);
    BlitOne(fbRight, fbWidth, dsRight, table, right, top, width, height);
}
