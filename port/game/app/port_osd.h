#ifndef POKEBW2_PORT_OSD_H
#define POKEBW2_PORT_OSD_H

#include <stdint.h>

/* The port's own pictures, at the 3DS's pixels, in the look of the
 * pokeplatinum-3ds port's menus (its lower-screen menu and options page: the
 * two ports are to look alike): a navy outline with its corners left out, a
 * light fill with a highlight row under its top and a shaded row over its
 * bottom, capitals in a small pixel font, dark ink for names and red for
 * values, green for what's chosen. The style's pieces draw on a canvas (any
 * RGB565 picture); the frames-a-second counter (settings.txt's fps_counter)
 * and the lower-screen menu (port_lowermenu.c) are made of them. Plain C. */

/* The style's colours (RGB888). */
#define PORT_OSD_RGB(r, g, b) (((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b))
#define PORT_OSD_BACK PORT_OSD_RGB(200, 208, 211)       /* behind everything */
#define PORT_OSD_EDGE_HI PORT_OSD_RGB(252, 253, 253)    /* the background's light edge */
#define PORT_OSD_NAVY PORT_OSD_RGB(7, 33, 54)           /* outlines */
#define PORT_OSD_WHITE PORT_OSD_RGB(246, 247, 250)      /* a panel's inner edge */
#define PORT_OSD_PANEL PORT_OSD_RGB(185, 199, 217)      /* a panel's inside */
#define PORT_OSD_COLUMN PORT_OSD_RGB(77, 100, 114)      /* the buttons' column */
#define PORT_OSD_COLUMN_DK PORT_OSD_RGB(60, 80, 94)
#define PORT_OSD_DIV_1 PORT_OSD_RGB(216, 223, 226)
#define PORT_OSD_DIV_2 PORT_OSD_RGB(230, 234, 237)
#define PORT_OSD_FILL PORT_OSD_RGB(244, 247, 254)       /* a card's or button's inside */
#define PORT_OSD_TOP PORT_OSD_RGB(252, 253, 255)        /* its highlight row */
#define PORT_OSD_SHADE PORT_OSD_RGB(189, 201, 222)      /* its shaded row */
#define PORT_OSD_DIVIDER PORT_OSD_RGB(164, 176, 182)    /* a button's icon from its name */
#define PORT_OSD_CELL PORT_OSD_RGB(232, 237, 246)       /* a button's icon's square */
#define PORT_OSD_INK PORT_OSD_RGB(18, 26, 38)           /* names */
#define PORT_OSD_INK_OFF PORT_OSD_RGB(150, 160, 170)    /* what can't be used now */
#define PORT_OSD_VALUE PORT_OSD_RGB(212, 59, 60)        /* values; a button's tab */
#define PORT_OSD_VALUE_HI PORT_OSD_RGB(246, 93, 77)
#define PORT_OSD_SEL PORT_OSD_RGB(46, 208, 155)         /* chosen */
#define PORT_OSD_SEL_SHADE PORT_OSD_RGB(24, 153, 115)
#define PORT_OSD_SEL_DIV PORT_OSD_RGB(26, 108, 95)
#define PORT_OSD_SEL_CELL PORT_OSD_RGB(40, 190, 142)
#define PORT_OSD_SEL_INK PORT_OSD_RGB(255, 255, 255)
#define PORT_OSD_SEL_OUTLINE PORT_OSD_RGB(0, 84, 64)

/* A picture to draw on: RGB565, rows from the top, stride pixels apart. */
typedef struct PortOsdCanvas {
    uint16_t *px;
    int w, h, stride;
} PortOsdCanvas;

void PortOsd_Put(const PortOsdCanvas *c, int x, int y, uint32_t rgb);
void PortOsd_Rect(const PortOsdCanvas *c, int x0, int y0, int x1, int y1, uint32_t rgb);
/* A box: the outline (corners left out), its fill, a highlight row under its
 * top (top, if hasTop) and shade rows over its bottom. Inclusive edges. */
void PortOsd_Box(const PortOsdCanvas *c, int x0, int y0, int x1, int y1, uint32_t outline, uint32_t fill,
                 uint32_t top, int hasTop, uint32_t shade, int shadeRows);
/* The font: capitals and digits 9 rows tall, 4 pixels wide (M, T, V, W, -
 * 5; I 3), a pixel apart; a space 3; 'e' a small accented e (POKéMON). */
#define PORT_OSD_GLYPH_H 9
int PortOsd_TextWidth(const char *s);
/* Drawn from (x, y), its top left; the x after it. */
int PortOsd_Text(const PortOsdCanvas *c, int x, int y, const char *s, uint32_t rgb);
void PortOsd_TextOutlined(const PortOsdCanvas *c, int x, int y, const char *s, uint32_t rgb, uint32_t outline);

/* The counter's value: the pictures a second, or -1 (none drawn). Any
 * thread. */
void PortOsd_SetFps(int fps);
int PortOsd_Fps(void);

/* Drawn into an upper-screen framebuffer as the 3DS's LCD reads it (RGB565,
 * 240 pixels a column from the screen's bottom, 400 columns from its left):
 * the counter in the top left corner, in the black left of the DS's picture.
 * The columns written, *x0 to *x1 - 1 (none: *x0 >= *x1), for the caller's
 * cache maintenance. 1 if it drew anything. */
int PortOsd_DrawTop(uint16_t *fb, int *x0, int *x1);

#endif /* POKEBW2_PORT_OSD_H */
