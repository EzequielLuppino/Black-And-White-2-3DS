/*
 * The port's own pictures (port_osd.h): the style's pieces (a box, a font)
 * and the frames-a-second counter.
 */
#include "port_osd.h"

#include <stddef.h>
#include <string.h>

/* -------------------------------------------------------------- drawing */

static uint16_t Rgb565(uint32_t c)
{
    return (uint16_t)((((c >> 16) & 0xF8u) << 8) | (((c >> 8) & 0xFCu) << 3) | ((c & 0xF8u) >> 3));
}

void PortOsd_Put(const PortOsdCanvas *c, int x, int y, uint32_t rgb)
{
    if (x >= 0 && x < c->w && y >= 0 && y < c->h) {
        c->px[y * c->stride + x] = Rgb565(rgb);
    }
}

void PortOsd_Rect(const PortOsdCanvas *c, int x0, int y0, int x1, int y1, uint32_t rgb)
{
    uint16_t v = Rgb565(rgb);
    int x, y;

    if (x0 < 0) {
        x0 = 0;
    }
    if (y0 < 0) {
        y0 = 0;
    }
    if (x1 >= c->w) {
        x1 = c->w - 1;
    }
    if (y1 >= c->h) {
        y1 = c->h - 1;
    }
    for (y = y0; y <= y1; y++) {
        for (x = x0; x <= x1; x++) {
            c->px[y * c->stride + x] = v;
        }
    }
}

void PortOsd_Box(const PortOsdCanvas *c, int x0, int y0, int x1, int y1, uint32_t outline, uint32_t fill,
                 uint32_t top, int hasTop, uint32_t shade, int shadeRows)
{
    int x, y, r;

    for (x = x0 + 1; x < x1; x++) {
        PortOsd_Put(c, x, y0, outline);
        PortOsd_Put(c, x, y1, outline);
    }
    for (y = y0 + 1; y < y1; y++) {
        PortOsd_Put(c, x0, y, outline);
        PortOsd_Put(c, x1, y, outline);
    }
    PortOsd_Rect(c, x0 + 1, y0 + 1, x1 - 1, y1 - 1, fill);
    if (hasTop) {
        for (x = x0 + 1; x < x1; x++) {
            PortOsd_Put(c, x, y0 + 1, top);
        }
    }
    for (r = 0; r < shadeRows; r++) {
        for (x = x0 + 1; x < x1; x++) {
            PortOsd_Put(c, x, y1 - 1 - r, shade);
        }
    }
}

/* ------------------------------------------------------------- the font */

typedef struct Glyph {
    char ch;
    const char *rows[PORT_OSD_GLYPH_H];
} Glyph;

static const Glyph sGlyphs[] = {
    { '0', { ".##.", "#..#", "#..#", "#.##", "#..#", "##.#", "#..#", "#..#", ".##." } },
    { '1', { "..#.", ".##.", "..#.", "..#.", "..#.", "..#.", "..#.", "..#.", ".###" } },
    { '2', { ".##.", "#..#", "...#", "...#", "..#.", ".#..", "#...", "#...", "####" } },
    { '3', { ".##.", "#..#", "...#", "...#", ".##.", "...#", "...#", "#..#", ".##." } },
    { '4', { "..##", ".#.#", ".#.#", "#..#", "#..#", "####", "...#", "...#", "...#" } },
    { '5', { "####", "#...", "#...", "###.", "...#", "...#", "...#", "#..#", ".##." } },
    { '6', { ".##.", "#..#", "#...", "#...", "###.", "#..#", "#..#", "#..#", ".##." } },
    { '7', { "####", "...#", "...#", "..#.", "..#.", ".#..", ".#..", ".#..", ".#.." } },
    { '8', { ".##.", "#..#", "#..#", "#..#", ".##.", "#..#", "#..#", "#..#", ".##." } },
    { '9', { ".##.", "#..#", "#..#", "#..#", ".###", "...#", "...#", "#..#", ".##." } },
    { 'A', { ".##.", "#..#", "#..#", "#..#", "####", "#..#", "#..#", "#..#", "#..#" } },
    { 'B', { "###.", "#..#", "#..#", "#..#", "###.", "#..#", "#..#", "#..#", "###." } },
    { 'C', { ".##.", "#..#", "#...", "#...", "#...", "#...", "#...", "#..#", ".##." } },
    { 'D', { "###.", "#..#", "#..#", "#..#", "#..#", "#..#", "#..#", "#..#", "###." } },
    { 'E', { "####", "#...", "#...", "#...", "###.", "#...", "#...", "#...", "####" } },
    { 'e', { "..#.", ".#..", "....", "....", ".##.", "#..#", "####", "#...", ".###" } },
    { 'F', { "####", "#...", "#...", "#...", "###.", "#...", "#...", "#...", "#..." } },
    { 'G', { ".##.", "#..#", "#...", "#...", "#.##", "#..#", "#..#", "#..#", ".###" } },
    { 'H', { "#..#", "#..#", "#..#", "#..#", "####", "#..#", "#..#", "#..#", "#..#" } },
    { 'I', { "###", ".#.", ".#.", ".#.", ".#.", ".#.", ".#.", ".#.", "###" } },
    { 'K', { "#..#", "#..#", "#.#.", "#.#.", "##..", "#.#.", "#.#.", "#..#", "#..#" } },
    { 'L', { "#...", "#...", "#...", "#...", "#...", "#...", "#...", "#...", "####" } },
    { 'M', { "#...#", "##.##", "#.#.#", "#.#.#", "#...#", "#...#", "#...#", "#...#", "#...#" } },
    { 'N', { "#..#", "#..#", "##.#", "##.#", "#.##", "#.##", "#..#", "#..#", "#..#" } },
    { 'O', { ".##.", "#..#", "#..#", "#..#", "#..#", "#..#", "#..#", "#..#", ".##." } },
    { 'P', { "###.", "#..#", "#..#", "#..#", "###.", "#...", "#...", "#...", "#..." } },
    { 'R', { "###.", "#..#", "#..#", "#..#", "###.", "#.#.", "#..#", "#..#", "#..#" } },
    { 'S', { ".##.", "#..#", "#...", "#...", ".##.", "...#", "...#", "#..#", ".##." } },
    { 'T', { "#####", "..#..", "..#..", "..#..", "..#..", "..#..", "..#..", "..#..", "..#.." } },
    { 'U', { "#..#", "#..#", "#..#", "#..#", "#..#", "#..#", "#..#", "#..#", ".##." } },
    { 'V', { "#...#", "#...#", "#...#", "#...#", "#...#", ".#.#.", ".#.#.", "..#..", "..#.." } },
    { 'W', { "#...#", "#...#", "#...#", "#...#", "#.#.#", "#.#.#", "#.#.#", "##.##", "#...#" } },
    { 'X', { "#..#", "#..#", "#..#", ".##.", ".##.", ".##.", "#..#", "#..#", "#..#" } },
    { 'Y', { "#...#", "#...#", ".#.#.", ".#.#.", "..#..", "..#..", "..#..", "..#..", "..#.." } },
    { '-', { ".....", ".....", ".....", ".....", ".###.", ".....", ".....", ".....", "....." } },
    { 'J', { "...#", "...#", "...#", "...#", "...#", "...#", "#..#", "#..#", ".##." } },
    { 'Q', { ".##.", "#..#", "#..#", "#..#", "#..#", "#..#", "#.##", "#..#", ".##." } },
    { 'Z', { "####", "...#", "...#", "..#.", ".##.", ".#..", "#...", "#...", "####" } },
    { '.', { ".", ".", ".", ".", ".", ".", ".", ".", "#" } },
    { ',', { "..", "..", "..", "..", "..", "..", "..", ".#", "#." } },
    { ':', { ".", ".", "#", ".", ".", ".", "#", ".", "." } },
    { '!', { "#", "#", "#", "#", "#", "#", "#", ".", "#" } },
    { '\'', { "#", "#", ".", ".", ".", ".", ".", ".", "." } },
    { '_', { "....", "....", "....", "....", "....", "....", "....", "....", "####" } },
    { '+', { "...", "...", "...", ".#.", "###", ".#.", "...", "...", "..." } },
    { '/', { "...#", "...#", "..#.", "..#.", ".#..", ".#..", "#...", "#...", "#..." } },
    { '(', { ".#", "#.", "#.", "#.", "#.", "#.", "#.", "#.", ".#" } },
    { ')', { "#.", ".#", ".#", ".#", ".#", ".#", ".#", ".#", "#." } },
    { '[', { "##", "#.", "#.", "#.", "#.", "#.", "#.", "#.", "##" } },
    { ']', { "##", ".#", ".#", ".#", ".#", ".#", ".#", ".#", "##" } },
    { '&', { ".#..", "#.#.", "#.#.", ".#..", ".#..", "#.#.", "#..#", "#.#.", ".#.#" } },
    { '?', { ".##.", "#..#", "...#", "...#", "..#.", ".#..", ".#..", "....", ".#.." } },
    { '>', { "#..", "#..", ".#.", ".#.", "..#", ".#.", ".#.", "#..", "#.." } },
    { '<', { "..#", "..#", ".#.", ".#.", "#..", ".#.", ".#.", "..#", "..#" } },
};

static const Glyph *GlyphOf(char ch)
{
    size_t i;

    for (i = 0; i < sizeof(sGlyphs) / sizeof(sGlyphs[0]); i++) {
        if (sGlyphs[i].ch == ch) {
            return &sGlyphs[i];
        }
    }
    return NULL;
}

static int GlyphWidth(const Glyph *g)
{
    return g != NULL ? (int)strlen(g->rows[0]) : 3;
}

int PortOsd_TextWidth(const char *s)
{
    int w = 0;

    for (; *s; s++) {
        w += GlyphWidth(GlyphOf(*s)) + (s[1] ? 1 : 0);
    }
    return w;
}

int PortOsd_Text(const PortOsdCanvas *c, int x, int y, const char *s, uint32_t rgb)
{
    for (; *s; s++) {
        const Glyph *g = GlyphOf(*s);
        int gx, gy, gw = GlyphWidth(g);

        if (g != NULL) {
            for (gy = 0; gy < PORT_OSD_GLYPH_H; gy++) {
                for (gx = 0; gx < gw; gx++) {
                    if (g->rows[gy][gx] == '#') {
                        PortOsd_Put(c, x + gx, y + gy, rgb);
                    }
                }
            }
        }
        x += gw + 1;
    }
    return x;
}

void PortOsd_TextOutlined(const PortOsdCanvas *c, int x, int y, const char *s, uint32_t rgb, uint32_t outline)
{
    PortOsd_Text(c, x - 1, y, s, outline);
    PortOsd_Text(c, x + 1, y, s, outline);
    PortOsd_Text(c, x, y - 1, s, outline);
    PortOsd_Text(c, x, y + 1, s, outline);
    PortOsd_Text(c, x, y, s, rgb);
}

/* ------------------------------------------------------------ the counter */

static volatile int sFps = -1;

void PortOsd_SetFps(int fps)
{
    __atomic_store_n(&sFps, fps, __ATOMIC_RELEASE);
}

int PortOsd_Fps(void)
{
    return __atomic_load_n(&sFps, __ATOMIC_ACQUIRE);
}

/* The counter's card, drawn on its own small picture, then put in the
 * upper screen's left 40 columns, black beside the DS's picture (320 wide
 * in the middle of the 400): "60 FPS", the number a value's red, FPS a
 * name's ink. */
#define FPS_X 2
#define FPS_Y 2
#define FPS_W 36
#define FPS_H 13
#define FB_H 240

int PortOsd_DrawTop(uint16_t *fb, int *x0, int *x1)
{
    static uint16_t px[FPS_W * FPS_H];
    const PortOsdCanvas c = { px, FPS_W, FPS_H, FPS_W };
    int fps = PortOsd_Fps(), x, y;
    char digits[4];

    *x0 = *x1 = 0;
    if (fb == NULL || fps < 0) {
        return 0;
    }
    if (fps > 999) {
        fps = 999;
    }
    if (fps >= 100) {
        digits[0] = (char)('0' + fps / 100);
        digits[1] = (char)('0' + fps / 10 % 10);
        digits[2] = (char)('0' + fps % 10);
        digits[3] = '\0';
    } else if (fps >= 10) {
        digits[0] = (char)('0' + fps / 10);
        digits[1] = (char)('0' + fps % 10);
        digits[2] = '\0';
    } else {
        digits[0] = (char)('0' + fps);
        digits[1] = '\0';
    }
    /* (the card's corners left as the screen is there: black) */
    memset(px, 0, sizeof(px));
    PortOsd_Box(&c, 0, 0, FPS_W - 1, FPS_H - 1, PORT_OSD_NAVY, PORT_OSD_FILL, PORT_OSD_TOP, 1, PORT_OSD_SHADE, 1);
    /* (the two parts centred together, a space between) */
    x = 1 + (FPS_W - 2 - (PortOsd_TextWidth(digits) + 4 + PortOsd_TextWidth("FPS"))) / 2;
    x = PortOsd_Text(&c, x, 2, digits, PORT_OSD_VALUE);
    (void)PortOsd_Text(&c, x + 3, 2, "FPS", PORT_OSD_INK);
    /* (into the framebuffer: a column of 240 a screen x, from the bottom) */
    for (x = 0; x < FPS_W; x++) {
        uint16_t *col = fb + (FPS_X + x) * FB_H;

        for (y = 0; y < FPS_H; y++) {
            col[FB_H - 1 - (FPS_Y + y)] = px[y * FPS_W + x];
        }
    }
    *x0 = FPS_X;
    *x1 = FPS_X + FPS_W;
    return 1;
}
