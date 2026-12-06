#ifndef PORT_CHEATS_H
#define PORT_CHEATS_H

/* The port's cheats and its quicker field menu (port/game/src/port_cheats.c).
 *
 * The cheat menu opens from the C-Gear's centre, in the field only: a list
 * on the upper screen in the game's own windows and font, like a script's
 * menu, with the game waiting meanwhile. Nothing in it reaches a battle or a
 * connection: the C-Gear isn't there in either. Its switches and the quick
 * start are settings.txt's (nitro_port_options.h), written when the menu
 * closes, so they stay on from one start to the next.
 *
 * The quick field menu (settings.txt's quick_menu, on unless set to 0): X
 * shows the field menu on the lower screen without stopping the game, an
 * entry is opened by touching it, and X again (or its return button) hides
 * it. Behind a cutscene, a talk or another event it goes dark, and it comes
 * back with the field. Battles and other screens never show it. */

#include "types.h"
#include "struct_decls.h"

/* The cheat menu's event (the C-Gear's centre touched). */
GameEvent *PortCheats_CreateMenuEvent(GameSystem *gsys);

/* The switches, read where the game would do otherwise. */
BOOL PortCheats_NoEncounters(void);
/* (on and R held) */
BOOL PortCheats_WalkThroughWalls(void);
BOOL PortCheats_AutoHeal(void);
/* How many tries a wild Pokemon's personality gets at being shiny. */
u32 PortCheats_ShinyRolls(u32 rolls);
/* No nickname question after a capture; EXP for a capture. */
BOOL PortCheats_SkipNickname(void);
BOOL PortCheats_CaptureExp(void);
/* Whether the start goes straight to the saved game (on, a save there, and L
 * not held). */
BOOL PortCheats_QuickStart(void);

/* The quick field menu: whether it's on, and X pressed in the field with no
 * event running. TRUE when it has handled X, with *event the event to run
 * (NULL for none); FALSE for the game's own field menu. */
BOOL PortQuickMenu_On(void);
BOOL PortQuickMenu_OnX(GameSystem *gsys, Field *field, GameEvent **event);
/* The field menu's screen: its touches count only while no event runs
 * (active), and it goes dark behind events. Called each frame before its
 * update. */
void PortQuickMenu_Frame(BOOL active);
BOOL PortQuickMenu_Active(void);
/* A field menu's screen made or gone (its darkness starts afresh). */
void PortQuickMenu_Reset(void);

#endif /* PORT_CHEATS_H */
