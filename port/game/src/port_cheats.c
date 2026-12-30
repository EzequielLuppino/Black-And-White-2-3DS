/*
 * The port's cheats and its quicker field menu (port_cheats.h): the cheat
 * menu that the C-Gear's centre opens, the switches the game reads, and the
 * quick field menu's state.
 *
 * The menu is the game's own list menu on the upper screen (field_msgbg.c,
 * the one a script's choices use), with the game's message window under it
 * for what a choice did, in the game's font. The strings are the port's,
 * not the game's text archives': plain UTF-8 here, put into the game's
 * UTF-16 strings by Str below.
 */
#include "port_cheats.h"

#include "constants/items.h"
#include "constants/sound.h"
#include "field/field.h"
#include "field/field_actor.h"
#include "field/field_menu.h"
#include "field/field_msgbg.h"
#include "field/field_script.h"
#include "field/field_script_event.h"
#include "field/subscreen.h"
#include "gfl/heap.h"
#include "gfl/key.h"
#include "gfl/sound.h"
#include "gfl/str.h"
#include "nitro_port_options.h"
#include "pml/poke_party.h"
#include "save/bag.h"
#include "save/save_control.h"
#include "system/bmp_menulist.h"
#include "system/bmp_menuwork.h"
#include "system/game_data.h"
#include "system/game_event.h"
#include "system/game_system.h"
#include "system/wipe.h"
#include "app/unova_link.h"
#include "constants/version.h"
#include "save/memory_link_savedata.h"
#include "nitro/gx.h"
#include "field/event_mapchange.h"
#include "field/zone.h"
#include "field/field_player.h"
#include "field/pair_sys.h"
#include "field/player_state.h"
#include "system/tpoke_data.h"
#include "constants/pokemon.h"
#include "constants/arc.h"
#include "constants/items.h"
#include "constants/moves.h"
#include "save/bag.h"
#include "save/save_control.h"
#include "save/trainer_card.h"
#include "gfl/arc.h"
#include "gfl/heap.h"

extern void NitroPort_Log(const char *fmt, ...);
/* (the FPS counter's: port/game/app/port_osd.c; -1 hides it) */
extern void PortOsd_SetFps(int fps);

/* The rows of the menu, by the value each returns. The switches first, each
 * a setting of settings.txt; then what happens at once; then Close. */
enum {
    ROW_QUICK_MENU,
    ROW_QUICK_START,
    ROW_NO_ENCOUNTERS,
    ROW_WALK_THROUGH_WALLS,
    ROW_AUTO_HEAL,
    ROW_SHINY,
    ROW_SKIP_NICKNAME,
    ROW_CAPTURE_EXP,
    ROW_EXP_MULTIPLIER,
    ROW_EXP_SHARE,
    ROW_TRADE_EVOLUTION,
    ROW_FPS_COUNTER,
    ROW_SCREEN_800PX,
    ROW_FOLLOWER,
    ROW_QUICK_SAVE,
    ROW_INVERT_SEASONS,
    ROW_PC,
    ROW_SHOP,
    ROW_HEAL,
    ROW_MONEY,
    ROW_RARE_CANDY,
    ROW_MASTER_BALL,
    ROW_CLOSE,
    ROW_COUNT,
    ROW_SWITCHES = ROW_PC,
};

static const struct {
    const char *name;
    int option;
} sRows[ROW_COUNT] = {
    [ROW_QUICK_MENU] = { "Quick X menu", NITRO_OPT_QUICK_MENU },
    [ROW_QUICK_START] = { "Quick start", NITRO_OPT_QUICK_START },
    [ROW_NO_ENCOUNTERS] = { "No wild encounters", NITRO_OPT_CHEAT_NO_ENCOUNTERS },
    [ROW_WALK_THROUGH_WALLS] = { "Walk through walls (hold R)", NITRO_OPT_CHEAT_WALK_THROUGH_WALLS },
    [ROW_AUTO_HEAL] = { "Heal at Pok\xc3\xa9mon Centers", NITRO_OPT_CHEAT_AUTO_HEAL },
    [ROW_SHINY] = { "Shiny odds 5%", NITRO_OPT_CHEAT_SHINY },
    [ROW_SKIP_NICKNAME] = { "No nickname question", NITRO_OPT_CHEAT_SKIP_NICKNAME },
    [ROW_CAPTURE_EXP] = { "EXP for captures", NITRO_OPT_CHEAT_CAPTURE_EXP },
    [ROW_EXP_MULTIPLIER] = { "EXP multiplier", NITRO_OPT_CHEAT_EXP_MULTIPLIER },
    [ROW_EXP_SHARE] = { "Exp. Share for the party", NITRO_OPT_CHEAT_EXP_SHARE },
    [ROW_TRADE_EVOLUTION] = { "Trade evolutions by level-up", NITRO_OPT_CHEAT_TRADE_EVOLUTION },
    [ROW_FPS_COUNTER] = { "FPS counter", NITRO_OPT_FPS_COUNTER },
    [ROW_SCREEN_800PX] = { "800px screen (3D off)", NITRO_OPT_SCREEN_800PX },
    [ROW_FOLLOWER] = { "Pok\xc3\xa9mon follows you", NITRO_OPT_FOLLOWER },
    [ROW_QUICK_SAVE] = { "Quicker saving", NITRO_OPT_CHEAT_QUICK_SAVE },
    [ROW_INVERT_SEASONS] = { "Invert the seasons", NITRO_OPT_CHEAT_INVERT_SEASONS },
    [ROW_PC] = { "Use the PC", -1 },
    [ROW_SHOP] = { "Shop", -1 },
    [ROW_HEAL] = { "Heal the party now", -1 },
    [ROW_MONEY] = { "Money +100,000", -1 },
    [ROW_RARE_CANDY] = { "99 Rare Candies", -1 },
    [ROW_MASTER_BALL] = { "99 Master Balls", -1 },
    [ROW_CLOSE] = { "Close", -1 },
};

/* The list: from the upper screen's top left, 8 rows shown of the 23. */

/* A Pokemon Center's PC, as pressing A at one: its global script (the
 * ROM's script 10090, global_10090.s: booted up, which PC, the boxes, the
 * Hall of Fame, the PC's goodbye). The PC's animations look for a PC model
 * in front of the player and do without one. */
#define SCRIPT_POKEMON_CENTER_PC 10090
/* A Pokemon Center's clerk for medicine and Poke Balls, as pressing A at
 * one: the shops' global script (10110, global_10110.s) with the clerks'
 * 0x8000 255 (the stock the badges give) and 0x8001 1 (no "Hello!"). Its
 * lines are balloons over the clerk, 0x8011; with no actor of that id the
 * script goes on without them, to Buy, Sell and the shop itself. */
#define SCRIPT_SHOP 10110
#define SHOP_BADGE_STOCK 255
#define SHOP_NO_ACTOR 0xfffe
#define MENU_X 1
#define MENU_Y 1
#define MENU_ROWS_SHOWN 8
#define TEXT_CHARS 64

enum {
    STATE_OPEN,
    STATE_LIST,
    STATE_MESSAGE,
    STATE_MESSAGE_WAIT,
    STATE_CLOSE,
    STATE_PC,
    STATE_SHOP,
    STATE_SHOP_END,
};

typedef struct {
    GameSystem *gsys;
    Field *field;
    FieldMsgBG *msgBG;
    ListMenuOption *options;
    ListMenuUI *menu;
    FieldMsgWin *window;
    StrBuf *text;
} CheatMenuWork;

/* A UTF-8 string into a game string (the BMP's characters, which is all the
 * game's font has). */
static void Str(StrBuf *buf, const char *s)
{
    const unsigned char *p = (const unsigned char *)s;

    GFL_StrBufClear(buf);
    while (*p != '\0') {
        u32 c = *p++;

        if (c >= 0xe0 && p[0] != '\0' && p[1] != '\0') {
            c = ((c & 0x0f) << 12) | ((p[0] & 0x3f) << 6) | (p[1] & 0x3f);
            p += 2;
        } else if (c >= 0xc0 && p[0] != '\0') {
            c = ((c & 0x1f) << 6) | (p[0] & 0x3f);
            p += 1;
        }
        GFL_StrBufAppend(buf, (u16)c);
    }
}

/* A row's text: its name, and a switch's ON or OFF. */
static void RowText(StrBuf *buf, int row)
{
    char line[TEXT_CHARS];
    int i = 0;
    const char *s;

    for (s = sRows[row].name; *s != '\0' && i < TEXT_CHARS - 8; s++) {
        line[i++] = *s;
    }
    if (sRows[row].option == NITRO_OPT_CHEAT_EXP_MULTIPLIER) {
        /* (OFF, then x2 to x32) */
        static const char *const sFactors[] = { ": OFF", ": \xc3\x97" "2", ": \xc3\x97" "4", ": \xc3\x97" "8",
                                                ": \xc3\x97" "16", ": \xc3\x97" "32" };

        s = sFactors[NitroPort_Option(sRows[row].option)];
        while (*s != '\0') {
            line[i++] = *s++;
        }
    } else if (sRows[row].option >= 0) {
        s = NitroPort_Option(sRows[row].option) ? ": ON" : ": OFF";
        while (*s != '\0') {
            line[i++] = *s++;
        }
    }
    line[i] = '\0';
    Str(buf, line);
}

static void OpenMenu(CheatMenuWork *work)
{
    ListMenuRequest request = {
        .count = ROW_COUNT,
        .maxShown = MENU_ROWS_SHOWN,
        .labelX = 0,
        .itemX = 13,
        .cursorX = 0,
        .listY = 0,
        .fgColor = 1,
        .bgColor = 15,
        .shadowColor = 2,
        .letterSpacing = 0,
        .lineSpacing = 1,
        .pageSkip = 1,
        .fontSizeX = 12,
        .rowHeight = 13,
    };
    u32 width;
    u32 height;
    int row;

    work->options = InitListMenuOptionHeap(ROW_COUNT, HEAPID_GAMEEVENT);
    for (row = 0; row < ROW_COUNT; row++) {
        RowText(work->text, row);
        AppendListMenuOption(work->options, work->text, row, HEAPID_GAMEEVENT);
    }
    /* (wide enough for a switch's OFF, the longer) */
    width = CalcListMenuWidth(work->msgBG, work->options, request.fontSizeX, request.letterSpacing) + 1;
    height = CalcListMenuHeight(MENU_ROWS_SHOWN, request.rowHeight, request.lineSpacing, TRUE);
    ListMenuRequest_Set(&request, ROW_COUNT, MENU_X, MENU_Y, width, height);
    work->menu = ListMenuUI_Create(work->msgBG, &request, work->options, NULL, work, 0, 0, TRUE);
}

/* A switch flipped, its row written again. */
static void Toggle(CheatMenuWork *work, int row)
{
    int option = sRows[row].option;

    if (option == NITRO_OPT_CHEAT_EXP_MULTIPLIER) {
        /* (the next factor, OFF after x32) */
        NitroPort_OptionSet(option, (NitroPort_Option(option) + 1) % 6);
    } else {
        NitroPort_OptionSet(option, !NitroPort_Option(option));
    }
    NitroPort_Log("[cheats] %s %d", sRows[row].name, NitroPort_Option(option));
    if (option == NITRO_OPT_FPS_COUNTER) {
        PortOsd_SetFps(NitroPort_Option(option) ? 0 : -1);
    }
    if (option == NITRO_OPT_SCREEN_800PX) {
        extern void NitroPort_PicaSetWide800(int on);

        NitroPort_PicaSetWide800(NitroPort_Option(option));
    }
    RowText(work->options[row].text, row);
    MsgBGPrinter_RewriteMenuFunc(work->menu);
    GFL_SndSEPlay(SEQ_SE_DECIDE1);
}

/* A cheat done at once; its message in the window under the list. */
static void Act(CheatMenuWork *work, int row)
{
    GameData *gameData = GSYS_GetGameData(work->gsys);
    const char *message = NULL;

    switch (row) {
    case ROW_HEAL:
        PokeParty_RecoverAll(GameData_GetParty(gameData));
        GFL_SndSEPlay(SEQ_SE_RECOVERY);
        message = "Your Pok\xc3\xa9mon are fully healed.";
        break;
    case ROW_MONEY:
        addCashToTotal((TrainerGameInfoSave *)getTrainerCardDataBlkAddress(gameData), 100000);
        GFL_SndSEPlay(SEQ_SE_SYS_22);
        message = "You got 100,000 in money.";
        break;
    case ROW_RARE_CANDY:
    case ROW_MASTER_BALL:
        if (BagSave_AddItem(GameData_GetBag(gameData), row == ROW_RARE_CANDY ? ITEM_RARE_CANDY : ITEM_MASTER_BALL, 99,
                            HEAPID_GAMEEVENT)) {
            GFL_SndSEPlay(SEQ_SE_DECIDE1);
            message = row == ROW_RARE_CANDY ? "You got 99 Rare Candies." : "You got 99 Master Balls.";
        } else {
            GFL_SndSEPlay(SEQ_SE_SYS_100);
            message = "There's no room for them in the Bag.";
        }
        break;
    }
    NitroPort_Log("[cheats] %s", sRows[row].name);
    Str(work->text, message);
    work->window = MsgBGPrinter_CreateBottomSysWin(work->msgBG, NULL);
    MsgBGPrinter_SysWinPrintStr(work->window, 0, 0, work->text);
}

static GameEventReturnCode CheatMenu_Main(GameEvent *event, u32 *state, void *data)
{
    CheatMenuWork *work = data;
    s32 result;

    switch (*state) {
    case STATE_OPEN:
        DisableAllActorsMovement(Field_GetActorSystem(work->field));
        work->text = GFL_StrBufCreate(TEXT_CHARS * 2, HEAPID_GAMEEVENT);
        OpenMenu(work);
        *state = STATE_LIST;
        break;
    case STATE_LIST:
        result = ListMenuUI_Update(work->menu);
        if (result == BMPMENULIST_NULL) {
            break;
        }
        if (result == BMPMENULIST_CANCEL || result == ROW_CLOSE) {
            GFL_SndSEPlay(SEQ_SE_CANCEL1);
            *state = STATE_CLOSE;
        } else if (result == ROW_PC) {
            GFL_SndSEPlay(SEQ_SE_DECIDE1);
            *state = STATE_PC;
        } else if (result == ROW_SHOP) {
            GFL_SndSEPlay(SEQ_SE_DECIDE1);
            *state = STATE_SHOP;
        } else if (result < ROW_SWITCHES) {
            Toggle(work, result);
        } else {
            Act(work, result);
            *state = STATE_MESSAGE;
        }
        break;
    case STATE_MESSAGE:
        if (MsgBGPrinter_SysWinMain(work->window) == TRUE) {
            *state = STATE_MESSAGE_WAIT;
        }
        break;
    case STATE_MESSAGE_WAIT:
        MsgBGPrinter_SysWinDrawCursor(work->window);
        if (GCTX_HIDGetPressedKeys() & (PAD_BUTTON_A | PAD_BUTTON_B)) {
            GFL_SndSEPlay(SEQ_SE_SELECT1);
            MsgBGPrinter_DeleteSysWin(work->window);
            work->window = NULL;
            *state = STATE_LIST;
        }
        break;
    case STATE_CLOSE:
        MsgBGPrinter_DeleteMenuFunc(work->menu);
        GFL_StrBufFree(work->text);
        NitroPort_OptionsSave();
        EnableAllActorsMovement(Field_GetActorSystem(work->field));
        return GAMEEVENT_DONE;
    case STATE_PC:
        /* (the menu closed, the PC's script in this event's place) */
        MsgBGPrinter_DeleteMenuFunc(work->menu);
        GFL_StrBufFree(work->text);
        NitroPort_OptionsSave();
        EnableAllActorsMovement(Field_GetActorSystem(work->field));
        NitroPort_Log("[cheats] the PC");
        GameEvent_Replace(event, EventScriptCall_Create(work->gsys, SCRIPT_POKEMON_CENTER_PC, NULL, HEAPID_FIELDMAP));
        break;
    case STATE_SHOP: {
        /* (the menu closed, the shop's script run under this event, the
         * people still paused as a clerk's map script keeps them) */
        ScriptWork *script;

        MsgBGPrinter_DeleteMenuFunc(work->menu);
        GFL_StrBufFree(work->text);
        NitroPort_OptionsSave();
        NitroPort_Log("[cheats] the shop");
        script = EventScriptCall_Start(event, SCRIPT_SHOP, NULL, 0, HEAPID_FIELDMAP);
        ScriptWork_SetParams(script, SHOP_BADGE_STOCK, 1, 0, 0);
        *ScriptWork_GetLocalWork(script, 0x8011) = SHOP_NO_ACTOR;
        *state = STATE_SHOP_END;
        break;
    }
    case STATE_SHOP_END:
        EnableAllActorsMovement(Field_GetActorSystem(work->field));
        return GAMEEVENT_DONE;
    }
    return GAMEEVENT_CONTINUE;
}

GameEvent *PortCheats_CreateMenuEvent(GameSystem *gsys)
{
    GameEvent *event = GameEvent_Create(gsys, NULL, CheatMenu_Main, sizeof(CheatMenuWork));
    CheatMenuWork *work = GameEvent_GetData(event);

    MI_CpuFill8(work, 0, sizeof(CheatMenuWork));
    work->gsys = gsys;
    work->field = GSYS_GetField(gsys);
    work->msgBG = Field_GetMsgBGSys(work->field);
    return event;
}

BOOL PortCheats_NoEncounters(void)
{
    return NitroPort_Option(NITRO_OPT_CHEAT_NO_ENCOUNTERS) != 0;
}

BOOL PortCheats_WalkThroughWalls(void)
{
    return NitroPort_Option(NITRO_OPT_CHEAT_WALK_THROUGH_WALLS) != 0 && (GCTX_HIDGetHeldKeys() & PAD_BUTTON_R) != 0;
}

BOOL PortCheats_AutoHeal(void)
{
    return NitroPort_Option(NITRO_OPT_CHEAT_AUTO_HEAL) != 0;
}

/* Each try is shiny 1 time in 8192; 420 of them are 1 - (1 - 1/8192)^420,
 * 5.0%. (A Pokemon the game keeps from being shiny stays so.) */
#define SHINY_ROLLS_5_PERCENT 420

u32 PortCheats_ShinyRolls(u32 rolls)
{
    if (NitroPort_Option(NITRO_OPT_CHEAT_SHINY) && rolls < SHINY_ROLLS_5_PERCENT) {
        return SHINY_ROLLS_5_PERCENT;
    }
    return rolls;
}

BOOL PortCheats_SkipNickname(void)
{
    return NitroPort_Option(NITRO_OPT_CHEAT_SKIP_NICKNAME) != 0;
}

BOOL PortCheats_CaptureExp(void)
{
    return NitroPort_Option(NITRO_OPT_CHEAT_CAPTURE_EXP) != 0;
}

u32 PortCheats_MultiplyExp(u32 exp)
{
    return exp << NitroPort_Option(NITRO_OPT_CHEAT_EXP_MULTIPLIER);
}

BOOL PortCheats_PartyExpShare(void)
{
    return NitroPort_Option(NITRO_OPT_CHEAT_EXP_SHARE) != 0;
}

BOOL PortCheats_TradeEvolution(void)
{
    return NitroPort_Option(NITRO_OPT_CHEAT_TRADE_EVOLUTION) != 0;
}

/* ---- What needs another game on a DS ---- */

BOOL PortExtras_ChallengeKey(u32 key)
{
    return NitroPort_Option(NITRO_OPT_UNLOCK_EXTRAS) != 0 && key == KEY_SYSTEM_KEY_CHALLENGE;
}

/* The Memory Link as from a finished Black save: Hilbert's, who chose
 * Snivy (variable 0, the starter: 0 Snivy, 1 Tepig, 2 Oshawott), every
 * flag the memories read set, each of the three parts linked. Its musical
 * part brings no props or points. Left alone when a real save is linked. */
void PortExtras_FillMemoryLink(MemoryLinkSave *link)
{
    static const u16 sName[8] = { 'H', 'i', 'l', 'b', 'e', 'r', 't', 0xffff };
    int i;

    if (NitroPort_Option(NITRO_OPT_UNLOCK_EXTRAS) == 0) {
        return;
    }
    for (i = 0; i < MEMORY_LINK_PLAYER_COUNT; i++) {
        if (link->players[i].linked) {
            NitroPort_Log("[extras] Memory Link: a real save is linked, left as it is");
            return;
        }
    }
    MI_CpuFill8(link, 0, sizeof(MemoryLinkSave));
    for (i = 0; i < MEMORY_LINK_PLAYER_COUNT; i++) {
        link->players[i].id = 0x0001e240;
        MI_CpuCopy8(sName, link->players[i].name, sizeof(sName));
        link->players[i].gender = 0;
        link->players[i].version = VERSION_BLACK;
        link->players[i].linked = TRUE;
    }
    for (i = 0; i < MEMORY_LINK_FLAG_COUNT / 8; i++) {
        link->memories.flags[i] = 0xff;
    }
    link->memories.vars[0] = 0;
    link->memories.vars[1] = 1;
    link->memories.vars[2] = 0;
    NitroPort_Log("[extras] Memory Link: the memories of a finished Black save");
}

BOOL PortCheats_QuickStart(void)
{
    if (!NitroPort_Option(NITRO_OPT_QUICK_START)) {
        return FALSE;
    }
    if (GCTX_HIDGetHeldKeys() & PAD_BUTTON_L) {
        NitroPort_Log("[cheats] quick start: L held, to the title instead");
        return FALSE;
    }
    if (!SaveControl_IsDataAlreadyPresent(SaveControl_GetInstance())) {
        NitroPort_Log("[cheats] quick start: no saved game, to the title instead");
        return FALSE;
    }
    NitroPort_Log("[cheats] quick start: straight to the saved game");
    return TRUE;
}

/* ---- The quick field menu ---- */

/* Frames an event has run with the menu showing, and whether the lower
 * screen has been made dark for it. */
#define DARK_AFTER_FRAMES 4

static u32 sEventFrames;
static BOOL sDark;
static BOOL sActive;
/* Whether the player has the menu shown (X, until X or its return button
 * hides it): what the game changes on its own (a save, a map change, a
 * battle, a script) puts it back once the field is free again. */
static BOOL sWanted;

BOOL PortQuickMenu_Wanted(void)
{
    return sWanted && PortQuickMenu_On();
}

void PortQuickMenu_SetWanted(BOOL wanted)
{
    sWanted = wanted;
}

GameEvent *PortQuickMenu_Restore(GameSystem *gsys, Field *field)
{
    FieldSubscreen *subscreen = Field_GetSubscreen(field);
    u32 screen;

    if (!PortQuickMenu_Wanted() || !FieldSubscreen_IsReady(subscreen)) {
        return NULL;
    }
    screen = FieldSubscreen_GetScreenID(subscreen);
    if (screen != FLD_SUBSCREEN_ID_DEFAULT && screen != FLD_SUBSCREEN_ID_BLANK_STANDBY_2) {
        return NULL;
    }
    NitroPort_Log("[quickmenu] put back (screen %lu)", (unsigned long)screen);
    return EventFieldMenuReturn_Create(gsys, field, FLD_SUBSCREEN_ID_FIELD_MENU);
}

BOOL PortQuickMenu_On(void)
{
    return NitroPort_Option(NITRO_OPT_QUICK_MENU) != 0;
}

void PortQuickMenu_Reset(void)
{
    sEventFrames = 0;
    sDark = FALSE;
    sActive = FALSE;
}

BOOL PortQuickMenu_OnX(GameSystem *gsys, Field *field, GameEvent **event)
{
    FieldSubscreen *subscreen = Field_GetSubscreen(field);
    u32 screen;

    *event = NULL;
    if (!PortQuickMenu_On()) {
        return FALSE;
    }
    screen = FieldSubscreen_GetScreenID(subscreen);
    switch (screen) {
    case FLD_SUBSCREEN_ID_FIELD_MENU:
        if (!FieldMenu_IsQuick(FieldSubscreen_GetFieldMenu(subscreen))) {
            return FALSE;
        }
        /* (hidden as its return button hides it: the subscreen's event
         * then puts the screen from before back) */
        if (FieldSubscreen_IsReady(subscreen)) {
            FieldMenu_QuickClose(FieldSubscreen_GetFieldMenu(subscreen));
            sWanted = FALSE;
        }
        return TRUE;
    case FLD_SUBSCREEN_ID_DEFAULT:
    case FLD_SUBSCREEN_ID_BLANK_STANDBY_2:
    case FLD_SUBSCREEN_ID_ENTRALINK:
    case FLD_SUBSCREEN_ID_FUNFEST:
        if (FieldSubscreen_IsReady(subscreen)) {
            *event = EventFieldMenuReturn_Create(gsys, field, FLD_SUBSCREEN_ID_FIELD_MENU);
            sWanted = TRUE;
        }
        return TRUE;
    }
    return FALSE;
}

BOOL PortQuickMenu_Active(void)
{
    return sActive;
}

void PortQuickMenu_Frame(BOOL active)
{
    sActive = active;
    if (!PortQuickMenu_On()) {
        return;
    }
    if (active) {
        sEventFrames = 0;
        if (sDark && GFL_WipeIsFinished()) {
            GXS_SetMasterBrightness(0);
            sDark = FALSE;
        }
        return;
    }
    if (sEventFrames < DARK_AFTER_FRAMES) {
        sEventFrames++;
    } else if (!sDark && GFL_WipeIsFinished()) {
        GXS_SetMasterBrightness(-16);
        sDark = TRUE;
    }
}


/* The debug harness's warp (port_cheats.h): the zone asked for, -1 none. */
static volatile int sDebugWarpZone = -1;

void PortDebug_RequestWarp(int zoneId)
{
    sDebugWarpZone = zoneId;
}

/* Debug: env.txt's PORT_DEBUG_FIELD_MOVES=1, for testing what the field
 * does with them: once a run, at the first idle field frame, the Bicycle in
 * the bag, all eight badges, and Surf, Strength, Waterfall and Dive as the
 * lead's moves. Only debug builds load env.txt. */
static void PortDebug_GiveFieldMoves(GameSystem *gsys, Field *field)
{
    static int done;
    extern char *getenv(const char *name);
    const char *on = getenv("PORT_DEBUG_FIELD_MOVES");
    GameData *gameData;
    PokeParty *party;
    int i;

    if (done || on == NULL || on[0] != '1') {
        return;
    }
    done = 1;
    gameData = GSYS_GetGameData(gsys);
    BagSave_AddItem(GameData_GetBag(gameData), ITEM_BICYCLE, 1, Field_GetHeapID(field));
    for (i = 0; i < 8; i++) {
        addBadge(getTrainerCardDataBlkAddress(gameData), i);
    }
    party = GameData_GetParty(gameData);
    if (PokeParty_GetPkmCount(party) > 0) {
        PartyPkm *pkm = PokeParty_GetPkm(party, 0);

        PokeParty_SetMove(pkm, MOVE_SURF, 0);
        PokeParty_SetMove(pkm, MOVE_STRENGTH, 1);
        PokeParty_SetMove(pkm, MOVE_WATERFALL, 2);
        PokeParty_SetMove(pkm, MOVE_DIVE, 3);
    }
    NitroPort_Log("[debug] field moves: the Bicycle, 8 badges, Surf/Strength/Waterfall/Dive on the lead");
}

GameEvent *PortDebug_WarpEvent(GameSystem *gsys, Field *field)
{
    static ZoneSpawnInfo spawn;
    int zone = sDebugWarpZone;

    PortDebug_GiveFieldMoves(gsys, field);

    if (zone < 0) {
        return NULL;
    }
    sDebugWarpZone = -1;
    NitroPort_Log("[debug] warp to zone %d (its landing place, as Fly)", zone);
    LoadZoneSpawnInfoCheckRail(&spawn, (u16)zone);
    return EventMapChange_CreateForFly(gsys, field, (u32)zone, &spawn, 1);
}


/* ------------------------------------------------- the following Pokemon */

/* The species with no walking model (103 of Unova's) walk as their party
 * icon: one of two carrier object codes, 8-frame 32 x 32 sprites of rare
 * forms, whose texture is filled from the icon as it loads (the icon for up
 * and down and left, mirrored for right; its two frames make the steps).
 * Two, used in turn, so the follower's change of look always loads anew. */
static const u16 sCarriers[2] = { 0x1211, 0x11fd };
static u16 sCarrierPkm[2][3];
static int sCarrierNext;
static u16 sFollowerHeap;

static u16 FollowerIconCarrier(u16 species, u16 form, u16 sex)
{
    int k = sCarrierNext;

    sCarrierNext ^= 1;
    sCarrierPkm[k][0] = species;
    sCarrierPkm[k][1] = form;
    sCarrierPkm[k][2] = sex;
    NitroPort_Log("[follower] species %u walks as its icon (carrier 0x%x)", species, sCarriers[k]);
    return sCarriers[k];
}

static u32 Rd32(const u8 *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24); }

void PortFollower_PatchTexture(void *file, u16 objCode)
{
    u8 *f = file, *tex0, *texels, *icon, *palFile, *chr;
    u16 *pal;
    const u16 *iconPal;
    int k, frame, x, y, lowest = -1, shift;

    for (k = 0; k < 2 && sCarriers[k] != objCode; k++) {
    }
    if (k == 2 || sCarrierPkm[k][0] == 0 || f == NULL || f[0] != 'B' || f[1] != 'T' || f[2] != 'X' || f[3] != '0') {
        return;
    }
    tex0 = f + Rd32(f + 0x10);
    if (tex0[0] != 'T' || tex0[1] != 'E' || tex0[2] != 'X' || tex0[3] != '0') {
        return;
    }
    texels = tex0 + Rd32(tex0 + 20);
    pal = (u16 *)(tex0 + Rd32(tex0 + 56));
    icon = GFL_ArcSysReadHeapNew(ARCID_POKEICON,
                                 PokeParty_GetIconIndex(sCarrierPkm[k][0], sCarrierPkm[k][1], sCarrierPkm[k][2], FALSE),
                                 sFollowerHeap);
    palFile = GFL_ArcSysReadHeapNew(ARCID_POKEICON, PokeIcon_GetPaletteFile(), sFollowerHeap);
    if (icon == NULL || palFile == NULL) {
        if (icon != NULL) GFL_HeapFree(icon);
        if (palFile != NULL) GFL_HeapFree(palFile);
        return;
    }
    chr = icon + 0x30;   /* (the RAHC block at 0x10, its pixels 0x20 into it: 2 frames of 4 x 4 tiles) */
    iconPal = (const u16 *)(palFile + 0x28 + 0x20 * PokeIcon_GetPalette(sCarrierPkm[k][0], sCarrierPkm[k][1],
                                                                           sCarrierPkm[k][2], FALSE));
#define ICON_PX(fr, px, py) ((chr[(fr) * 512 + (((py) >> 3) * 4 + ((px) >> 3)) * 32 + ((py) & 7) * 4 + (((px) & 7) >> 1)] \
                              >> (((px) & 1) * 4)) & 15)
    for (y = 0; y < 32; y++) {
        for (x = 0; x < 32; x++) {
            if (ICON_PX(0, x, y) != 0 || ICON_PX(1, x, y) != 0) {
                lowest = y;
            }
        }
    }
    /* (standing on the same line as the walking models, whose feet are at 29) */
    shift = lowest < 0 ? 0 : 29 - lowest;
    for (frame = 0; frame < 8; frame++) {
        int dir = frame >> 1, step = frame & 1;
        u8 *out = texels + frame * 512;

        for (y = 0; y < 32; y++) {
            for (x = 0; x < 32; x += 2) {
                int sy = y - shift, i0 = 0, i1 = 0;

                if (sy >= 0 && sy < 32) {
                    int sx0 = dir == 3 ? 31 - x : x, sx1 = dir == 3 ? 30 - x : x + 1;

                    i0 = ICON_PX(step, sx0, sy);
                    i1 = ICON_PX(step, sx1, sy);
                }
                out[y * 16 + (x >> 1)] = (u8)(i0 | (i1 << 4));
            }
        }
    }
#undef ICON_PX
    for (x = 0; x < 16; x++) {
        pal[x] = iconPal[x];
    }
    GFL_HeapFree(icon);
    GFL_HeapFree(palFile);
    NitroPort_Log("[follower] icon of species %u drawn into carrier 0x%x", sCarrierPkm[k][0], objCode);
}

/* Debug: env.txt's PORT_FOLLOWER_CYCLE (species numbers, comma-separated,
 * or "all") shows each in turn as the follower, PORT_FOLLOWER_SECONDS
 * apiece (default 5). Only debug builds load env.txt, so a release build
 * never cycles. */
/* (the C library's: the game's include path has its own stdlib.h) */
extern char *getenv(const char *name);
extern int atoi(const char *s);
extern void *malloc(unsigned int size);
static u16 *sCycleObj, *sCycleSpecies;
static int sCycleCount = -1, sCycleLast = -1;
static u16 sCycleCur;
static u32 sCycleFrames;

static void CycleAdd(TPokeData *tpoke, u16 species)
{
    u16 sex;

    sCycleSpecies[sCycleCount] = species;
    sCycleObj[sCycleCount] = 0;   /* (none: its icon) */
    for (sex = 0; sex < 3; sex++) {
        if (GetFieldPokemonActorLUTIndex_(tpoke, species, sex, 0) != TPOKE_INDEX_NONE) {
            sCycleObj[sCycleCount] = GetPokemonFieldOBJCODE(tpoke, species, sex, 0);
            break;
        }
    }
    sCycleCount++;
}

static u16 FollowerCycleObjCode(Field *field)
{
    int i;

    if (sCycleCount < 0) {
        const char *list = getenv("PORT_FOLLOWER_CYCLE");
        TPokeData *tpoke;

        sCycleCount = 0;
        if (list == NULL || list[0] == 0) {
            return 0;
        }
        sCycleObj = malloc(700 * sizeof(u16));
        sCycleSpecies = malloc(700 * sizeof(u16));
        tpoke = LoadTPokeData(Field_GetHeapID(field));
        if (list[0] == 'a' && list[1] == 'l' && list[2] == 'l') {
            for (i = 1; i <= 649; i++) {
                CycleAdd(tpoke, (u16)i);
            }
        } else {
            const char *c = list;

            while (*c != 0 && sCycleCount < 700) {
                int n = atoi(c);

                if (n > 0 && n <= 649) {
                    CycleAdd(tpoke, (u16)n);
                }
                while (*c != 0 && *c != ',') c++;
                if (*c == ',') c++;
            }
        }
        FreeTPokeData(tpoke);
        NitroPort_Log("[follower] cycle: %d species", sCycleCount);
    }
    if (sCycleCount == 0) {
        return 0;
    }
    {
        const char *sec = getenv("PORT_FOLLOWER_SECONDS");
        int seconds = sec != NULL && atoi(sec) > 0 ? atoi(sec) : 5;

        i = (int)(sCycleFrames++ / (u32)(seconds * 60)) % sCycleCount;
    }
    if (i != sCycleLast) {
        sCycleLast = i;
        sCycleCur = sCycleObj[i] != 0 ? sCycleObj[i] : FollowerIconCarrier(sCycleSpecies[i], 0, 0);
        NitroPort_Log("[follower] cycle %d/%d: species %u, model 0x%x", i + 1, sCycleCount, sCycleSpecies[i], sCycleCur);
    }
    return sCycleCur;
}

/* The lead's walking model, kept until the lead changes (species, sex,
 * form): 0 none (no healthy Pokemon). */
static u16 sFollowerKey[3] = { 0xffff, 0xffff, 0xffff };
static u16 sFollowerObj;
/* Hidden by the port (made, or in an event): shown once it stands next to
 * the player, not on the player's tile. */
static int sFollowerHeld;

static u16 FollowerObjCodeOfParty(Field *field, PokeParty *party, int count);

static u16 FollowerObjCode(Field *field, GameData *gameData)
{
    PokeParty *party = GameData_GetParty(gameData);
    int count = PokeParty_GetPkmCount(party);

    {
        u16 cycled = FollowerCycleObjCode(field);

        if (cycled != 0) {
            return cycled;
        }
    }
    {
        /* (the answer kept while the party's stored bytes are the same: each
         * of the reads below decrypts a Pokemon's data and encrypts it back,
         * every frame, ~3% of the game's thread on an Old 3DS, 2026-12-30; a
         * read leaves the bytes as they were, and any change (HP, a Pokemon,
         * the order) changes them) */
        static u32 sPartyHash;
        static int sPartyKnown;
        static u16 sPartyResult;
        const u32 *words = (const u32 *)(const void *)party;   /* (a word at a time: s32 first, aligned) */
        u32 h = 2166136261u;
        u32 k;

        for (k = 0; k < sizeof(*party) / 4u; k++) {
            h = (h ^ words[k]) * 16777619u;
        }
        for (k = sizeof(*party) & ~3u; k < sizeof(*party); k++) {
            h = (h ^ ((const u8 *)party)[k]) * 16777619u;
        }
        if (sPartyKnown && h == sPartyHash) {
            return sPartyResult;
        }
        sPartyResult = FollowerObjCodeOfParty(field, party, count);
        sPartyHash = h;
        sPartyKnown = 1;
        return sPartyResult;
    }
}

/* (FollowerObjCode's: the party's first healthy Pokemon's model, or 0) */
static u16 FollowerObjCodeOfParty(Field *field, PokeParty *party, int count)
{
    int i;

    for (i = 0; i < count; i++) {
        PartyPkm *pkm = PokeParty_GetPkm(party, i);
        u16 species, form, sex;

        if (PokeParty_GetParam(pkm, PKM_PARAM_IS_EGG, NULL) || PokeParty_GetParam(pkm, PKM_PARAM_HP, NULL) == 0) {
            continue;
        }
        species = (u16)PokeParty_GetParam(pkm, PKM_PARAM_SPECIES, NULL);
        form = (u16)PokeParty_GetParam(pkm, PKM_PARAM_FORM, NULL);
        sex = PokeParty_GetSex(pkm);
        if (species != sFollowerKey[0] || sex != sFollowerKey[1] || form != sFollowerKey[2]) {
            TPokeData *tpoke = LoadTPokeData(Field_GetHeapID(field));
            int index = GetFieldPokemonActorLUTIndex_(tpoke, species, sex, form);

            sFollowerObj = index == TPOKE_INDEX_NONE ? FollowerIconCarrier(species, form, sex)
                                                     : GetPokemonFieldOBJCODE(tpoke, species, sex, form);
            FreeTPokeData(tpoke);
            sFollowerKey[0] = species;
            sFollowerKey[1] = sex;
            sFollowerKey[2] = form;
            NitroPort_Log("[follower] species %u (sex %u, form %u): model 0x%x", species, sex, form, sFollowerObj);
        }
        return sFollowerObj;
    }
    return 0;
}

void PortFollower_Frame(Field *field)
{
    GameSystem *gsys = Field_GetGameSystem(field);
    GameData *gameData = GSYS_GetGameData(gsys);
    MMSys *mmSys = GameData_GetMMSys(gameData);
    FieldActor *player = FindPlayerFieldActor(mmSys);
    FieldActor *actor = FindFieldActor(mmSys, PORT_FOLLOWER_UID);
    FieldPlayer *fieldPlayer = Field_GetPlayer(field);
    u16 obj = 0;
    int dx, dz;

    sFollowerHeap = Field_GetHeapID(field);
    if (player != NULL && fieldPlayer != NULL && NitroPort_Option(NITRO_OPT_FOLLOWER) &&
        !GameData_CheckPairFlag(gameData) && FieldPlayer_GetExState(fieldPlayer) == FLD_PLAYER_EXSTATE_NONE &&
        !CheckActorFlag(player, ACTOR_FLAG_RAIL)) {
        obj = FollowerObjCode(field, gameData);
    }
    if (obj == 0) {
        if (actor != NULL) {
            DeleteActor(actor);
        }
        return;
    }
    if (actor != NULL && FldAct_GetObjCode(actor) != obj) {
        /* (a new look: a new actor where it stands, its old texture let go, so a carrier always loads anew) */
        s16 x = GetGPosX(actor), z = GetGPosZ(actor);
        u16 dir = GetActorFaceDir(actor);
        BOOL hidden = IsActorHidden(actor);

        DeleteActor(actor);
        actor = CreateNewActorByParam(mmSys, x, z, dir, PORT_FOLLOWER_UID, obj, MOVE_CODE_FOLLOW_PLAYER,
                                      GetActorZoneID(player));
        if (actor == NULL) {
            return;
        }
        SetActorHidden(actor, hidden);
        SetActorFlag256(actor, hidden);
    }
    if (actor == NULL) {
        actor = CreateNewActorByParam(mmSys, GetGPosX(player), GetGPosZ(player), GetActorFaceDir(player),
                                      PORT_FOLLOWER_UID, obj, MOVE_CODE_FOLLOW_PLAYER, GetActorZoneID(player));
        if (actor == NULL) {
            return;
        }
        SetActorHidden(actor, TRUE);
        SetActorFlag256(actor, TRUE);
        sFollowerHeld = 1;
    }
    if (GSYS_GetEventRunningFlag(gsys)) {
        /* (scenes, doors, menus: out of the way until it's over) */
        if (!IsActorHidden(actor)) {
            SetActorHidden(actor, TRUE);
            SetActorFlag256(actor, TRUE);
        }
        sFollowerHeld = 1;
        return;
    }
    if (!sFollowerHeld) {
        return;
    }
    dx = GetGPosX(actor) - GetGPosX(player);
    dz = GetGPosZ(actor) - GetGPosZ(player);
    if (dx < 0) dx = -dx;
    if (dz < 0) dz = -dz;
    if (dx + dz == 1) {
        SetActorHidden(actor, FALSE);
        SetActorFlag256(actor, FALSE);
        sFollowerHeld = 0;
    } else if (dx + dz > 1) {
        /* (left behind by the event: onto the player's tile, hidden, out from behind it at the next step) */
        GridPos pos;

        GetActorInitGPos(player, &pos);
        SetActorGPos(actor, pos.x, pos.y, pos.z, GetActorFaceDir(player));
    }
}
