/*
 * The player's own game file (port_rompick.h): a small file browser in the
 * port's menu style, and the checks of the chosen .nds.
 *
 * The browser draws into two pictures of its own (the screens' pixels, rows
 * from the top) and copies them into the framebuffers as the LCDs read them
 * (columns from the bottom) each frame: the upper screen says what to do,
 * the lower one lists the folders and .nds files of a folder of the SD card.
 * Capitals only, as the port's other menus (port_osd.c's font).
 */
#include "port_rompick.h"

#include <3ds.h>
#include <ctype.h>
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "port_osd.h"

extern void NitroPort_Log(const char *fmt, ...);

/* ------------------------------------------------------------- the games */

/* Each supported game: its header's game code, header checksum and used
 * size (header 0x80: where the cartridge's data ends), and the SHA-1 of
 * that many bytes from the start. The part after (the 512 MB dump's
 * padding) isn't the game's: a trimmed file is as good. */
static const struct {
    const char *name;
    char code[4];
    uint16_t crc;
    uint32_t used;
    uint8_t sha1[20];
} sGames[] = {
    { "BLACK 2", { 'I', 'R', 'E', 'O' }, 0x7680, 0x11831A00u,
      { 0xe6, 0xfa, 0x63, 0x9e, 0x0d, 0xa8, 0xde, 0x91, 0x98, 0xf8,
        0x22, 0x08, 0x7d, 0xb9, 0x8c, 0x91, 0xd0, 0x5f, 0xd7, 0x07 } },
    { "WHITE 2", { 'I', 'R', 'D', 'O' }, 0xD75C, 0x117DD400u,
      { 0x46, 0x64, 0x33, 0x43, 0x8e, 0x63, 0x51, 0xa0, 0x51, 0x02,
        0xce, 0x3b, 0xa0, 0xf9, 0x7e, 0x23, 0x76, 0xfa, 0xda, 0x81 } },
};
#define GAME_COUNT ((int)(sizeof(sGames) / sizeof(sGames[0])))

static uint32_t Rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* The game whose header this is (-1: none), and the file's size. */
static int GameOfHeader(const char *path, long *size)
{
    uint8_t h[0x200];
    FILE *f = fopen(path, "rb");
    int i, game = -1;

    *size = 0;
    if (f == NULL) {
        return -1;
    }
    if (fread(h, 1, sizeof(h), f) == sizeof(h) && fseek(f, 0, SEEK_END) == 0) {
        *size = ftell(f);
        for (i = 0; i < GAME_COUNT; i++) {
            if (memcmp(h + 0x0C, sGames[i].code, 4) == 0 && (uint16_t)(h[0x15E] | (h[0x15F] << 8)) == sGames[i].crc &&
                Rd32(h + 0x80) == sGames[i].used) {
                game = i;
            }
        }
    }
    fclose(f);
    return game;
}

int RomPick_QuickCheck(const char *path)
{
    long size;
    int game;

    if (path == NULL || path[0] == '\0') {
        return 0;
    }
    game = GameOfHeader(path, &size);
    return game >= 0 && (unsigned long)size >= sGames[game].used;
}

/* ------------------------------------------------------------------ SHA-1 */

typedef struct {
    uint32_t h[5];
    uint64_t bytes;
    uint8_t block[64];
    uint32_t used;
} Sha1;

static uint32_t Rol(uint32_t v, int n)
{
    return (v << n) | (v >> (32 - n));
}

static void Sha1Block(Sha1 *s, const uint8_t *p)
{
    uint32_t w[80], a, b, c, d, e, t;
    int i;

    for (i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) | ((uint32_t)p[i * 4 + 2] << 8) | p[i * 4 + 3];
    }
    for (; i < 80; i++) {
        w[i] = Rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    a = s->h[0];
    b = s->h[1];
    c = s->h[2];
    d = s->h[3];
    e = s->h[4];
    for (i = 0; i < 80; i++) {
        uint32_t f, k;

        if (i < 20) {
            f = (b & c) | (~b & d);
            k = 0x5A827999u;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1u;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCu;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6u;
        }
        t = Rol(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = Rol(b, 30);
        b = a;
        a = t;
    }
    s->h[0] += a;
    s->h[1] += b;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
}

static void Sha1Init(Sha1 *s)
{
    s->h[0] = 0x67452301u;
    s->h[1] = 0xEFCDAB89u;
    s->h[2] = 0x98BADCFEu;
    s->h[3] = 0x10325476u;
    s->h[4] = 0xC3D2E1F0u;
    s->bytes = 0;
    s->used = 0;
}

static void Sha1Update(Sha1 *s, const uint8_t *p, size_t n)
{
    s->bytes += n;
    if (s->used != 0) {
        while (n != 0 && s->used < 64) {
            s->block[s->used++] = *p++;
            n--;
        }
        if (s->used < 64) {
            return;
        }
        Sha1Block(s, s->block);
        s->used = 0;
    }
    for (; n >= 64; n -= 64, p += 64) {
        Sha1Block(s, p);
    }
    memcpy(s->block, p, n);
    s->used = (uint32_t)n;
}

static void Sha1Final(Sha1 *s, uint8_t out[20])
{
    uint64_t bits = s->bytes * 8u;
    uint8_t pad = 0x80, zero = 0, len[8];
    int i;

    Sha1Update(s, &pad, 1);
    while (s->used != 56) {
        Sha1Update(s, &zero, 1);
    }
    for (i = 0; i < 8; i++) {
        len[i] = (uint8_t)(bits >> (56 - 8 * i));
    }
    Sha1Update(s, len, 8);
    for (i = 0; i < 20; i++) {
        out[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
    }
}

/* -------------------------------------------------------------- drawing */

#define TOP_W 400
#define BOT_W 320
#define SCR_H 240

static uint16_t sTopPx[TOP_W * SCR_H];
static uint16_t sBotPx[BOT_W * SCR_H];
static const PortOsdCanvas sTop = { sTopPx, TOP_W, SCR_H, TOP_W };
static const PortOsdCanvas sBot = { sBotPx, BOT_W, SCR_H, BOT_W };

/* A picture into a screen's framebuffer: 240 pixels a column from the
 * screen's bottom. */
static void Present(void)
{
    u16 fw, fh;
    uint16_t *fb;
    int x, y;

    fb = (uint16_t *)gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fw, &fh);
    for (x = 0; x < TOP_W; x++) {
        for (y = 0; y < SCR_H; y++) {
            fb[x * SCR_H + (SCR_H - 1 - y)] = sTopPx[y * TOP_W + x];
        }
    }
    fb = (uint16_t *)gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &fw, &fh);
    for (x = 0; x < BOT_W; x++) {
        for (y = 0; y < SCR_H; y++) {
            fb[x * SCR_H + (SCR_H - 1 - y)] = sBotPx[y * BOT_W + x];
        }
    }
    gfxFlushBuffers();
    gfxSwapBuffers();
    gspWaitForVBlank();
}

/* A name as the font can draw it: capitals, '?' for what it hasn't. */
static void Shown(char *out, size_t n, const char *s)
{
    size_t i;

    for (i = 0; i + 1 < n && s[i]; i++) {
        unsigned char ch = (unsigned char)s[i];

        out[i] = ch < 0x80 && isprint(ch) ? (char)toupper(ch) : '?';
        if (out[i] == '#' || out[i] == '%' || out[i] == '$' || out[i] == '@' || out[i] == '=' || out[i] == '~' ||
            out[i] == '{' || out[i] == '}' || out[i] == ';' || out[i] == '^' || out[i] == '`' || out[i] == '"' ||
            out[i] == '*' || out[i] == '|' || out[i] == '\\') {
            out[i] = '?';
        }
    }
    out[i] = '\0';
}

/* Text cut to fit width pixels: its end ("..." after what fits), or its
 * start (fromLeft: "..." before the end that fits, for a long path). */
static void Fit(char *s, int width, int fromLeft)
{
    size_t n = strlen(s);

    if (PortOsd_TextWidth(s) <= width) {
        return;
    }
    if (fromLeft) {
        char buf[600];
        size_t k;

        for (k = 1; k < n; k++) {
            snprintf(buf, sizeof(buf), "...%s", s + k);
            if (PortOsd_TextWidth(buf) <= width) {
                break;
            }
        }
        snprintf(s, n + 1, "%s", buf);
        return;
    }
    while (n > 0) {
        s[--n] = '\0';
        if (n >= 3) {
            char buf[600];

            snprintf(buf, sizeof(buf), "%.*s...", (int)n, s);
            if (PortOsd_TextWidth(buf) <= width) {
                snprintf(s, n + 4, "%s", buf);
                return;
            }
        }
    }
}

static void TextCentered(const PortOsdCanvas *c, int cx, int y, const char *s, uint32_t rgb)
{
    PortOsd_Text(c, cx - PortOsd_TextWidth(s) / 2, y, s, rgb);
}

static void Card(const PortOsdCanvas *c, int x0, int y0, int x1, int y1)
{
    PortOsd_Box(c, x0, y0, x1, y1, PORT_OSD_NAVY, PORT_OSD_FILL, PORT_OSD_TOP, 1, PORT_OSD_SHADE, 2);
}

/* The upper screen: what this is and what to do; a line about the last try
 * (red), and a bar (progress 0..1000, or -1 for none). */
static void DrawTop(const char *status, int progress)
{
    PortOsd_Rect(&sTop, 0, 0, TOP_W - 1, SCR_H - 1, PORT_OSD_BACK);
    Card(&sTop, 40, 30, 359, 209);
    TextCentered(&sTop, 200, 44, "BLACK AND WHITE 2 3DS", PORT_OSD_INK);
    PortOsd_Rect(&sTop, 52, 60, 347, 60, PORT_OSD_DIVIDER);
    TextCentered(&sTop, 200, 72, "CHOOSE YOUR GAME FILE", PORT_OSD_VALUE);
    TextCentered(&sTop, 200, 92, "YOUR OWN POKeMON BLACK 2 OR WHITE 2", PORT_OSD_INK);
    TextCentered(&sTop, 200, 104, "(USA) .NDS, ANYWHERE ON THE SD CARD", PORT_OSD_INK);
    TextCentered(&sTop, 200, 126, "UP/DOWN MOVE   LEFT/RIGHT PAGE", PORT_OSD_INK_OFF);
    TextCentered(&sTop, 200, 138, "A OPEN   B BACK   START QUIT", PORT_OSD_INK_OFF);
    if (status != NULL && status[0]) {
        char s[96];

        /* (the messages are the program's own: capitals, POKeMON's e) */
        snprintf(s, sizeof(s), "%s", status);
        Fit(s, 300, 0);
        TextCentered(&sTop, 200, 164, s, progress >= 0 ? PORT_OSD_INK : PORT_OSD_VALUE);
    }
    if (progress >= 0) {
        int w = 260 * (progress > 1000 ? 1000 : progress) / 1000;

        PortOsd_Box(&sTop, 68, 182, 331, 194, PORT_OSD_NAVY, PORT_OSD_CELL, 0, 0, 0, 0);
        if (w > 0) {
            PortOsd_Rect(&sTop, 70, 184, 69 + w, 192, PORT_OSD_SEL);
        }
    }
}

/* ------------------------------------------------------------ the browser */

#define MAX_ENTRIES 1024
#define ROWS 12
#define ROW_H 17
#define LIST_Y 27

typedef struct {
    char name[256];
    int dir;
} Entry;

static Entry sEntries[MAX_ENTRIES];
static int sCount;

static int EndsWithNds(const char *s)
{
    size_t n = strlen(s);

    return n > 4 && strcasecmp(s + n - 4, ".nds") == 0;
}

static int CompareEntries(const void *a, const void *b)
{
    const Entry *x = (const Entry *)a, *y = (const Entry *)b;

    if (x->dir != y->dir) {
        return y->dir - x->dir;
    }
    return strcasecmp(x->name, y->name);
}

/* A folder's subfolders and .nds files, the subfolders first; ".." first of
 * all below the card's root. */
static void List(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;

    sCount = 0;
    if (strcmp(dir, "sdmc:/") != 0) {
        snprintf(sEntries[0].name, sizeof(sEntries[0].name), "..");
        sEntries[0].dir = 1;
        sCount = 1;
    }
    if (d == NULL) {
        return;
    }
    while ((e = readdir(d)) != NULL && sCount < MAX_ENTRIES) {
        int isDir;

        if (e->d_name[0] == '.') {
            continue;
        }
        if (e->d_type == DT_DIR) {
            isDir = 1;
        } else if (e->d_type == DT_REG) {
            isDir = 0;
        } else {
            char full[768];
            struct stat st;

            snprintf(full, sizeof(full), "%s%s", dir, e->d_name);
            isDir = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
        }
        if (!isDir && !EndsWithNds(e->d_name)) {
            continue;
        }
        snprintf(sEntries[sCount].name, sizeof(sEntries[sCount].name), "%s", e->d_name);
        sEntries[sCount].dir = isDir;
        sCount++;
    }
    closedir(d);
    {
        int skip = strcmp(dir, "sdmc:/") != 0;

        qsort(sEntries + skip, (size_t)(sCount - skip), sizeof(Entry), CompareEntries);
    }
}

static void DrawList(const char *dir, int sel, int first)
{
    char s[600];
    int i;

    PortOsd_Rect(&sBot, 0, 0, BOT_W - 1, SCR_H - 1, PORT_OSD_BACK);
    Card(&sBot, 2, 2, BOT_W - 3, 22);
    Shown(s, sizeof(s), dir + 5);   /* (without "sdmc:") */
    Fit(s, 250, 1);
    PortOsd_Text(&sBot, 8, 8, s, PORT_OSD_INK);
    if (sCount > 0) {
        snprintf(s, sizeof(s), "%d/%d", sel + 1, sCount);
        PortOsd_Text(&sBot, BOT_W - 8 - PortOsd_TextWidth(s), 8, s, PORT_OSD_VALUE);
    }
    if (sCount == 0 || (sCount == 1 && strcmp(sEntries[0].name, "..") == 0)) {
        TextCentered(&sBot, BOT_W / 2, 110, "NO FOLDERS OR .NDS FILES HERE", PORT_OSD_INK_OFF);
    }
    for (i = 0; i < ROWS && first + i < sCount; i++) {
        const Entry *e = &sEntries[first + i];
        int y = LIST_Y + i * ROW_H, chosen = first + i == sel;

        if (chosen) {
            PortOsd_Box(&sBot, 4, y, BOT_W - 13, y + ROW_H - 2, PORT_OSD_SEL_OUTLINE, PORT_OSD_SEL, PORT_OSD_SEL, 0,
                        PORT_OSD_SEL_SHADE, 1);
        } else {
            PortOsd_Box(&sBot, 4, y, BOT_W - 13, y + ROW_H - 2, PORT_OSD_NAVY, PORT_OSD_FILL, PORT_OSD_TOP, 1,
                        PORT_OSD_SHADE, 1);
        }
        if (strcmp(e->name, "..") == 0) {
            snprintf(s, sizeof(s), "< BACK");
        } else {
            Shown(s, sizeof(s), e->name);
            if (e->dir) {
                strncat(s, "/", sizeof(s) - strlen(s) - 1);
            }
        }
        Fit(s, BOT_W - 34, 0);
        PortOsd_Text(&sBot, 10, y + 3, s,
                     chosen ? PORT_OSD_SEL_INK : e->dir ? PORT_OSD_COLUMN : PORT_OSD_INK);
    }
    /* (where the rows are in the list) */
    PortOsd_Rect(&sBot, BOT_W - 9, LIST_Y, BOT_W - 6, LIST_Y + ROWS * ROW_H - 2, PORT_OSD_PANEL);
    if (sCount > ROWS) {
        int h = ROWS * ROW_H - 2, top = h * first / sCount, len = h * ROWS / sCount;

        PortOsd_Rect(&sBot, BOT_W - 9, LIST_Y + top, BOT_W - 6, LIST_Y + top + (len < 6 ? 6 : len), PORT_OSD_NAVY);
    }
}

/* The used part's SHA-1 against the game's, the bar on the upper screen.
 * 1 if it is the game; 0 not; -1 closing. */
static int Verify(const char *path, int game)
{
    enum { CHUNK = 1024 * 1024 };
    uint8_t *buf = (uint8_t *)malloc(CHUNK), digest[20];
    FILE *f = fopen(path, "rb");
    uint32_t left = sGames[game].used, done = 0;
    char status[64];
    Sha1 s;
    int ok = 0;

    if (buf == NULL || f == NULL) {
        free(buf);
        if (f != NULL) {
            fclose(f);
        }
        return 0;
    }
    setvbuf(f, NULL, _IONBF, 0);
    Sha1Init(&s);
    snprintf(status, sizeof(status), "CHECKING POKeMON %s...", sGames[game].name);
    while (left > 0) {
        uint32_t n = left < CHUNK ? left : CHUNK;

        if (!aptMainLoop()) {
            ok = -1;
            break;
        }
        if (fread(buf, 1, n, f) != n) {
            break;
        }
        Sha1Update(&s, buf, n);
        left -= n;
        done += n;
        DrawTop(status, (int)((uint64_t)done * 1000u / sGames[game].used));
        Present();
    }
    fclose(f);
    free(buf);
    if (left == 0 && ok == 0) {
        Sha1Final(&s, digest);
        ok = memcmp(digest, sGames[game].sha1, 20) == 0;
    }
    return ok;
}

int RomPick_Run(char *out, size_t outSize)
{
    char dir[512] = "sdmc:/", status[96] = "";
    int sel = 0, first = 0, held = 0, result = 0;

    gfxSet3D(false);
    List(dir);
    NitroPort_Log("[rompick] choosing the game file");
    while (aptMainLoop()) {
        u32 down, keys;
        int move = 0;

        hidScanInput();
        down = hidKeysDown();
        keys = hidKeysHeld();
        if (down & KEY_START) {
            break;
        }
        /* (up and down repeat while held) */
        if (keys & (KEY_UP | KEY_DOWN | KEY_LEFT | KEY_RIGHT)) {
            held++;
        } else {
            held = 0;
        }
        if ((down & KEY_DOWN) || ((keys & KEY_DOWN) && held > 18 && held % 4 == 0)) move = 1;
        if ((down & KEY_UP) || ((keys & KEY_UP) && held > 18 && held % 4 == 0)) move = -1;
        if ((down & KEY_RIGHT) || ((keys & KEY_RIGHT) && held > 18 && held % 6 == 0)) move = ROWS;
        if ((down & KEY_LEFT) || ((keys & KEY_LEFT) && held > 18 && held % 6 == 0)) move = -ROWS;
        if (move != 0 && sCount > 0) {
            sel += move;
            if (sel < 0) sel = move == -1 ? sCount - 1 : 0;
            if (sel >= sCount) sel = move == 1 ? 0 : sCount - 1;
        }
        if (down & KEY_TOUCH) {
            touchPosition t;
            int row;

            hidTouchRead(&t);
            row = ((int)t.py - LIST_Y) / ROW_H;
            if ((int)t.py >= LIST_Y && row >= 0 && row < ROWS && first + row < sCount && t.px < BOT_W - 12) {
                if (first + row == sel) {
                    down |= KEY_A;   /* (a second touch opens) */
                } else {
                    sel = first + row;
                }
            }
        }
        if ((down & KEY_B) && strcmp(dir, "sdmc:/") != 0) {
            sel = 0;
            down |= KEY_A;
        }
        if ((down & KEY_A) && sCount > 0) {
            Entry *e = &sEntries[sel];

            if (e->dir) {
                size_t n = strlen(dir);
                char was[256] = "";

                if (strcmp(e->name, "..") == 0) {
                    /* (up a folder: the one left chosen in its parent) */
                    dir[n - 1] = '\0';
                    snprintf(was, sizeof(was), "%s", strrchr(dir, '/') + 1);
                    strrchr(dir, '/')[1] = '\0';
                } else if (n + strlen(e->name) + 2 < sizeof(dir)) {
                    strcat(dir, e->name);
                    strcat(dir, "/");
                }
                List(dir);
                sel = first = 0;
                if (was[0]) {
                    int i;

                    for (i = 0; i < sCount; i++) {
                        if (strcmp(sEntries[i].name, was) == 0) {
                            sel = i;
                        }
                    }
                }
                status[0] = '\0';
            } else {
                char path[768];
                long size;
                int game, ok;

                snprintf(path, sizeof(path), "%s%s", dir, e->name);
                game = GameOfHeader(path, &size);
                NitroPort_Log("[rompick] %s: %s", path, game >= 0 ? sGames[game].name : "not one of the games");
                if (game < 0) {
                    snprintf(status, sizeof(status), "THAT'S NOT POKeMON BLACK 2 OR WHITE 2 (USA)");
                } else if ((unsigned long)size < sGames[game].used) {
                    snprintf(status, sizeof(status), "THAT FILE IS CUT SHORT");
                } else {
                    ok = Verify(path, game);
                    if (ok < 0) {
                        break;
                    }
                    NitroPort_Log("[rompick] SHA-1 of the used part: %s", ok ? "matches" : "doesn't match");
                    if (ok && strlen(path) < outSize) {
                        snprintf(out, outSize, "%s", path);
                        result = 1;
                        DrawTop("GAME FILE OK. STARTING...", 1000);
                        Present();
                        break;
                    }
                    snprintf(status, sizeof(status), "THAT FILE IS CHANGED OR DAMAGED (CHECKSUM)");
                }
            }
        }
        if (sel < first) first = sel;
        if (sel >= first + ROWS) first = sel - ROWS + 1;
        DrawTop(status, -1);
        DrawList(dir, sel, first);
        Present();
    }
    gfxSet3D(true);
    return result;
}

/* ------------------------------------------------- TWiLight Menu++'s saves */

#define DS_SAVE_SIZE (512 * 1024)

/* A file's checksum (FNV-1a over its bytes), 0 if it isn't a DS save's size
 * or can't be read. */
static uint32_t SaveSum(const char *path, uint8_t *buf)
{
    FILE *f = fopen(path, "rb");
    size_t n;
    uint32_t h = 2166136261u;

    if (f == NULL) {
        return 0;
    }
    n = fread(buf, 1, DS_SAVE_SIZE + 1, f);
    fclose(f);
    if (n != DS_SAVE_SIZE) {
        NitroPort_Log("[twilight] %s: %lu bytes, not a DS save's", path, (unsigned long)n);
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        h = (h ^ buf[i]) * 16777619u;
    }
    return h ? h : 1;
}

static u64 MTime(const char *path)
{
    u64 t = 0;

    if (R_FAILED(archive_getmtime(path, &t))) {
        return 0;
    }
    return t;
}

static int CopyFile(const char *from, const char *to, uint8_t *buf)
{
    FILE *f = fopen(from, "rb");
    size_t n;

    if (f == NULL) {
        return 0;
    }
    n = fread(buf, 1, DS_SAVE_SIZE, f);
    fclose(f);
    if (n != DS_SAVE_SIZE || (f = fopen(to, "wb")) == NULL) {
        return 0;
    }
    n = fwrite(buf, 1, DS_SAVE_SIZE, f);
    return fclose(f) == 0 && n == DS_SAVE_SIZE;
}

/* The question, on the upper screen; the lower one plain. */
static void DrawTwilight(const char *file, const char *status)
{
    char s[96];

    PortOsd_Rect(&sTop, 0, 0, TOP_W - 1, SCR_H - 1, PORT_OSD_BACK);
    Card(&sTop, 30, 30, 369, 209);
    TextCentered(&sTop, 200, 44, "BLACK AND WHITE 2 3DS", PORT_OSD_INK);
    PortOsd_Rect(&sTop, 42, 60, 357, 60, PORT_OSD_DIVIDER);
    TextCentered(&sTop, 200, 72, "A NEWER SAVE FROM TWILIGHT MENU++", PORT_OSD_VALUE);
    Shown(s, sizeof(s), file);
    Fit(s, 320, 1);
    TextCentered(&sTop, 200, 92, s, PORT_OSD_INK);
    TextCentered(&sTop, 200, 112, "USE IT HERE? THIS GAME'S SAVE IS KEPT", PORT_OSD_INK);
    TextCentered(&sTop, 200, 124, "AS BLACK2.SAV.BEFORE-TWILIGHT", PORT_OSD_INK);
    TextCentered(&sTop, 200, 150, "A USE IT   B KEEP THIS GAME'S SAVE", PORT_OSD_INK_OFF);
    if (status != NULL && status[0]) {
        TextCentered(&sTop, 200, 176, status, PORT_OSD_VALUE);
    }
    PortOsd_Rect(&sBot, 0, 0, BOT_W - 1, SCR_H - 1, PORT_OSD_BACK);
    Present();
}

int RomPick_OfferTwilightSave(const char *gameFile, const char *savePath, const char *seenPath, int quickStart)
{
    static uint8_t buf[DS_SAVE_SIZE + 1];
    char dir[512], base[256], cand[2][800];
    const char *slash, *name;
    uint32_t ours, theirs, seen = 0;
    int i, best = -1;
    uint32_t bestSum = 0;
    u64 bestTime = 0;
    FILE *f;

    if (gameFile == NULL || gameFile[0] == '\0') {
        return 0;
    }
    slash = strrchr(gameFile, '/');
    if (slash == NULL) {
        return 0;
    }
    snprintf(dir, sizeof(dir), "%.*s", (int)(slash - gameFile), gameFile);
    name = slash + 1;
    snprintf(base, sizeof(base), "%s", name);
    if (strlen(base) > 4 && strcasecmp(base + strlen(base) - 4, ".nds") == 0) {
        base[strlen(base) - 4] = '\0';
    }
    /* (TWiLight's two places: a saves folder beside the ROM, its default, or beside the ROM itself) */
    snprintf(cand[0], sizeof(cand[0]), "%s/saves/%s.sav", dir, base);
    snprintf(cand[1], sizeof(cand[1]), "%s/%s.sav", dir, base);
    if ((f = fopen(seenPath, "r")) != NULL) {
        unsigned long v;

        if (fscanf(f, "%lx", &v) == 1) {
            seen = (uint32_t)v;
        }
        fclose(f);
    }
    ours = SaveSum(savePath, buf);
    for (i = 0; i < 2; i++) {
        u64 t;

        theirs = SaveSum(cand[i], buf);
        /* (a save that differs from this game's and wasn't offered before:
         * the files' times aren't to be trusted, Azahar's came out as
         * nonsense, so "newer" is "not this one and not seen") */
        if (theirs == 0 || theirs == ours || theirs == seen) {
            continue;
        }
        t = MTime(cand[i]);
        if (best < 0 || t > bestTime) {
            best = i;
            bestSum = theirs;
            bestTime = t;
        }
    }
    if (best < 0) {
        return 0;
    }
    if (quickStart) {
        NitroPort_Log("[twilight] a newer save, %s: not asked (quick start)", cand[best]);
        return 0;
    }
    NitroPort_Log("[twilight] a newer save: %s", cand[best]);
    gfxSet3D(false);
    while (aptMainLoop()) {
        u32 down;

        /* (drawn each frame: the screens are double-buffered) */
        DrawTwilight(cand[best], NULL);
        hidScanInput();
        down = hidKeysDown();
        if (down & (KEY_A | KEY_B)) {
            int imported = 0;

            if (down & KEY_A) {
                char backup[600];

                snprintf(backup, sizeof(backup), "%s.before-twilight", savePath);
                if (ours == 0 || CopyFile(savePath, backup, buf)) {
                    imported = CopyFile(cand[best], savePath, buf);
                }
                for (i = 0; !imported && i < 120; i++) {
                    DrawTwilight(cand[best], "COULDN'T COPY IT: THIS GAME'S SAVE IS KEPT");
                }
                NitroPort_Log("[twilight] %s", imported ? "imported (the old save: .before-twilight)" : "import failed");
            } else {
                NitroPort_Log("[twilight] kept this game's save");
            }
            /* (asked once a save: the next question is for another one) */
            if ((f = fopen(seenPath, "w")) != NULL) {
                fprintf(f, "%08lx\n", (unsigned long)bestSum);
                fclose(f);
            }
            /* (both screens black in both buffers: the game draws the DS's
             * picture in their middle, and the question stayed in the
             * margins) */
            for (i = 0; i < 2; i++) {
                PortOsd_Rect(&sTop, 0, 0, TOP_W - 1, SCR_H - 1, 0);
                PortOsd_Rect(&sBot, 0, 0, BOT_W - 1, SCR_H - 1, 0);
                Present();
            }
            gfxSet3D(true);
            return imported;
        }
    }
    return 0;
}
