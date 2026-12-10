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
#include "save/memory_link_savedata.h"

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
/* The EXP a battle gives, times the multiplier (x1 when off). */
u32 PortCheats_MultiplyExp(u32 exp);
/* The party's Pokemon that didn't battle get half the EXP. */
BOOL PortCheats_PartyExpShare(void);
/* The trade evolutions happen on a level-up: a plain trade's at any level,
 * one with an item while holding it, Karrablast's and Shelmet's at any. */
BOOL PortCheats_TradeEvolution(void);
/* What needs another game on a DS (settings.txt's unlock_extras, on unless
 * 0): the Challenge Mode key counted as unlocked, and the Memory Link's
 * data filled in as from a finished Black save when none is linked. */
BOOL PortExtras_ChallengeKey(u32 key);
void PortExtras_FillMemoryLink(MemoryLinkSave *link);
/* Whether the start goes straight to the saved game (on, a save there, and L
 * not held). */
BOOL PortCheats_QuickStart(void);
/* (the debug harness's "warp ZONE": the next idle field frame flies the
 * player to the zone's landing place, as Fly does; never set in a release
 * build) */
void PortDebug_RequestWarp(int zoneId);
/* The following Pokemon (settings.txt's follower): the party's first
 * healthy Pokemon, as its walking field model (ARCID_TPOKE), an actor of
 * its own (PORT_FOLLOWER_UID, never saved) with the game's follow-the-
 * player move code. Each field frame: made behind the player, hidden in
 * events, taken away where it would be in the way (surfing, cycling, a
 * story companion walking with the player, the rail maps). */
#define PORT_FOLLOWER_UID 0xf0
void PortFollower_Frame(Field *field);
/* Fills a carrier object code's texture file with the icon of the species
 * it stands for, as it loads (field_actor_billboard.c) */
void PortFollower_PatchTexture(void *file, u16 objCode);
GameEvent *PortDebug_WarpEvent(GameSystem *gsys, Field *field);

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
/* Whether the player has the menu shown (opened with X, not hidden since);
 * set by its return button too. The menu put back, when it's wanted and the
 * lower screen is the C-Gear's again with the field free (after a save, a
 * battle, a script): the event, or NULL. */
BOOL PortQuickMenu_Wanted(void);
void PortQuickMenu_SetWanted(BOOL wanted);
GameEvent *PortQuickMenu_Restore(GameSystem *gsys, Field *field);
/* A field menu's screen made or gone (its darkness starts afresh). */
void PortQuickMenu_Reset(void);

#endif /* PORT_CHEATS_H */
