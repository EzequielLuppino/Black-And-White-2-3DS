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
    /* The C-Gear's cheat menu (port_cheats.h) keeps its switches here. */
    NITRO_OPT_QUICK_START,   /* 0 off, 1 on: straight into the saved game, past the logos, title and menu */
    NITRO_OPT_QUICK_MENU,    /* 0 off, 1 on: X shows and hides the field menu on the lower screen, the game going on */
    NITRO_OPT_CHEAT_NO_ENCOUNTERS,   /* 0 off, 1 on: no wild Pokemon in grass, caves and water */
    NITRO_OPT_CHEAT_WALK_THROUGH_WALLS, /* 0 off, 1 on: through walls and people while R is held */
    NITRO_OPT_CHEAT_AUTO_HEAL,   /* 0 off, 1 on: the party healed on entering a Pokemon Center */
    NITRO_OPT_CHEAT_SHINY,       /* 0 off, 1 on: wild Pokemon shiny 5% of the time */
    NITRO_OPT_CHEAT_SKIP_NICKNAME, /* 0 off, 1 on: no nickname question after a capture */
    NITRO_OPT_CHEAT_CAPTURE_EXP, /* 0 off, 1 on: a capture gives EXP as a defeat does */
    NITRO_OPT_CHEAT_EXP_MULTIPLIER, /* 0 off, 1 to 5: EXP times 2 to the power of it (x2 to x32) */
    NITRO_OPT_CHEAT_EXP_SHARE,   /* 0 off, 1 on: the party's Pokemon that didn't battle get half the EXP */
    NITRO_OPT_CHEAT_TRADE_EVOLUTION, /* 0 off, 1 on: the trade evolutions happen on a level-up instead */
    NITRO_OPT_UNLOCK_EXTRAS,     /* 1 on, 0 off: the Memory Link's memories and the Challenge Mode key without the other games */
    NITRO_OPT_SCREEN_800PX,      /* 1 on, 0 off: the upper screen at 800 x 240 while the 3D slider is down */
    NITRO_OPT_CHEAT_QUICK_SAVE,  /* 0 off, 1 on: the save's animation skipped, straight to "saved" */
    NITRO_OPT_CHEAT_INVERT_SEASONS, /* 0 off, 1 on: the season opposite the date's (spring <-> autumn, summer <-> winter) */
    NITRO_OPT_FOLLOWER,          /* 1 on, 0 off: the party's first healthy Pokemon walks behind the player */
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
