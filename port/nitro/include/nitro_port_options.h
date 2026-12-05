#ifndef NITRO_PORT_OPTIONS_H
#define NITRO_PORT_OPTIONS_H

/* The port's own settings, kept in a text file beside the save
 * (settings.txt: a "name value" line each, '#' starts a comment), read once
 * at the start. There is no page to change them in the game yet: the file
 * is the way, and one with every setting at its default, explained, is
 * written when there is none. A future options page (after the
 * pokeplatinum-3ds port's, for the two ports to look alike) sets them with
 * NitroPort_OptionSet and keeps them with NitroPort_OptionsSave. */

enum {
    NITRO_OPT_FPS_COUNTER,   /* 0 off, 1 on: the frames a second in the upper screen's corner */
    NITRO_OPT_LOWER_MENU,    /* 0 off, 1 on: the lower screen as a menu (in progress) */
    NITRO_OPT_WFC_PORT_SHIFT, /* added to the ports under 1024 of the DNS server's address (a local server) */
    NITRO_OPT_COUNT
};

/* The setting's value (its default until the file is read). */
int NitroPort_Option(int id);
/* (a page's, later) Changed, kept within its values; saved by the next
 * NitroPort_OptionsSave. */
void NitroPort_OptionSet(int id, int value);
/* The file read, its path kept for saving; a missing one written with the
 * defaults. 1 if it was read. */
int NitroPort_OptionsLoad(const char *path);
/* Written if a setting changed since it was read. 1 if written, or nothing
 * to write. */
int NitroPort_OptionsSave(void);

/* The player's game file (their own Black 2 / White 2 .nds), its path on
 * the SD card ("sdmc:/..."), "" if none chosen yet: settings.txt's
 * game_file line, the rest of the line. Set by the file picker
 * (port_rompick.c), saved by the next NitroPort_OptionsSave. */
const char *NitroPort_GameFile(void);
void NitroPort_SetGameFile(const char *path);

/* The DNS server of the game's Wi-Fi connection (settings.txt's wfc_dns, a
 * dotted address; Kaeru WFC's 178.62.43.212 unless set). */
const char *NitroPort_WfcDns(void);

#endif /* NITRO_PORT_OPTIONS_H */
