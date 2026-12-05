#ifndef POKEBW2_PORT_LOWERMENU_H
#define POKEBW2_PORT_LOWERMENU_H

#include <stdint.h>

/* The lower screen as a menu (settings.txt's lower_menu), after the
 * pokeplatinum-3ds port's: the port's own picture at the 3DS's 320 x 240, a
 * panel on the left with the DS's lower screen in it at 15/16 of its size
 * (the C-Gear, in the field), and a column of buttons on the right, BW2's
 * field menu's entries (POKeMON, POKeDEX, BAG, TRAINER, SAVE, OPTIONS), over
 * two squares (the registered items, later). Drawn here on the CPU when it
 * changes (on, off, the button a finger or the game's cursor is on); the GPU
 * draws it, and the DS's lower screen into the panel (port_gx3d_pica.c).
 * Touches in the panel are the game's, at the DS's pixel under them; on a
 * button, a press when let go on it (LowerMenu_TakePress). Plain C. */

#define LOWERMENU_W 320
#define LOWERMENU_H 240
/* Where the DS's lower screen goes: 256 x 192 drawn 240 x 180. */
#define LOWERMENU_PANEL_X 3
#define LOWERMENU_PANEL_Y 30
#define LOWERMENU_PANEL_W 240
#define LOWERMENU_PANEL_H 180

enum {
    LOWERMENU_POKEMON,
    LOWERMENU_POKEDEX,
    LOWERMENU_BAG,
    LOWERMENU_TRAINER,
    LOWERMENU_SAVE,
    LOWERMENU_OPTIONS,
    LOWERMENU_BUTTONS,
    LOWERMENU_ITEM1 = LOWERMENU_BUTTONS,   /* (the two squares) */
    LOWERMENU_ITEM2,
    LOWERMENU_COUNT
};

/* On or off (shown instead of the DS's lower screen at 1.25 times). */
void LowerMenu_SetOn(int on);
int LowerMenu_On(void);

/* The game's cursor on a button (-1: none). */
void LowerMenu_Select(int button);

/* The picture's count of changes; and the picture itself, written into
 * dst as the GPU reads a 512 x 256 RGB565 texture (8 x 8 tiles, Z order in
 * each, the rows of tiles from the bottom: the picture's row y is the
 * texture's row 255 - y). Any thread. */
uint32_t LowerMenu_Serial(void);
void LowerMenu_CopyTiled(uint16_t *dst);

/* The screen touched at (x, y) of the 320 x 240 (down: 1 while touched, 0
 * when let go). 1 with the DS's lower screen's (*dsX, *dsY) when the touch
 * is the game's (it began in the panel); else 0. The game's thread. */
int LowerMenu_Touch(int down, int x, int y, int *dsX, int *dsY);

/* A button pressed (let go on) and not taken yet, or -1. */
int LowerMenu_TakePress(void);

#endif /* POKEBW2_PORT_LOWERMENU_H */
