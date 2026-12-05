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

#endif /* POKEBW2_PORT_ROMPICK_H */
