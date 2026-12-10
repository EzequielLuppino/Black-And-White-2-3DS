#ifndef POKEBW2_PORT_ROMPICK_H
#define POKEBW2_PORT_ROMPICK_H

#include <stddef.h>

/* The player's own game file: their Black 2 or White 2 (USA) cartridge
 * image (.nds, full or trimmed) anywhere on the SD card, chosen once in a
 * small file browser in the port's menu style (port_osd.h) and kept in
 * settings.txt (game_file). The game reads its files straight from it
 * (NitroPort_OpenRom). */

/* The cheap check of a chosen file, each start: its header is one of the
 * two games' (game code, header checksum, the size it says it uses) and the
 * file holds that much. 1 if so. */
int RomPick_QuickCheck(const char *path);

/* The browser, on both screens (gfx up, before the game's threads): the
 * player picks a .nds; its used part's SHA-1 is checked against the two
 * games'. The path ("sdmc:/...") in out; 1 when one passed, 0 if the
 * program is closing (HOME menu's close). */
int RomPick_Run(char *out, size_t outSize);

/* A newer save of this game from TWiLight Menu++ (beside the game file, in
 * its saves folder or by itself, NAME.sav, a raw 512 KB DS save as this
 * game's): if there's one that differs from savePath, is newer, and hasn't
 * been offered before (its checksum in seenPath), the player is asked
 * whether to use it; savePath is kept as savePath.before-twilight first.
 * Not asked with quickStart. 1 if it was imported. (gfx up, before the
 * game opens its save; TWiLight's file is only read.) */
int RomPick_OfferTwilightSave(const char *gameFile, const char *savePath, const char *seenPath, int quickStart);

#endif /* POKEBW2_PORT_ROMPICK_H */
