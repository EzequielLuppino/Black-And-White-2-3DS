/*
 * The lower screen as a menu (port_lowermenu.h): its picture, in the
 * port's style (port_osd.h), and its touches.
 */
#include "port_lowermenu.h"
#include "port_osd.h"

#include <string.h>

#define W LOWERMENU_W
#define H LOWERMENU_H

static volatile int sOn;
static int sSelected = -1;   /* the game's cursor */
static int sHeld = -1;       /* the button a finger is on */
/* The touch began: -1 none, 0 on the frame, 1 in the panel, 2 on a button. */
static int sTouchIn = -1;
static int sTouchButton = -1;
static volatile int sPress = -1;

/* The picture: drawn into sDraw, then copied to sPicture under the lock
 * (the GPU's thread copies it out). */
static uint16_t sDraw[W * H], sPicture[W * H];
static volatile uint32_t sSerial;
static volatile int sLock;
static int sDirty = 1;

static void Lock(void)
{
    while (__atomic_exchange_n(&sLock, 1, __ATOMIC_ACQUIRE)) {
    }
}

static void Unlock(void)
{
    __atomic_store_n(&sLock, 0, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------- the frame
 * The column: the buttons (outline x 250-316, 28 rows each, 31 apart from
 * row 4), each with its icon's square (x 251-274), a divider (275), its name
 * (277-313) and a red tab at its right edge (314-315); a line under them,
 * then the two squares. */
#define BTN_X0 250
#define BTN_X1 316
#define BTN_Y(i) (4 + 31 * (i))
#define BTN_H 28
#define ICON_X0 251
#define ICON_X1 274
#define DIVIDER_X 275
#define LABEL_X0 277
#define LABEL_X1 313
static const int sSquares[2][4] = { { 250, 199, 282, 231 }, { 285, 199, 317, 231 } };
static const char *const sNames[LOWERMENU_BUTTONS] = { "POKeMON", "POKeDEX", "BAG", "TRAINER", "SAVE", "OPTIONS" };

static void Draw(void)
{
    const PortOsdCanvas c = { sDraw, W, H, W };
    int i, x, y;

    /* The background, its light top and left edges. */
    PortOsd_Rect(&c, 0, 0, W - 1, H - 1, PORT_OSD_BACK);
    for (x = 0; x < 246; x++) {
        PortOsd_Put(&c, x, 0, PORT_OSD_EDGE_HI);
    }
    for (y = 0; y < H; y++) {
        PortOsd_Put(&c, 0, y, PORT_OSD_EDGE_HI);
    }
    /* The panel: a navy outline, white inside it, the DS's picture (the GPU
     * draws it there) inside that. */
    PortOsd_Box(&c, LOWERMENU_PANEL_X - 2, LOWERMENU_PANEL_Y - 2, LOWERMENU_PANEL_X + LOWERMENU_PANEL_W + 1,
                LOWERMENU_PANEL_Y + LOWERMENU_PANEL_H + 1, PORT_OSD_NAVY, PORT_OSD_PANEL, 0, 0, 0, 0);
    PortOsd_Rect(&c, LOWERMENU_PANEL_X - 1, LOWERMENU_PANEL_Y - 1, LOWERMENU_PANEL_X + LOWERMENU_PANEL_W,
                 LOWERMENU_PANEL_Y + LOWERMENU_PANEL_H, PORT_OSD_WHITE);
    PortOsd_Rect(&c, LOWERMENU_PANEL_X, LOWERMENU_PANEL_Y, LOWERMENU_PANEL_X + LOWERMENU_PANEL_W - 1,
                 LOWERMENU_PANEL_Y + LOWERMENU_PANEL_H - 1, 0);
    /* The column. */
    for (y = 0; y < H; y++) {
        PortOsd_Put(&c, 246, y, PORT_OSD_DIV_1);
        PortOsd_Put(&c, 247, y, PORT_OSD_NAVY);
        PortOsd_Put(&c, 248, y, PORT_OSD_DIV_2);
        PortOsd_Put(&c, 319, y, PORT_OSD_NAVY);
    }
    PortOsd_Rect(&c, 249, 0, 318, H - 1, PORT_OSD_COLUMN);
    for (x = 249; x < 319; x++) {
        PortOsd_Put(&c, x, 192, PORT_OSD_NAVY);
        PortOsd_Put(&c, x, 193, PORT_OSD_COLUMN_DK);
    }
    /* The buttons. */
    for (i = 0; i < LOWERMENU_BUTTONS; i++) {
        int y0 = BTN_Y(i), y1 = y0 + BTN_H - 1, sel = i == sSelected || i == sHeld;
        int tx = LABEL_X0 + (LABEL_X1 - LABEL_X0 + 1 - PortOsd_TextWidth(sNames[i])) / 2;
        int ty = y0 + (BTN_H - PORT_OSD_GLYPH_H) / 2;

        PortOsd_Box(&c, BTN_X0, y0, BTN_X1, y1, PORT_OSD_NAVY, sel ? PORT_OSD_SEL : PORT_OSD_FILL,
                    sel ? PORT_OSD_SEL : PORT_OSD_TOP, 1, sel ? PORT_OSD_SEL_SHADE : PORT_OSD_SHADE, 2);
        /* (the icon's square, and its divider) */
        PortOsd_Rect(&c, ICON_X0, y0 + 1, ICON_X1, y1 - 1, sel ? PORT_OSD_SEL_CELL : PORT_OSD_CELL);
        for (y = y0 + 1; y < y1; y++) {
            PortOsd_Put(&c, DIVIDER_X, y, sel ? PORT_OSD_SEL_DIV : PORT_OSD_DIVIDER);
        }
        /* (the red tab at the right edge) */
        PortOsd_Rect(&c, 314, y0 + 1, 315, y1 - 1, PORT_OSD_VALUE);
        PortOsd_Put(&c, 314, y0 + 1, PORT_OSD_VALUE_HI);
        if (sel) {
            PortOsd_TextOutlined(&c, tx, ty, sNames[i], PORT_OSD_SEL_INK, PORT_OSD_SEL_OUTLINE);
        } else {
            PortOsd_Text(&c, tx, ty, sNames[i], PORT_OSD_INK);
        }
    }
    /* The two squares (the registered items: empty for now). */
    for (i = 0; i < 2; i++) {
        int sel = sHeld == LOWERMENU_ITEM1 + i;

        PortOsd_Box(&c, sSquares[i][0], sSquares[i][1], sSquares[i][2], sSquares[i][3], PORT_OSD_NAVY,
                    sel ? PORT_OSD_SEL : PORT_OSD_FILL, sel ? PORT_OSD_SEL : PORT_OSD_TOP, 1,
                    sel ? PORT_OSD_SEL_SHADE : PORT_OSD_SHADE, 2);
    }
}

/* Drawn again if anything changed, and handed over. */
static void Redraw(void)
{
    if (!sDirty) {
        return;
    }
    sDirty = 0;
    Draw();
    Lock();
    memcpy(sPicture, sDraw, sizeof(sPicture));
    __atomic_add_fetch(&sSerial, 1u, __ATOMIC_RELEASE);
    Unlock();
}

/* --------------------------------------------------------------- the API */

void LowerMenu_SetOn(int on)
{
    on = on != 0;
    if (sOn != on) {
        sOn = on;
        sDirty = 1;
        sHeld = -1;
        sTouchIn = -1;
        Redraw();
    }
}

int LowerMenu_On(void)
{
    return sOn;
}

void LowerMenu_Select(int button)
{
    if (sSelected != button) {
        sSelected = button;
        sDirty = 1;
        Redraw();
    }
}

uint32_t LowerMenu_Serial(void)
{
    return __atomic_load_n(&sSerial, __ATOMIC_ACQUIRE);
}

void LowerMenu_CopyTiled(uint16_t *dst)
{
    static const uint8_t tileX[8] = { 0, 1, 4, 5, 16, 17, 20, 21 };
    static const uint8_t tileY[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };
    int x, y;

    Lock();
    for (y = 0; y < H; y++) {
        int ty = 255 - y;
        uint16_t *row = dst + (ty >> 3) * (64 * 64) + tileY[ty & 7];
        const uint16_t *src = sPicture + y * W;

        for (x = 0; x < W; x++) {
            row[(x >> 3) * 64 + tileX[x & 7]] = src[x];
        }
    }
    Unlock();
}

/* Which button (x, y) is on, or -1. */
static int ButtonAt(int x, int y)
{
    int i;

    for (i = 0; i < LOWERMENU_BUTTONS; i++) {
        if (x >= BTN_X0 && x <= BTN_X1 && y >= BTN_Y(i) && y < BTN_Y(i) + BTN_H) {
            return i;
        }
    }
    for (i = 0; i < 2; i++) {
        if (x >= sSquares[i][0] && x <= sSquares[i][2] && y >= sSquares[i][1] && y <= sSquares[i][3]) {
            return LOWERMENU_ITEM1 + i;
        }
    }
    return -1;
}

static int PanelAt(int x, int y, int *dsX, int *dsY)
{
    int px = x - LOWERMENU_PANEL_X, py = y - LOWERMENU_PANEL_Y;

    if (px < 0 || px >= LOWERMENU_PANEL_W || py < 0 || py >= LOWERMENU_PANEL_H) {
        return 0;
    }
    *dsX = px * 256 / LOWERMENU_PANEL_W;
    *dsY = py * 192 / LOWERMENU_PANEL_H;
    return 1;
}

int LowerMenu_Touch(int down, int x, int y, int *dsX, int *dsY)
{
    int held = -1, game = 0;

    if (!sOn) {
        return 0;
    }
    if (down) {
        if (sTouchIn < 0) {
            /* (where it began says whose it is till it's let go) */
            int b = ButtonAt(x, y);

            if (PanelAt(x, y, dsX, dsY)) {
                sTouchIn = 1;
            } else if (b >= 0) {
                sTouchIn = 2;
                sTouchButton = b;
            } else {
                sTouchIn = 0;
            }
        }
        if (sTouchIn == 1) {
            /* (a drag out of the panel: held at its edge) */
            int cx = x < LOWERMENU_PANEL_X ? LOWERMENU_PANEL_X
                     : x >= LOWERMENU_PANEL_X + LOWERMENU_PANEL_W ? LOWERMENU_PANEL_X + LOWERMENU_PANEL_W - 1 : x;
            int cy = y < LOWERMENU_PANEL_Y ? LOWERMENU_PANEL_Y
                     : y >= LOWERMENU_PANEL_Y + LOWERMENU_PANEL_H ? LOWERMENU_PANEL_Y + LOWERMENU_PANEL_H - 1 : y;

            game = PanelAt(cx, cy, dsX, dsY);
        } else if (sTouchIn == 2 && ButtonAt(x, y) == sTouchButton) {
            held = sTouchButton;
        }
    } else {
        if (sTouchIn == 2 && sHeld == sTouchButton && sHeld >= 0) {
            __atomic_store_n(&sPress, sHeld, __ATOMIC_RELEASE);
        }
        sTouchIn = -1;
        sTouchButton = -1;
    }
    if (held != sHeld) {
        sHeld = held;
        sDirty = 1;
    }
    Redraw();
    return game;
}

int LowerMenu_TakePress(void)
{
    return __atomic_exchange_n(&sPress, -1, __ATOMIC_ACQ_REL);
}
