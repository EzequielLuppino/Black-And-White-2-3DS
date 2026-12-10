/*
 * The port's own settings (nitro_port_options.h): settings.txt beside the
 * save, a "name value" line each.
 */
#include "nitro_port_options.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void NitroPort_Log(const char *fmt, ...);

/* Each setting: its name in the file, how many values it has (0 to that
 * less one), its default, and the comment written above it. */
static const struct {
    const char *name;
    int values;
    int initial;
    const char *about;
} sDefs[NITRO_OPT_COUNT] = {
    [NITRO_OPT_FPS_COUNTER] = { "fps_counter", 2, 0,
                                "The frames a second in the upper screen's top left corner: 0 off, 1 on." },
    [NITRO_OPT_LOWER_MENU] = { "lower_menu", 2, 0,
                               "The lower screen as a menu, the DS's lower screen in a panel beside its buttons "
                               "(being made: the buttons do nothing yet): 0 off, 1 on." },
    [NITRO_OPT_WFC_PORT_SHIFT] = { "wfc_port_shift", 64512, 0,
                                   "For a Nintendo WFC server of your own (port/tools/wfc_local): the connections to\n"
                                   "# wfc_dns's address on ports under 1024 (DNS 53, HTTP 80, HTTPS 443) go to the port plus\n"
                                   "# this, so the server needs no administrator rights. 0 for a public server such as Kaeru's." },
    [NITRO_OPT_QUICK_START] = { "quick_start", 2, 0,
                                "Straight into the saved game at the start, past the logos, the title and its menu\n"
                                "# (hold L while it starts for them): 0 off, 1 on. Also in the C-Gear's cheat menu." },
    [NITRO_OPT_QUICK_MENU] = { "quick_menu", 2, 1,
                               "X shows the field menu on the lower screen and X again hides it, the game going on\n"
                               "# meanwhile (touch an entry to open it): 1 on, 0 the DS's way (the game waits on it)." },
    [NITRO_OPT_CHEAT_NO_ENCOUNTERS] = { "cheat_no_encounters", 2, 0,
                                        "Cheat (the C-Gear's cheat menu, its centre): no wild Pokemon while walking, "
                                        "surfing or in caves: 0 off, 1 on." },
    [NITRO_OPT_CHEAT_WALK_THROUGH_WALLS] = { "cheat_walk_through_walls", 2, 0,
                                             "Cheat: walk through walls and people while R is held: 0 off, 1 on." },
    [NITRO_OPT_CHEAT_AUTO_HEAL] = { "cheat_auto_heal", 2, 0,
                                    "Cheat: the party healed on walking into a Pokemon Center: 0 off, 1 on." },
    [NITRO_OPT_CHEAT_SHINY] = { "cheat_shiny_odds", 2, 0,
                                "Cheat: wild Pokemon shiny 5% of the time: 0 off, 1 on." },
    [NITRO_OPT_CHEAT_SKIP_NICKNAME] = { "cheat_skip_nickname", 2, 0,
                                        "Cheat: no question about a nickname after a capture: 0 off, 1 on." },
    [NITRO_OPT_CHEAT_CAPTURE_EXP] = { "cheat_capture_exp", 2, 0,
                                      "Cheat: a capture gives the party EXP, as defeating the Pokemon would: 0 off, 1 on." },
    [NITRO_OPT_CHEAT_EXP_MULTIPLIER] = { "cheat_exp_multiplier", 6, 0,
                                         "Cheat: the EXP battles give, multiplied: 0 off, 1 x2, 2 x4, 3 x8, 4 x16, 5 x32." },
    [NITRO_OPT_CHEAT_EXP_SHARE] = { "cheat_exp_share", 2, 0,
                                    "Cheat: the party's Pokemon that didn't battle get half the EXP, as with the later "
                                    "games' Exp. Share: 0 off, 1 on." },
    [NITRO_OPT_CHEAT_TRADE_EVOLUTION] = { "cheat_trade_evolution", 2, 0,
                                          "Cheat: the Pokemon that evolve by trading evolve on a level-up instead "
                                          "(holding the\n# item the trade needs, if any): 0 off, 1 on." },
    [NITRO_OPT_UNLOCK_EXTRAS] = { "unlock_extras", 2, 1,
                                  "What needs another game on a DS, there from the start: the Memory Link's memories "
                                  "(as\n# from a finished Black save, unless a real one is linked) and the Challenge "
                                  "Mode key (Unova Link,\n# Key System, to turn it on): 1 on, 0 off." },
    [NITRO_OPT_SCREEN_800PX] = { "screen_800px", 2, 1,
                                 "The upper screen at its full 800 x 240 while the 3D slider is down, sharper (the 3D\n"
                                 "# effect back as the slider goes up; never on the original 2DS, which hasn't the mode):\n"
                                 "# 1 on, 0 off (400 x 240). Also in the C-Gear's cheat menu." },
    [NITRO_OPT_CHEAT_QUICK_SAVE] = { "cheat_quick_save", 2, 0,
                                     "Cheat: saving skips its animation, straight to \"saved\": 0 off, 1 on." },
    [NITRO_OPT_CHEAT_INVERT_SEASONS] = { "cheat_invert_seasons", 2, 0,
                                         "Cheat: the season opposite the date's (spring <-> autumn, summer <-> winter), "
                                         "from the\n# next map change: 0 off, 1 on." },
    [NITRO_OPT_FOLLOWER] = { "follower", 2, 1,
                             "The party's first healthy Pokemon walks behind the player (hidden while surfing, "
                             "cycling,\n# in scenes and through doors): 1 on, 0 off. Also in the C-Gear's cheat menu." },
};

static int sValue[NITRO_OPT_COUNT];
static int sReady, sDirty;
static char sPath[256];
static char sGameFile[512];   /* (game_file: a path, not a number) */
static char sWfcDns[32] = "178.62.43.212";   /* (wfc_dns: Kaeru WFC's) */

const char *NitroPort_WfcDns(void)
{
    return sWfcDns;
}

const char *NitroPort_GameFile(void)
{
    return sGameFile;
}

void NitroPort_SetGameFile(const char *path)
{
    if (path == NULL) {
        path = "";
    }
    if (strcmp(sGameFile, path) != 0) {
        snprintf(sGameFile, sizeof(sGameFile), "%s", path);
        sDirty = 1;
    }
}

static void Ready(void)
{
    int i;

    if (sReady) {
        return;
    }
    for (i = 0; i < NITRO_OPT_COUNT; i++) {
        sValue[i] = sDefs[i].initial;
    }
    sReady = 1;
}

int NitroPort_Option(int id)
{
    Ready();
    return id >= 0 && id < NITRO_OPT_COUNT ? sValue[id] : 0;
}

void NitroPort_OptionSet(int id, int value)
{
    Ready();
    if (id < 0 || id >= NITRO_OPT_COUNT) {
        return;
    }
    if (value < 0) {
        value = 0;
    }
    if (value >= sDefs[id].values) {
        value = sDefs[id].values - 1;
    }
    if (sValue[id] != value) {
        sValue[id] = value;
        sDirty = 1;
    }
}

/* The file as it is now: a header, then each setting with its comment. */
static int Write(const char *path)
{
    char temp[sizeof(sPath) + 8];
    FILE *f;
    int i;

    snprintf(temp, sizeof(temp), "%s.new", path);
    f = fopen(temp, "w");
    if (f == NULL) {
        return 0;
    }
    fprintf(f, "# Black and White 2 3DS: the port's settings, a \"name value\" line each.\n"
               "# Change a value and start the game again. A line that's gone takes its default.\n");
    fprintf(f, "\n# Your own Black 2 or White 2 (USA) game file, its path on the SD card. Chosen in the\n"
               "# game's file browser at the start; delete the path to choose again.\n"
               "game_file %s\n", sGameFile);
    fprintf(f, "\n# The DNS server of the game's Wi-Fi connection (Nintendo WFC), an IPv4 address. It sends the\n"
               "# game's Nintendo server names to a community replacement's servers. The default,\n"
               "# 178.62.43.212, is Kaeru WFC's; another service's DNS address works the same way.\n"
               "wfc_dns %s\n", sWfcDns);
    for (i = 0; i < NITRO_OPT_COUNT; i++) {
        fprintf(f, "\n# %s\n%s %d\n", sDefs[i].about, sDefs[i].name, sValue[i]);
    }
    if (fclose(f) != 0) {
        remove(temp);
        return 0;
    }
    /* (the old one replaced only once the new one is whole) */
    remove(path);
    if (rename(temp, path) != 0) {
        remove(temp);
        return 0;
    }
    return 1;
}

int NitroPort_OptionsLoad(const char *path)
{
    char line[640];
    FILE *f;
    int i, read = 0, seen[NITRO_OPT_COUNT] = { 0 }, missing = 0, seenGame = 0, seenDns = 0;

    Ready();
    snprintf(sPath, sizeof(sPath), "%s", path);
    f = fopen(path, "r");
    if (f == NULL) {
        NitroPort_Log("[options] %s missing: written with the defaults (%s)", path,
                      Write(path) ? "done" : "couldn't");
        return 0;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        char name[64], *hash = strchr(line, '#');
        int value;

        if (strncmp(line, "game_file", 9) == 0 && (line[9] == ' ' || line[9] == '\t' || line[9] == '\r' ||
                                                    line[9] == '\n' || line[9] == '\0')) {
            /* (the rest of the line, '#' and all: a path may have one) */
            char *v = line + 9, *e;

            while (*v == ' ' || *v == '\t') {
                v++;
            }
            e = v + strlen(v);
            while (e > v && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) {
                *--e = '\0';
            }
            snprintf(sGameFile, sizeof(sGameFile), "%s", v);
            seenGame = 1;
            NitroPort_Log("[options] game_file %s", sGameFile[0] ? sGameFile : "(none)");
            continue;
        }
        if (hash != NULL) {
            *hash = '\0';
        }
        if (sscanf(line, "%63s", name) == 1 && strcmp(name, "wfc_dns") == 0) {
            /* (an empty value keeps the default, written back in the file) */
            if (sscanf(line, "wfc_dns %31s", sWfcDns) == 1) {
                seenDns = 1;
            }
            NitroPort_Log("[options] wfc_dns %s", sWfcDns);
            continue;
        }
        if (sscanf(line, "%63s %d", name, &value) != 2) {
            continue;
        }
        for (i = 0; i < NITRO_OPT_COUNT; i++) {
            if (strcmp(name, sDefs[i].name) == 0) {
                seen[i] = 1;
                NitroPort_OptionSet(i, value);
                NitroPort_Log("[options] %s %d", sDefs[i].name, sValue[i]);
                break;
            }
        }
        if (i == NITRO_OPT_COUNT) {
            NitroPort_Log("[options] %s: no setting called %s (left out when it's written again)", path, name);
            missing = 1;
        }
    }
    fclose(f);
    read = 1;
    sDirty = 0;
    /* (a setting the file hasn't, one newer than it, or one it has that's
     * gone: written again with each setting, the others as they were) */
    for (i = 0; i < NITRO_OPT_COUNT; i++) {
        missing |= !seen[i];
    }
    missing |= !seenGame || !seenDns;
    if (missing) {
        NitroPort_Log("[options] %s written again with the settings it hadn't (%s)", path,
                      Write(path) ? "done" : "couldn't");
    }
    return read;
}

int NitroPort_OptionsSave(void)
{
    if (!sDirty || sPath[0] == '\0') {
        return 1;
    }
    if (!Write(sPath)) {
        NitroPort_Log("[options] couldn't write %s", sPath);
        return 0;
    }
    sDirty = 0;
    return 1;
}
