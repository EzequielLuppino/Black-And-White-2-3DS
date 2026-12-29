/*
 * bw2-host: the console's end of the scripted test loop, in place of ftpd.
 *
 * A small HTTP server on port 8081 (the game's own network console is on
 * 8080) that hands over and takes files on the SD card and launches a 3dsx
 * through Rosalina's hb:ldr, as the Homebrew Launcher would. The debug
 * build's PORT_QUIT_LAUNCH=/3ds/bw2-host.3dsx closes into it, and
 * port/tools/scripted_run.sh starts the next run from it, so a chain of runs
 * needs no one at the console.
 *
 *   GET  /                 "bw2-host", for the PC to see it's this
 *   GET  /file/PATH        a file (PATH from the SD card's root)
 *   PUT  /file/PATH        a file, written as PATH.part, renamed when whole
 *   GET  /sum/PATH         its size and FNV-1a, "SIZE HASH"
 *   GET  /list/PATH        a folder: "SIZE NAME" a line ("-1 NAME" a folder)
 *   GET  /delete/PATH      a file removed
 *   GET  /mkdir/PATH       a folder made
 *   GET  /launch/PATH      that 3dsx run next (hb:ldr), this app closed
 *   GET  /titles           the installed titles: "TITLEID MEDIA" a line
 *   GET  /title/ID[/MEDIA] that installed title run next (MEDIA sd, the
 *                          default, nand or card; ID 16 hex digits)
 *   GET  /reboot           the console restarted (Luma's kernel call)
 *   GET  /exit             this app closed (back to the Homebrew Launcher)
 *
 * No password: like ftpd, for the home network only. START closes it too.
 */
#include <3ds.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define PORT 8081
#define CHUNK (64 * 1024)
#define SOC_BYTES 0x100000

static u32 *s_soc;
static int s_soc_on;
static char s_chunk[CHUNK];
static int s_quit;
static char s_launch[300];
static u64 s_title;
static u8 s_title_media;
static int s_reboot;

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

/* ---------------------------------------------------------- the Wi-Fi */

/* (an app brings the console's Wi-Fi up itself: ac's default connection,
 * as the game's network console does, debug_net.c's wifi_up) */
static int wifi_up(void)
{
    acuConfig config;
    Handle ev = 0;
    u32 wifi = 0;
    Result rc;
    int i;

    if (R_SUCCEEDED(ACU_GetWifiStatus(&wifi)) && wifi != 0) {
        return 1;
    }
    rc = ACU_CreateDefaultConfig(&config);
    if (R_SUCCEEDED(rc)) {
        rc = ACU_SetNetworkArea(&config, 2);
    }
    if (R_SUCCEEDED(rc)) {
        rc = ACU_SetAllowApType(&config, (u8)AC_AP_TYPE_ALL);
    }
    if (R_SUCCEEDED(rc)) {
        rc = ACU_SetRequestEulaVersion(&config);
    }
    if (R_SUCCEEDED(rc)) {
        rc = svcCreateEvent(&ev, RESET_STICKY);
    }
    if (R_SUCCEEDED(rc)) {
        rc = ACU_ConnectAsync(&config, ev);
    }
    if (R_FAILED(rc)) {
        say("Wi-Fi: connect failed (%08lx)", (unsigned long)rc);
        if (ev != 0) {
            svcCloseHandle(ev);
        }
        return 0;
    }
    /* (up to 30 s, the keys still read: START gives up) */
    for (i = 0; i < 300; i++) {
        if (svcWaitSynchronization(ev, 100000000LL) == 0) {
            break;
        }
        hidScanInput();
        if (hidKeysDown() & KEY_START) {
            break;
        }
    }
    svcCloseHandle(ev);
    return R_SUCCEEDED(ACU_GetWifiStatus(&wifi)) && wifi != 0;
}

/* ------------------------------------------------------------ requests */

/* (a client that stops sending: given up after 10 s rather than this app
 * stuck in recv) */
static int recv_some(int c, char *buf, size_t want)
{
    struct pollfd p;

    p.fd = c;
    p.events = POLLIN;
    p.revents = 0;
    if (poll(&p, 1, 10000) <= 0) {
        return -1;
    }
    return (int)recv(c, buf, want, 0);
}

static void send_all(int c, const void *data, size_t len)
{
    const char *p = (const char *)data;

    while (len > 0) {
        ssize_t n = send(c, p, len, 0);

        if (n <= 0) {
            return;
        }
        p += n;
        len -= (size_t)n;
    }
}

static void respond(int c, const char *status, const char *body)
{
    char head[160];
    size_t len = strlen(body);

    snprintf(head, sizeof(head), "HTTP/1.0 %s\r\nContent-Length: %u\r\nContent-Type: text/plain\r\n"
             "Connection: close\r\n\r\n", status, (unsigned)len);
    send_all(c, head, strlen(head));
    send_all(c, body, len);
}

/* (the path after the request's prefix: on the SD card, no "..") */
static int sd_path(const char *rest, char *out, size_t size)
{
    if (rest[0] == '\0' || strstr(rest, "..") != NULL || strlen(rest) + 7 >= size) {
        return 0;
    }
    snprintf(out, size, "sdmc:/%s", rest);
    return 1;
}

static void get_file(int c, const char *path)
{
    FILE *f = fopen(path, "rb");
    char head[160];
    long size;
    size_t n;

    if (f == NULL) {
        respond(c, "404 Not Found", "no such file\n");
        return;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    snprintf(head, sizeof(head), "HTTP/1.0 200 OK\r\nContent-Length: %ld\r\n"
             "Content-Type: application/octet-stream\r\nConnection: close\r\n\r\n", size);
    send_all(c, head, strlen(head));
    while ((n = fread(s_chunk, 1, CHUNK, f)) > 0) {
        send_all(c, s_chunk, n);
    }
    fclose(f);
    say("sent %s (%ld bytes)", path + 5, size);
}

static void put_file(int c, const char *path, long length, const char *have, size_t haveLen)
{
    char part[310];
    FILE *f;
    long left = length;

    if (length < 0) {
        respond(c, "411 Length Required", "Content-Length wanted\n");
        return;
    }
    snprintf(part, sizeof(part), "%s.part", path);
    f = fopen(part, "wb");
    if (f == NULL) {
        respond(c, "500 Internal Error", "cannot write the file\n");
        return;
    }
    /* (the body's start, read with the head) */
    if (haveLen > (size_t)left) {
        haveLen = (size_t)left;
    }
    if (haveLen > 0 && fwrite(have, 1, haveLen, f) != haveLen) {
        left = -1;
    } else {
        left -= (long)haveLen;
    }
    while (left > 0) {
        int got = recv_some(c, s_chunk, left > CHUNK ? CHUNK : (size_t)left);

        if (got <= 0 || fwrite(s_chunk, 1, (size_t)got, f) != (size_t)got) {
            break;
        }
        left -= got;
    }
    fclose(f);
    if (left != 0) {
        remove(part);
        respond(c, "500 Internal Error", "transfer cut short\n");
        say("PUT %s: cut short", path + 5);
        return;
    }
    remove(path);
    if (rename(part, path) != 0) {
        respond(c, "500 Internal Error", "cannot rename the file\n");
        return;
    }
    respond(c, "200 OK", "written\n");
    say("got %s (%ld bytes)", path + 5, length);
}

static void sum_file(int c, const char *path)
{
    FILE *f = fopen(path, "rb");
    u32 h = 2166136261u;
    unsigned long size = 0;
    size_t n, k;
    char out[48];

    if (f == NULL) {
        respond(c, "404 Not Found", "no such file\n");
        return;
    }
    while ((n = fread(s_chunk, 1, CHUNK, f)) > 0) {
        for (k = 0; k < n; k++) {
            h = (h ^ (u8)s_chunk[k]) * 16777619u;
        }
        size += n;
    }
    fclose(f);
    snprintf(out, sizeof(out), "%lu %08lx\n", size, (unsigned long)h);
    respond(c, "200 OK", out);
}

static void list_dir(int c, const char *path)
{
    DIR *d = opendir(path);
    struct dirent *e;
    size_t at = 0;
    static char out[32 * 1024];

    if (d == NULL) {
        respond(c, "404 Not Found", "no such folder\n");
        return;
    }
    out[0] = '\0';
    while ((e = readdir(d)) != NULL && at < sizeof(out) - 300) {
        char full[600];
        struct stat st;

        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        if (stat(full, &st) == 0) {
            at += (size_t)snprintf(out + at, sizeof(out) - at, "%ld %s\n",
                                   S_ISDIR(st.st_mode) ? -1L : (long)st.st_size, e->d_name);
        }
    }
    closedir(d);
    respond(c, "200 OK", out);
}

/* (the installed titles, the SD card's and the system's) */
static void list_titles(int c)
{
    static char out[32 * 1024];
    static u64 ids[1024];
    size_t at = 0;
    int m;

    out[0] = '\0';
    if (R_FAILED(amInit())) {
        respond(c, "500 Internal Error", "am unavailable\n");
        return;
    }
    for (m = 0; m < 2; m++) {
        FS_MediaType media = m == 0 ? MEDIATYPE_SD : MEDIATYPE_NAND;
        u32 count = 0, read = 0, i;

        if (R_FAILED(AM_GetTitleCount(media, &count))) {
            continue;
        }
        if (count > 1024) {
            count = 1024;
        }
        if (R_FAILED(AM_GetTitleList(&read, media, count, ids))) {
            continue;
        }
        for (i = 0; i < read && at < sizeof(out) - 40; i++) {
            at += (size_t)snprintf(out + at, sizeof(out) - at, "%016llx %s\n", (unsigned long long)ids[i],
                                   m == 0 ? "sd" : "nand");
        }
    }
    amExit();
    respond(c, "200 OK", out);
}

static void handle(int c)
{
    static char req[4096];
    size_t len = 0;
    char *end = NULL, *line, *sp;
    char method[8], target[300], path[300];
    long length = -1;

    /* (the head, and maybe the body's start with it) */
    while (len < sizeof(req) - 1) {
        int got = recv_some(c, req + len, sizeof(req) - 1 - len);

        if (got <= 0) {
            return;
        }
        len += (size_t)got;
        req[len] = '\0';
        if ((end = strstr(req, "\r\n\r\n")) != NULL) {
            break;
        }
    }
    if (end == NULL || sscanf(req, "%7s %299s", method, target) != 2) {
        respond(c, "400 Bad Request", "bad request\n");
        return;
    }
    for (line = strstr(req, "\r\n"); line != NULL && line < end; line = strstr(line + 2, "\r\n")) {
        if (strncasecmp(line + 2, "Content-Length:", 15) == 0) {
            length = atol(line + 17);
        }
    }
    sp = end + 4;
    say("%s %s", method, target);

    if (strcmp(method, "PUT") == 0 && strncmp(target, "/file/", 6) == 0 && sd_path(target + 6, path, sizeof(path))) {
        put_file(c, path, length, sp, len - (size_t)(sp - req));
    } else if (strcmp(method, "GET") != 0) {
        respond(c, "405 Method Not Allowed", "GET or PUT /file/... only\n");
    } else if (strcmp(target, "/") == 0) {
        respond(c, "200 OK", "bw2-host\n");
    } else if (strncmp(target, "/file/", 6) == 0 && sd_path(target + 6, path, sizeof(path))) {
        get_file(c, path);
    } else if (strncmp(target, "/sum/", 5) == 0 && sd_path(target + 5, path, sizeof(path))) {
        sum_file(c, path);
    } else if (strncmp(target, "/list/", 6) == 0 && sd_path(target + 6, path, sizeof(path))) {
        list_dir(c, path);
    } else if (strncmp(target, "/delete/", 8) == 0 && sd_path(target + 8, path, sizeof(path))) {
        int ok = remove(path) == 0;

        respond(c, ok ? "200 OK" : "404 Not Found", ok ? "removed\n" : "not removed\n");
    } else if (strncmp(target, "/launch/", 8) == 0 && sd_path(target + 8, path, sizeof(path))) {
        struct stat st;

        if (stat(path, &st) != 0 || st.st_size < 1024) {
            respond(c, "404 Not Found", "no such 3dsx\n");
        } else {
            snprintf(s_launch, sizeof(s_launch), "/%s", target + 8);
            respond(c, "200 OK", "launching\n");
            s_quit = 1;
        }
    } else if (strncmp(target, "/mkdir/", 7) == 0 && sd_path(target + 7, path, sizeof(path))) {
        int ok = mkdir(path, 0777) == 0 || errno == EEXIST;

        respond(c, ok ? "200 OK" : "500 Internal Error", ok ? "made\n" : "not made\n");
    } else if (strcmp(target, "/titles") == 0) {
        list_titles(c);
    } else if (strncmp(target, "/title/", 7) == 0 && strlen(target) >= 7 + 16) {
        char *rest;
        u64 id = strtoull(target + 7, &rest, 16);
        u8 media = MEDIATYPE_SD;

        if (strcmp(rest, "/nand") == 0) {
            media = MEDIATYPE_NAND;
        } else if (strcmp(rest, "/card") == 0) {
            media = MEDIATYPE_GAME_CARD;
        } else if (*rest != '\0' && strcmp(rest, "/sd") != 0) {
            id = 0;
        }
        if (id == 0) {
            respond(c, "400 Bad Request", "/title/16-hex-digits[/sd|/nand|/card]\n");
        } else {
            s_title = id;
            s_title_media = media;
            respond(c, "200 OK", "launching\n");
            s_quit = 1;
        }
    } else if (strcmp(target, "/reboot") == 0) {
        respond(c, "200 OK", "rebooting\n");
        s_reboot = 1;
        s_quit = 1;
    } else if (strcmp(target, "/exit") == 0) {
        respond(c, "200 OK", "closing\n");
        s_quit = 1;
    } else {
        respond(c, "404 Not Found", "unknown request\n");
    }
}

/* ------------------------------------------------------------- launch */

/* (the next 3dsx for Rosalina's loader, as the game's HbLoaderTarget:
 * the path from the SD card's root with its slash, then argv[0]) */
static void hb_target(const char *target)
{
    static char path[300];
    static char arg0[310];
    static u32 argv[0x400 / 4];
    Handle hbldr;
    Result rc;
    u32 *cmd;

    snprintf(path, sizeof(path), "%s", target);
    snprintf(arg0, sizeof(arg0), "sdmc:%s", target);
    rc = svcConnectToPort(&hbldr, "hb:ldr");
    if (R_FAILED(rc)) {
        say("hb:ldr: not there (%08lx)", (unsigned long)rc);
        return;
    }
    cmd = getThreadCommandBuffer();
    cmd[0] = IPC_MakeHeader(2, 0, 2); /* HBLDR_SetTarget */
    cmd[1] = IPC_Desc_StaticBuffer(strlen(path) + 1, 0);
    cmd[2] = (uintptr_t)path;
    rc = svcSendSyncRequest(hbldr);
    if (R_SUCCEEDED(rc)) {
        rc = (Result)cmd[1];
    }
    say("hb:ldr target %s: %08lx", path, (unsigned long)rc);
    memset(argv, 0, sizeof(argv));
    argv[0] = 1;
    memcpy(&argv[1], arg0, strlen(arg0) + 1);
    cmd = getThreadCommandBuffer();
    cmd[0] = IPC_MakeHeader(3, 0, 2); /* HBLDR_SetArgv */
    cmd[1] = IPC_Desc_StaticBuffer(sizeof(argv), 1);
    cmd[2] = (uintptr_t)argv;
    svcSendSyncRequest(hbldr);
    svcCloseHandle(hbldr);
}

/* --------------------------------------------------------------- main */

int main(void)
{
    struct sockaddr_in addr;
    int listener = -1;
    Result rc;

    gfxInitDefault();
    consoleInit(GFX_TOP, NULL);
    say("bw2-host: the test loop's console end");
    say("START closes it.\n");
    acInit();
    aptSetSleepAllowed(false);
    if (!wifi_up()) {
        say("No Wi-Fi.");
        goto wait_close;
    }
    s_soc = (u32 *)memalign(0x1000, SOC_BYTES);
    rc = s_soc != NULL ? socInit(s_soc, SOC_BYTES) : -1;
    if (R_FAILED(rc)) {
        say("socInit failed (%08lx)", (unsigned long)rc);
        goto wait_close;
    }
    s_soc_on = 1;
    listener = socket(AF_INET, SOCK_STREAM, 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PORT);
    addr.sin_addr.s_addr = INADDR_ANY;
    if (listener < 0 || bind(listener, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(listener, 2) != 0) {
        say("listen failed (errno %d)", errno);
        goto wait_close;
    }
    {
        struct in_addr me;

        me.s_addr = gethostid();
        say("http://%s:%d/\n", inet_ntoa(me), PORT);
    }
    while (!s_quit && aptMainLoop()) {
        struct pollfd p;

        hidScanInput();
        if (hidKeysDown() & KEY_START) {
            break;
        }
        p.fd = listener;
        p.events = POLLIN;
        p.revents = 0;
        if (poll(&p, 1, 0) > 0) {
            int c = accept(listener, NULL, NULL);

            if (c >= 0) {
                handle(c);
                close(c);
            }
        }
        gspWaitForVBlank();
    }
    close(listener);
    socExit();
    if (s_launch[0] != '\0') {
        hb_target(s_launch);
    } else if (s_title != 0) {
        /* (the jump done by libctru's exit, as the Homebrew Launcher's
         * title launch) */
        say("launching title %016llx", (unsigned long long)s_title);
        aptSetChainloader(s_title, s_title_media);
    } else if (s_reboot) {
        say("rebooting");
        svcKernelSetState(7);
    }
    aptSetSleepAllowed(true);
    acExit();
    gfxExit();
    return 0;

wait_close:
    say("Press START to close.");
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) {
            break;
        }
        gspWaitForVBlank();
    }
    if (listener >= 0) {
        close(listener);
    }
    if (s_soc_on) {
        socExit();
    }
    aptSetSleepAllowed(true);
    acExit();
    gfxExit();
    return 0;
}
