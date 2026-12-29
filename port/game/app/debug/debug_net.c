/*
 * The in-game HTTP console (debug_net.c): a tiny server on the 3DS itself,
 * so the PC can pull the log and captures and push scripts, recordings and
 * a new build, and restart the game, without the user (port/tools/
 * console.sh). Built only with PORT_NET=1 (and PORT_DEBUG=1); off by
 * default. Then off at run time with PORT_NET_SERVER=0 in env.txt.
 *
 * The server thread blocks in accept() the whole time it is idle, so it
 * costs the game nothing between requests; transfers only happen while the
 * game is stopped or idle. See debug_debug.h for the endpoints.
 */
#include <3ds.h>
#include <dirent.h>
#include <stdint.h>
#include <3ds/services/am.h>
#include <3ds/services/fs.h>
#include <3ds/services/ndm.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <nitro_port_gx3d.h>

#include "debug_debug.h"
#include "debug_internal.h"

#define MAX_REQUEST 4096
#define CHUNK 65536

static volatile int s_restart;
static volatile int s_quit;
static volatile int s_cmd_pending;
static volatile int s_on;
static Thread s_thread;
static int s_listen_fd = -1;
static volatile int s_client = -1;   /* (the request being answered, or -1) */
static volatile int s_soc_ok;
/* (the Wi-Fi's hold: given back at the shutdown. A program closed with
 * the system's network manager still in its exclusive state and locked
 * may be what froze the console at a restart, the next program never
 * starting, 2026-11-27) */
static int s_ndm_exclusive, s_ndm_locked;

int Net_RestartRequested(void)
{
    return s_restart;
}

/* (a restart the main loop doesn't take in 4 s, the game frozen and the
 * loop starved: the app run again from here, the process ended without the
 * tidy close) */
static void RestartWatchdog(void *arg)
{
    extern Handle Port_MainThreadHandle;

    (void)arg;
    svcSleepThread(4000000000LL);
    /* (first the tidy way: the main loop above the spinning game thread,
     * so it takes the restart and closes the program properly; the forced
     * end of the process brought the console down to the HOME Menu once) */
    NitroPort_Log("[debug] the restart wasn't taken in 4 s (the game frozen?): the main loop raised");
    Debug_FlushLog();
    if (Port_MainThreadHandle != 0) {
        svcSetThreadPriority(Port_MainThreadHandle, 0x19);
    }
    svcSleepThread(8000000000LL);
    NitroPort_Log("[debug] still not closed: relaunching from the network console");
    Debug_FlushLog();
    Port_RelaunchSelf();
    svcExitProcess();
}

void Net_RequestRestart(void)
{
    if (!s_restart) {
        s_restart = 1;
        threadCreate(RestartWatchdog, NULL, 8 * 1024, 0x2E, -2, true);
    }
}

void Net_NoteCmd(void)
{
    s_cmd_pending = 1;
}

int Net_TakeCmdPending(void)
{
    int pending = s_cmd_pending;

    s_cmd_pending = 0;
    return pending;
}

/* Whether the network console runs: then a new cmd.txt comes through it
 * (Net_NoteCmd), and the game needn't look at the SD card for one. */
/* (the last request's tick, and the last GET /log's: when a finished
 * playback closes the game, debug_main.c's Debug_PlayQuitDue) */
static volatile u64 s_last_req_tick, s_log_tick;
u64 Net_LastRequestTick(void)
{
    return s_last_req_tick;
}
u64 Net_LogFetchTick(void)
{
    return s_log_tick;
}

int Net_On(void)
{
#if PORT_NET
    return s_on;
#else
    return 0;
#endif
}

#if PORT_NET
static void install_update(int c);

/* ------------------------------------------------------------ the server */

static int respond(int c, const char *status, const char *body, size_t len, const char *type)
{
    char head[256];

    snprintf(head, sizeof(head),
             "HTTP/1.1 %s\r\nContent-Length: %u\r\nContent-Type: %s\r\nConnection: close\r\n\r\n", status,
             (unsigned)len, type);
    if (send(c, head, strlen(head), 0) < 0) {
        return -1;
    }
    /* (a large body goes in pieces: send() may take less than all) */
    while (len != 0) {
        ssize_t sent = send(c, body, len > CHUNK ? CHUNK : len, 0);

        if (sent <= 0) {
            return -1;
        }
        body += sent;
        len -= (size_t)sent;
    }
    return 0;
}

/* GET /scene.bin: the current 3D scene, everything the rasterizer draws
 * from, for offline analysis. Little-endian:
 *   u32 magic 'P3DS', u32 count, u32 shadow_count, u32 swap_param
 *   u32 screen_width, screen_height, u32 disp3dcnt, u32 stamp, u32 serial
 *   int32 projection[16], u8 regs3d[NITRO_GX3D_REGS_SIZE], u16 bg_ofs[8]
 *   then, per triangle: int32 clip[3][4], int32 x[3], y[3], u32 depth[3],
 *   float inv_w[3], s[3], t[3], u16 color[3], u32 polygon_attr,
 *   texture_param, palette_base, sort_key. */
static void serve_scene(int c)
{
    uint32_t serial = 0;
    const NitroGx3dScene *scene = NitroPort_Gx3dAcquireScene(&serial);
    uint8_t *buf;
    uint8_t *p;
    uint32_t i;

    if (scene == NULL) {
        respond(c, "404 Not Found", "no scene yet\n", 13, "text/plain");
        return;
    }
    {
        size_t triSize = 3 * (16 + 8 + 4 + 12 + 2) + 16;
        size_t need = 4 + 4 + 4 + 4 + 4 + 4 + 4 + 4 + 4 + 64 + NITRO_GX3D_REGS_SIZE + 16 +
                      (size_t)scene->count * triSize;

        buf = (uint8_t *)malloc(need);
        if (buf == NULL) {
            NitroPort_Gx3dReleaseScene(scene);
            respond(c, "500 Internal Error", "no memory\n", 11, "text/plain");
            return;
        }
        p = buf;
#define PUT32(v) do { *(uint32_t *)p = (uint32_t)(v); p += 4; } while (0)
        PUT32(0x50473344u);   /* 'P3DS' */
        PUT32(scene->count);
        PUT32(scene->shadow_count);
        PUT32(scene->swap_param);
        PUT32(scene->screen_width);
        PUT32(scene->screen_height);
        PUT32(scene->disp3dcnt);
        PUT32(scene->stamp);
        PUT32(scene->serial);
        memcpy(p, scene->projection, sizeof(scene->projection));
        p += sizeof(scene->projection);
        memcpy(p, scene->regs3d, NITRO_GX3D_REGS_SIZE);
        p += NITRO_GX3D_REGS_SIZE;
        memcpy(p, scene->bg_ofs, sizeof(scene->bg_ofs));
        p += sizeof(scene->bg_ofs);
        for (i = 0; i < scene->count; i++) {
            const NitroGx3dTriangle *t = &scene->triangles[i];
            int k;

            for (k = 0; k < 3; k++) {
                memcpy(p, t->v[k].clip, sizeof(t->v[k].clip));
                p += sizeof(t->v[k].clip);
                PUT32(t->v[k].x);
                PUT32(t->v[k].y);
                PUT32(t->v[k].depth);
                memcpy(p, &t->v[k].inv_w, 4);
                p += 4;
                memcpy(p, &t->v[k].s, 4);
                p += 4;
                memcpy(p, &t->v[k].t, 4);
                p += 4;
                *(uint16_t *)p = t->v[k].color;
                p += 2;
            }
            PUT32(t->polygon_attr);
            PUT32(t->texture_param);
            PUT32(t->palette_base);
            PUT32(t->sort_key);
        }
        respond(c, "200 OK", (const char *)buf, p - buf, "application/octet-stream");
        free(buf);
    }
    NitroPort_Gx3dReleaseScene(scene);
}


/* GET /vram.bin: the LCDC view of VRAM (texture and palette banks,
 * 0xA4000 bytes) and the VRAM control registers, for offline texture
 * analysis. */
static void serve_vram(int c)
{
    extern unsigned char NitroPort_LcdcVram[];
    extern unsigned char NitroPort_IoReg[];
    uint8_t *buf = (uint8_t *)malloc(0xA4000 + 0x20);

    if (buf == NULL) {
        respond(c, "500 Internal Error", "no memory\n", 11, "text/plain");
        return;
    }
    memcpy(buf, NitroPort_LcdcVram, 0xA4000);
    memcpy(buf + 0xA4000, NitroPort_IoReg + 0x240, 0x10);   /* VRAMCNT A-I */
    memcpy(buf + 0xA4000 + 0x10, NitroPort_IoReg + 0x60, 0x10);   /* DISP3DCNT, DISPCAPCNT */
    respond(c, "200 OK", (const char *)buf, 0xA4000 + 0x20, "application/octet-stream");
    free(buf);
}

/* Serves a file straight from the SD card. */
static void serve_file(int c, const char *path)
{
    FILE *file = fopen(path, "rb");
    char head[256];
    long size;

    if (file == NULL) {
        respond(c, "404 Not Found", "no such file\n", 13, "text/plain");
        return;
    }
    fseek(file, 0, SEEK_END);
    size = ftell(file);
    fseek(file, 0, SEEK_SET);
    snprintf(head, sizeof(head),
             "HTTP/1.1 200 OK\r\nContent-Length: %ld\r\nContent-Type: application/octet-stream\r\n"
             "Connection: close\r\n\r\n",
             size);
    if (send(c, head, strlen(head), 0) >= 0) {
        char *chunk = (char *)malloc(CHUNK);

        if (chunk != NULL) {
            size_t n;

            while ((n = fread(chunk, 1, CHUNK, file)) != 0) {
                if (send(c, chunk, n, 0) < 0) {
                    break;
                }
            }
            free(chunk);
        }
    }
    fclose(file);
}

/* Receives a PUT body (Content-Length bytes) into a file: into path.part,
 * put in its place only once whole (a transfer cut short leaves the old
 * file, the build the console can still start). */
static void receive_file(int c, const char *path, long length)
{
    char part[128];
    FILE *file;
    char *chunk;
    long left = length;

    snprintf(part, sizeof(part), "%s.part", path);
    file = fopen(part, "wb");

    if (file == NULL) {
        respond(c, "500 Internal Error", "cannot write the file\n", 22, "text/plain");
        return;
    }
    chunk = (char *)malloc(CHUNK);
    if (chunk == NULL) {
        fclose(file);
        respond(c, "500 Internal Error", "no memory\n", 11, "text/plain");
        return;
    }
    while (left > 0) {
        size_t want = left > CHUNK ? CHUNK : (size_t)left;
        ssize_t got = recv(c, chunk, want, 0);

        if (got <= 0) {
            break;
        }
        if (fwrite(chunk, 1, (size_t)got, file) != (size_t)got) {
            break;
        }
        left -= got;
    }
    free(chunk);
    fclose(file);
    if (left != 0) {
        remove(part);
        respond(c, "500 Internal Error", "transfer cut short\n", 19, "text/plain");
        return;
    }
    remove(path);
    if (rename(part, path) != 0) {
        respond(c, "500 Internal Error", "cannot rename the file\n", 23, "text/plain");
        return;
    }
    respond(c, "200 OK", "written\n", 8, "text/plain");
}

/* The newest Luma crash dump, for GET /crash.bin: the game can hand over
 * its own crash without the user switching to ftpd. */
static void newest_crash(char *out, size_t size)
{
    DIR *dir = opendir("/luma/dumps/arm11");
    struct dirent *entry;
    char newest[64] = "";

    out[0] = '\0';
    if (dir == NULL) {
        return;
    }
    while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, "crash_dump_", 11) == 0 && strcmp(entry->d_name, newest) > 0) {
            strncpy(newest, entry->d_name, sizeof(newest) - 1);
            newest[sizeof(newest) - 1] = '\0';
        }
    }
    closedir(dir);
    if (newest[0] != '\0') {
        snprintf(out, size, "/luma/dumps/arm11/%s", newest);
    }
}

/* The pictures the console serves: the periodic captures and the two the
 * snapshots wrote, and nothing else from the data folder. */
static int picture_name_ok(const char *name)
{
    if (strcmp(name, "snapshot-top.bmp") == 0 || strcmp(name, "snapshot-bottom.bmp") == 0 ||
        strcmp(name, "gx3d.png") == 0) {
        return 1;
    }
    /* (the "snapshot NAME" command's: snap-NAME-top/bottom.bmp, NAME of
     * letters, digits, '-' and '_' only) */
    if (strncmp(name, "snap-", 5) == 0) {
        size_t len = strlen(name), i;

        for (i = 5; i < len; i++) {
            char ch = name[i];

            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' ||
                  ch == '_' || ch == '.')) {
                return 0;
            }
        }
        return strstr(name, "..") == NULL &&
               ((len > 13 && strcmp(name + len - 8, "-top.bmp") == 0) ||
                (len > 16 && strcmp(name + len - 11, "-bottom.bmp") == 0));
    }
    if (strncmp(name, "frame", 5) != 0) {
        return 0;
    }
    if (name[5] < '0' || name[5] > '9' || name[6] < '0' || name[6] > '9') {
        return 0;
    }
    return strcmp(name + 7, "-top.bmp") == 0 || strcmp(name + 7, "-bottom.bmp") == 0;
}

/* The request line and its headers, then what the method and path ask for.
 * One request per connection, as the PC's tools use it. */
static void handle(int c)
{
    static char req[MAX_REQUEST];
    char *line = req;
    char *end;
    char *method;
    char *path;
    char *version;
    long length = 0;
    size_t got = 0;
    char status[200];

    while (got + 1 < sizeof(req)) {
        /* One byte at a time, so the loop stops exactly at the header
         * terminator: the bytes after it are a PUT's body, which
         * receive_file reads from the socket. Reading more would swallow
         * them and block waiting for bytes curl already sent. */
        ssize_t n = recv(c, req + got, 1, 0);

        if (n <= 0) {
            return;
        }
        got += (size_t)n;
        req[got] = '\0';
        if (strstr(req, "\r\n\r\n") != NULL) {
            break;
        }
    }
    if (strstr(req, "\r\n\r\n") == NULL) {
        respond(c, "400 Bad Request", "request too long\n", 17, "text/plain");
        return;
    }
    /* What arrived, bounded (req is null-terminated at got, but the game's
     * bugs can reach any memory: never scan past the limit). */
    NitroPort_Log("[debug] net request: %.80s", req);
    method = req;
    end = strstr(line, " ");
    if (end == NULL) {
        return;
    }
    *end = '\0';
    path = end + 1;
    end = strstr(path, " ");
    if (end == NULL) {
        return;
    }
    *end = '\0';
    version = end + 1;
    (void)version;

    /* The Content-Length of a PUT, from its headers. The request line's
     * spaces are NULs by now, so search from past the version, not from
     * req: strstr would stop at the first of those NULs and miss the
     * headers entirely. */
    line = strstr(version, "\r\n");
    if (line == NULL) {
        /* The earlier "\r\n\r\n" check makes this impossible for a sane
         * request; guard anyway (the game's bugs can reach any memory). */
        respond(c, "400 Bad Request", "bad request\n", 12, "text/plain");
        return;
    }
    line += 2;
    for (; *line != '\0' && *line != '\r';) {
        char *nl = strstr(line, "\r\n");
        char *colon;

        if (nl == NULL) {
            break;
        }
        *nl = '\0';
        colon = strchr(line, ':');
        if (colon != NULL && strncasecmp(line, "Content-Length", colon - line) == 0) {
            length = atol(colon + 2);
        }
        line = nl + 2;
    }

    NitroPort_Log("[debug] net %s %s", method, path);
    s_last_req_tick = svcGetSystemTick();

    if (strcmp(method, "GET") == 0) {
        if (strcmp(path, "/") == 0) {
            u32 at, of;
            int play = Pad_PlayState(&at, &of);

            snprintf(status, sizeof(status),
                     "Black and White 2 3DS, frame %lu\nrecording: %s\nplayback: %s %lu/%lu\nlog: GET /log\n"
                     "snapshot: GET /snapshot.bin\nrestart: GET /restart\n",
                     Debug_Frame(), Pad_Recording() ? "on" : "off",
                     play == 2 ? "done" : play == 1 ? "playing" : "off", (unsigned long)at, (unsigned long)of);
            respond(c, "200 OK", status, strlen(status), "text/plain");
        } else if (strncmp(path, "/sum/", 5) == 0 && path[5] != '\0' && strchr(path + 5, '/') == NULL &&
                   strstr(path, "..") == NULL && strlen(path) < 64) {
            /* (a file of the game's folder: its size and FNV-1a, for the
             * PC to check an upload, port/tools/scripted_run.sh) */
            char full[96];
            FILE *file;

            snprintf(full, sizeof(full), "%s/%s", DEBUG_DATA_DIR, path + 5);
            file = fopen(full, "rb");
            if (file == NULL) {
                respond(c, "404 Not Found", "no such file\n", 13, "text/plain");
            } else {
                unsigned char *buf = (unsigned char *)malloc(CHUNK);
                u32 h = 2166136261u;
                unsigned long size = 0;
                size_t got;

                while (buf != NULL && (got = fread(buf, 1, CHUNK, file)) > 0) {
                    size_t k;

                    for (k = 0; k < got; k++) {
                        h = (h ^ buf[k]) * 16777619u;
                    }
                    size += got;
                }
                fclose(file);
                free(buf);
                snprintf(status, sizeof(status), "%lu %08lx\n", size, (unsigned long)h);
                respond(c, "200 OK", status, strlen(status), "text/plain");
            }
        } else if (strcmp(path, "/log") == 0 || strcmp(path, "/log-keep") == 0) {
            /* (/log-keep: a look that doesn't count as the fetch that lets a
             * finished scripted walk close the game) */
            Debug_FlushLog();
            serve_file(c, DEBUG_LOG_PATH);
            if (path[4] == '\0') {
                s_log_tick = svcGetSystemTick();
            }
        } else if (strcmp(path, "/log.prev") == 0) {
            serve_file(c, DEBUG_LOG_PREV_PATH);
        } else if (strcmp(path, "/scene.bin") == 0) {
            serve_scene(c);
        } else if (strcmp(path, "/vram.bin") == 0) {
            serve_vram(c);
        } else if (strncmp(path, "/snapshot-gf", 12) == 0 && strlen(path) < 40 && strchr(path + 1, '/') == NULL &&
                   strstr(path, "..") == NULL) {
            /* (PORT_SNAP_GF's: snapshot-gf<game frame>.bin) */
            char file[96];

            snprintf(file, sizeof(file), DEBUG_DATA_DIR "%s", path);
            serve_file(c, file);
        } else if (strcmp(path, "/snapshot-fade.bin") == 0) {
            /* (PORT_SNAP_FADE's, as written mid-fade) */
            serve_file(c, DEBUG_DATA_DIR "/snapshot-fade.bin");
        } else if (strcmp(path, "/snapshot.bin") == 0) {
            if (Snap_Write(SNAPSHOT_PATH)) {
                serve_file(c, SNAPSHOT_PATH);
            } else {
                respond(c, "500 Internal Error", "snapshot failed\n", 16, "text/plain");
            }
        } else if (strcmp(path, "/input.bin") == 0) {
            if (Pad_WriteRecord(INPUT_REC_PATH)) {
                serve_file(c, INPUT_REC_PATH);
            } else {
                respond(c, "500 Internal Error", "no recording\n", 13, "text/plain");
            }
        } else if (strcmp(path, "/input-play.bin") == 0 || strcmp(path, "/cmd.txt") == 0 ||
                   strcmp(path, "/env.txt") == 0 || strcmp(path, "/settings.txt") == 0) {
            char full[96];

            snprintf(full, sizeof(full), "%s/%s", DEBUG_DATA_DIR, path + 1);
            serve_file(c, full);
        } else if (picture_name_ok(path + 1)) {
            char full[96];

            snprintf(full, sizeof(full), "%s/%s", DEBUG_DATA_DIR, path + 1);
            serve_file(c, full);
        } else if (strcmp(path, "/crash.bin") == 0) {
            char full[96];

            newest_crash(full, sizeof(full));
            if (full[0] != '\0') {
                serve_file(c, full);
            } else {
                respond(c, "404 Not Found", "no crash dump\n", 15, "text/plain");
            }
        } else if (strcmp(path, "/edgetex.raw") == 0) {
            /* (port_gx3d_pica.c's edge marking textures, PORT_EDGE_LINEAR=1) */
            extern int NitroPort_PicaEdgeTextures(const void *tex[6]);
            const void *tex[6];
            char head[160];
            int i;

            if (!NitroPort_PicaEdgeTextures(tex)) {
                respond(c, "503 Service Unavailable", "no edge textures\n", 17, "text/plain");
            } else {
                snprintf(head, sizeof(head),
                         "HTTP/1.1 200 OK\r\nContent-Length: %u\r\nContent-Type: application/octet-stream\r\n"
                         "Connection: close\r\n\r\n",
                         6u * 256u * 256u * 4u);
                /* (copied a piece at a time into the heap first: the
                 * textures are in VRAM, which the socket service can't map
                 * -- sent from there, it crashed the console, 2026-11-27) */
                char *piece = (char *)malloc(CHUNK);

                send(c, head, strlen(head), 0);
                for (i = 0; i < 6 && piece != NULL; i++) {
                    const char *p = (const char *)tex[i];
                    size_t left = 256u * 256u * 4u;

                    while (left != 0) {
                        size_t n = left > CHUNK ? CHUNK : left, off = 0;

                        memcpy(piece, p, n);
                        while (off < n) {
                            ssize_t sent = send(c, piece + off, n - off, 0);

                            if (sent <= 0) {
                                break;
                            }
                            off += (size_t)sent;
                        }
                        if (off < n) {
                            break;
                        }
                        p += n;
                        left -= n;
                    }
                }
                free(piece);
            }
        } else if (strcmp(path, "/black2.sav") == 0) {
            /* (the save, to copy it elsewhere: an emulator) */
            serve_file(c, DEBUG_DATA_DIR "/black2.sav");
        } else if (strcmp(path, "/gpushot.raw") == 0 || strcmp(path, "/gpushot-right.raw") == 0) {
            /* (the screens as the GPU drew them: port_gx3d_pica.c's
             * NitroPort_PicaShot; port/tools/gpushot.py turns them into
             * pictures) */
            extern int NitroPort_PicaShot(const u16 **top, const u16 **bottom, int timeoutMs);
            const u16 *top, *bottom;

            extern int NitroPort_PicaShotRight;
            int ok;

            NitroPort_PicaShotRight = strcmp(path, "/gpushot-right.raw") == 0;
            ok = NitroPort_PicaShot(&top, &bottom, 3000);
            NitroPort_PicaShotRight = 0;
            if (ok) {
                respond(c, "200 OK", (const char *)top, (240 * 400 + 240 * 320) * 2, "application/octet-stream");
            } else {
                respond(c, "503 Service Unavailable", "no present\n", 11, "text/plain");
            }
        } else if (strcmp(path, "/install") == 0) {
            install_update(c);
        } else if (strcmp(path, "/restart") == 0) {
            Net_RequestRestart();
            respond(c, "200 OK", "restarting\n", 11, "text/plain");
        } else {
            respond(c, "404 Not Found", "unknown path\n", 13, "text/plain");
        }
        return;
    }

    if (strcmp(method, "PUT") == 0) {
        if (strcmp(path, "/app.cia") == 0) {
            receive_file(c, DEBUG_CIA_PATH, length);
        } else if (strcmp(path, "/app.3dsx") == 0) {
            receive_file(c, DEBUG_APP_PATH, length);
        } else if (strcmp(path, "/cmd.txt") == 0) {
            char full[96];

            snprintf(full, sizeof(full), "%s/%s", DEBUG_DATA_DIR, path + 1);
            receive_file(c, full, length);
            Net_NoteCmd();
        } else if (strcmp(path, "/env.txt") == 0 || strcmp(path, "/settings.txt") == 0 ||
                   strcmp(path, "/wfc-ca.txt") == 0) {
            /* (settings.txt: the player's settings, read at the next start;
             * wfc-ca.txt: the local WFC server's keys, port/tools/wfc_local) */
            char full[96];

            snprintf(full, sizeof(full), "%s/%s", DEBUG_DATA_DIR, path + 1);
            receive_file(c, full, length);
        } else if (strcmp(path, "/black2.sav") == 0) {
            /* (a save for the next start: written beside the one in use,
             * which the running game may still write; main_3ds.c puts it in
             * place, keeping the old one as black2.sav.prev) */
            if (length != 512 * 1024) {
                respond(c, "400 Bad Request", "a save is 524288 bytes\n", 23, "text/plain");
            } else {
                receive_file(c, DEBUG_DATA_DIR "/black2.sav.next", length);
            }
        } else if (strcmp(path, "/input-play.bin") == 0) {
            receive_file(c, INPUT_PLAY_PATH, length);
            Pad_Play(INPUT_PLAY_PATH);
        } else {
            respond(c, "404 Not Found", "unknown path\n", 13, "text/plain");
        }
        return;
    }

    respond(c, "405 Method Not Allowed", "GET or PUT only\n", 16, "text/plain");
}

/* The soc service's shared context buffer (this libctru's socInit takes
 * one; 4 KB aligned, as the service maps it). */
static u32 s_soc_ctx[0x100000 / 4] __attribute__((aligned(0x1000)));

/* socket + bind + listen; -1 with errno set when they fail. */
static int open_listener(int port)
{
    struct sockaddr_in addr;

    s_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s_listen_fd < 0) {
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u16)port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(s_listen_fd, 2) < 0) {
        close(s_listen_fd);
        s_listen_fd = -1;
        return -1;
    }
    return 0;
}

/* The console's Wi-Fi, brought up the way the proven ftpd does it: an ACU
 * config for any access point, connected asynchronously, then the NDM lock
 * that keeps the link awake while the game runs. */
static int wifi_up(void)
{
    static Handle s_acEvent;
    static int s_connecting;
    u32 wifi = 0;
    Result rc;

    if (s_acEvent == 0) {
        acuConfig config;

        rc = ACU_CreateDefaultConfig(&config);
        NitroPort_Log("[debug] net acu CreateDefaultConfig %08lx", (unsigned long)rc);
        if (R_SUCCEEDED(rc)) {
            rc = ACU_SetNetworkArea(&config, 2);
            NitroPort_Log("[debug] net acu SetNetworkArea %08lx", (unsigned long)rc);
        }
        if (R_SUCCEEDED(rc)) {
            rc = ACU_SetAllowApType(&config, (u8)AC_AP_TYPE_ALL);
            NitroPort_Log("[debug] net acu SetAllowApType %08lx", (unsigned long)rc);
        }
        if (R_SUCCEEDED(rc)) {
            rc = ACU_SetRequestEulaVersion(&config);
            NitroPort_Log("[debug] net acu SetRequestEulaVersion %08lx", (unsigned long)rc);
        }
        if (R_SUCCEEDED(rc)) {
            rc = svcCreateEvent(&s_acEvent, RESET_STICKY);
            NitroPort_Log("[debug] net acu svcCreateEvent %08lx", (unsigned long)rc);
        }
        if (R_SUCCEEDED(rc)) {
            rc = ACU_ConnectAsync(&config, s_acEvent);
            NitroPort_Log("[debug] net acu ConnectAsync %08lx", (unsigned long)rc);
        }
        if (R_FAILED(rc)) {
            if (s_acEvent != 0) {
                svcCloseHandle(s_acEvent);
                s_acEvent = 0;
            }
            return 0;
        }
        s_connecting = 1;
    }
    if (s_connecting) {
        rc = svcWaitSynchronization(s_acEvent, 0);
        if (rc == MAKERESULT(RL_INFO, RS_STATUSCHANGED, RM_OS, RD_TIMEOUT)) {
            return 0; /* still connecting: try again next pass */
        }
        s_connecting = 0;
        svcCloseHandle(s_acEvent);
        s_acEvent = 0;
        if (R_FAILED(rc)) {
            NitroPort_Log("[debug] net acu connect wait %08lx", (unsigned long)rc);
            return 0;
        }
    }
    rc = ACU_GetWifiStatus(&wifi);
    if (R_FAILED(rc) || wifi == 0) {
        NitroPort_Log("[debug] net acu wifi %08lx status %lu", (unsigned long)rc, (unsigned long)wifi);
        return 0;
    }
    return 1;
}

static void server_thread(void *arg)
{
    int port = (int)(uintptr_t)arg;
    int attempts = 0;

    /* The soc stack runs on the console's Wi-Fi, which the app brings up
     * itself; socket() answers ENOENT until the link is up. Retry the whole
     * sequence every two seconds until it all holds. */
    while (!s_quit) {
        Result rc;

        if (!wifi_up()) {
            attempts++;
            if (attempts % 10 == 0) {
                NitroPort_Log("[debug] net console: still no network (attempt %d)", attempts);
            }
            svcSleepThread(2000000000LL);
            continue;
        }
        if (s_soc_ok == 0) {
            rc = socInit(s_soc_ctx, sizeof(s_soc_ctx));
            NitroPort_Log("[debug] net socInit %08lx", (unsigned long)rc);
            if (R_FAILED(rc)) {
                svcSleepThread(2000000000LL);
                continue;
            }
            s_soc_ok = 1;
            /* The NDM lock keeps the Wi-Fi awake while the game runs. */
            aptSetSleepAllowed(false);
            rc = NDMU_EnterExclusiveState(NDM_EXCLUSIVE_STATE_INFRASTRUCTURE);
            NitroPort_Log("[debug] net ndm exclusive %08lx", (unsigned long)rc);
            if (R_SUCCEEDED(rc)) {
                s_ndm_exclusive = 1;
                rc = NDMU_LockState();
                NitroPort_Log("[debug] net ndm lock %08lx", (unsigned long)rc);
                s_ndm_locked = R_SUCCEEDED(rc);
            }
        }
        if (open_listener(port) == 0) {
            NitroPort_Log("[debug] net console on port %d at %08lx (attempt %d)", port,
                          (unsigned long)gethostid(), attempts + 1);
            break;
        }
        attempts++;
        if (attempts % 10 == 0) {
            NitroPort_Log("[debug] net console: still no network (attempt %d, errno %d)", attempts, errno);
        }
        svcSleepThread(2000000000LL);
    }
    if (s_listen_fd < 0) {
        return;
    }

    while (!s_quit) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        fd_set fds;
        struct timeval wait;
        int c;

        FD_ZERO(&fds);
        FD_SET(s_listen_fd, &fds);
        /* (a look, not a wait: every socket call of the program goes
         * through one session with the 3DS's socket service, so a select
         * waiting here held the game's own network (port_wm.c's access
         * point, platform/net_3ds.c) for up to its timeout on every call) */
        wait.tv_sec = 0;
        wait.tv_usec = 0;
        if (select(s_listen_fd + 1, &fds, NULL, NULL, &wait) <= 0) {
            svcSleepThread(20000000LL);
            continue;
        }
        c = accept(s_listen_fd, (struct sockaddr *)&peer, &peer_len);
        if (c < 0) {
            continue;
        }
        s_client = c;
        handle(c);
        s_client = -1;
        close(c);
    }
    close(s_listen_fd);
    s_listen_fd = -1;
}

void Net_Start(int port)
{
    Result rc;

    if (s_on) {
        return;
    }
    rc = acInit();
    NitroPort_Log("[debug] net acInit %08lx", (unsigned long)rc);
    rc = ndmuInit();
    NitroPort_Log("[debug] net ndmuInit %08lx", (unsigned long)rc);
    s_on = 1;
    /* (just above the game's priority: a game thread spinning on its core
     * must not silence the console that shows where it spins; it waits on
     * the network almost always) */
    s_thread = threadCreate(server_thread, (void *)(uintptr_t)port, 32 * 1024, 0x2F, -2, false);
    if (s_thread == NULL) {
        NitroPort_Log("[debug] net server thread failed");
        s_on = 0;
        return;
    }
}

void Net_Shutdown(void)
{
    if (!s_on) {
        return;
    }
    s_quit = 1;
    /* (the server's thread closes its listener itself, within a second
     * of its select; a request it's still answering is cut short. The
     * sockets end only once the thread has: a GET /log of a long log
     * outlasted the 2 s wait, socExit pulled the sockets from under the
     * answer, and its close crashed, 2026-12-03) */
    if (s_client >= 0) {
        shutdown(s_client, SHUT_RDWR);
    }
    if (s_thread != NULL) {
        if (R_FAILED(threadJoin(s_thread, 5000000000ULL))) {
            NitroPort_Log("[debug] net console: its thread still busy, the sockets left open");
            s_on = 0;
            return;
        }
        threadFree(s_thread);
        s_thread = NULL;
    }
    socExit();
    if (s_ndm_locked) {
        NDMU_UnlockState();
        s_ndm_locked = 0;
    }
    if (s_ndm_exclusive) {
        NDMU_LeaveExclusiveState();
        s_ndm_exclusive = 0;
    }
    ndmuExit();
    acExit();
    aptSetSleepAllowed(true);
    NitroPort_Log("[debug] net console closed, the Wi-Fi given back");
    s_on = 0;
}

/* ------------------------------------------------------- self-update */

/* The debug CIA's title: PUT /app.cia uploads a new build, GET /install
 * installs it over this title and reboots (the path FBI takes, so it works
 * on a CFW console without the Homebrew Launcher). */
#define PORT_TITLE_ID 0x000400000B2D5100ull

/* The raw fallback: the AM won't overwrite the title this program runs as
 * (the write fails), so copy the CIA's content straight over the installed
 * .app on the SD, the way FBI's own file install ends up doing it. */
/* The FSUSER directory names are UTF-16LE: the hex IDs are ASCII, so the
 * odd bytes are zero and the C string would end after the first
 * character. */
static void name_ascii(char *out, const char *in, size_t outSize)
{
    size_t i, j = 0;
    int wide = in[0] != '\0' && in[1] == '\0';

    for (i = 0; j + 1 < outSize; i++) {
        char c = wide ? in[i * 2] : in[i];

        if (c == '\0') {
            break;
        }
        out[j++] = c;
    }
    out[j] = '\0';
}

static int install_raw(FILE *cia)
{
    u8 head[0x2020];
    u64 contentSize, offset;
    char app[128];
    DIR *d0, *d1;
    struct dirent *e0, *e1;
    FILE *out;
    char *chunk;
    int found = 0;

    if (fread(head, 1, sizeof(head), cia) != sizeof(head)) {
        NitroPort_Log("[debug] install: short CIA header");
        return -1;
    }
    contentSize = (u64)(head[24] | (head[25] << 8) | ((u32)head[26] << 16) | ((u32)head[27] << 24)) |
                  ((u64)(head[28] | (head[29] << 8) | ((u32)head[30] << 16) | ((u32)head[31] << 24)) << 32);
    /* The content is the NCCH: find its magic (the sizes in the header
     * don't count the TMD's signature block, so the offset is computed). */
    {
        char *scan = (char *)malloc(4u << 20);

        offset = 0;
        if (scan == NULL) {
            NitroPort_Log("[debug] install: no memory");
            return -1;
        }
        fseek(cia, 0, SEEK_SET);
        while (offset == 0) {
            size_t n = fread(scan, 1, 4u << 20, cia);

            if (n == 0) {
                break;
            }
            {
                size_t i;

                for (i = 0; i + 4 <= n; i++) {
                    if (scan[i] == 'N' && scan[i + 1] == 'C' && scan[i + 2] == 'C' && scan[i + 3] == 'H') {
                        offset = (u64)i;
                        break;
                    }
                }
            }
        }
        free(scan);
        if (offset == 0) {
            NitroPort_Log("[debug] install: no NCCH in the CIA");
            return -1;
        }
    }
    NitroPort_Log("[debug] install: raw content %llu at %llu", (unsigned long long)contentSize,
                  (unsigned long long)offset);
    d0 = opendir("sdmc:/Nintendo 3DS");
    if (d0 == NULL) {
        NitroPort_Log("[debug] install: no Nintendo 3DS dir");
        return -1;
    }
    {
        /* (diagnostic) the first entries' names, to see the encoding */
        int shown = 0;

        while (shown < 4 && (e0 = readdir(d0)) != NULL) {
            NitroPort_Log("[debug] install: d0 entry '%02x %02x %02x %02x %02x %02x %02x %02x'",
                          (unsigned char)e0->d_name[0], (unsigned char)e0->d_name[1],
                          (unsigned char)e0->d_name[2], (unsigned char)e0->d_name[3],
                          (unsigned char)e0->d_name[4], (unsigned char)e0->d_name[5],
                          (unsigned char)e0->d_name[6], (unsigned char)e0->d_name[7]);
            shown++;
        }
        rewinddir(d0);
    }
    while (!found && (e0 = readdir(d0)) != NULL) {
        char id0[64], d1path[96];

        name_ascii(id0, e0->d_name, sizeof(id0));
        if (id0[0] == '.') {
            continue;
        }
        snprintf(d1path, sizeof(d1path), "sdmc:/Nintendo 3DS/%s", id0);
        d1 = opendir(d1path);
        if (d1 == NULL) {
            NitroPort_Log("[debug] install: no %s", d1path);
            continue;
        }
        while (!found && (e1 = readdir(d1)) != NULL) {
            char id1[64];

            name_ascii(id1, e1->d_name, sizeof(id1));
            if (id1[0] == '.') {
                continue;
            }
            snprintf(app, sizeof(app),
                     "sdmc:/Nintendo 3DS/%s/%s/title/00040000/0b2d5100/content/00000000.app",
                     id0, id1);
            out = fopen(app, "r+b");
            if (out != NULL) {
                found = 1;
                break;
            }
        }
        closedir(d1);
    }
    closedir(d0);
    if (!found) {
        NitroPort_Log("[debug] install: the installed .app was not found");
        return -1;
    }
    chunk = (char *)malloc(CHUNK);
    if (chunk == NULL) {
        fclose(out);
        NitroPort_Log("[debug] install: no memory");
        return -1;
    }
    {
        u64 left = contentSize;

        fseek(cia, (long)offset, SEEK_SET);
        fseek(out, 0, SEEK_SET);
        while (left != 0) {
            size_t n = fread(chunk, 1, left > CHUNK ? CHUNK : (size_t)left, cia);

            if (n == 0) {
                break;
            }
            if (fwrite(chunk, 1, n, out) != n) {
                NitroPort_Log("[debug] install: raw write failed");
                break;
            }
            left -= n;
        }
        NitroPort_Log("[debug] install: raw wrote %llu of %llu", (unsigned long long)(contentSize - left),
                      (unsigned long long)contentSize);
        if (left != 0) {
            free(chunk);
            fclose(out);
            return -1;
        }
    }
    free(chunk);
    fclose(out);
    NitroPort_Log("[debug] install: raw .app written (%s)", app);
    return 0;
}

static void install_update(int c)
{
    FILE *file = fopen(DEBUG_CIA_PATH, "rb");
    Handle cia;
    u32 written;
    Result rc;
    char *chunk;

    if (file == NULL) {
        respond(c, "404 Not Found", "no update.cia (PUT /app.cia first)\n", 36, "text/plain");
        return;
    }
    rc = amInit();
    if (R_FAILED(rc)) {
        fclose(file);
        respond(c, "500 Internal Error", "amInit failed\n", 14, "text/plain");
        NitroPort_Log("[debug] install: amInit %08lx", (unsigned long)rc);
        return;
    }
    rc = AM_StartCiaInstallOverwrite(&cia, MEDIATYPE_SD);
    if (R_FAILED(rc)) {
        amExit();
        fclose(file);
        respond(c, "500 Internal Error", "AM_StartCiaInstallOverwrite failed\n", 34, "text/plain");
        NitroPort_Log("[debug] install: start %08lx", (unsigned long)rc);
        return;
    }
    chunk = (char *)malloc(CHUNK);
    if (chunk == NULL) {
        AM_CancelCIAInstall(cia);
        amExit();
        fclose(file);
        respond(c, "500 Internal Error", "no memory\n", 11, "text/plain");
        return;
    }
    while (R_SUCCEEDED(rc)) {
        size_t n = fread(chunk, 1, CHUNK, file);

        if (n == 0) {
            break;
        }
        rc = FSFILE_Write(cia, &written, 0, chunk, (u32)n, 0);
    }
    free(chunk);
    fclose(file);
    if (R_SUCCEEDED(rc)) {
        rc = AM_FinishCiaInstall(cia);
        NitroPort_Log("[debug] install: finish %08lx", (unsigned long)rc);
        if (R_SUCCEEDED(rc)) {
            u64 id = PORT_TITLE_ID;

            rc = AM_CommitImportTitles(MEDIATYPE_SD, 1, false, &id);
            NitroPort_Log("[debug] install: commit %08lx", (unsigned long)rc);
        }
    } else {
        AM_CancelCIAInstall(cia);
        NitroPort_Log("[debug] install: the AM write failed %08lx; trying the raw .app copy",
                      (unsigned long)rc);
        file = fopen(DEBUG_CIA_PATH, "rb");
        if (file != NULL) {
            if (install_raw(file) == 0) {
                rc = 0;
            }
            fclose(file);
        }
    }
    amExit();
    if (R_SUCCEEDED(rc)) {
        respond(c, "200 OK", "installing: rebooting\n", 22, "text/plain");
        remove(DEBUG_CIA_PATH);
        svcSleepThread(1000000000LL);
        /* Luma lets applications ask the kernel for a reboot. */
        rc = svcKernelSetState(7);
        NitroPort_Log("[debug] install: reboot %08lx", (unsigned long)rc);
        exit(0);
    } else {
        respond(c, "500 Internal Error", "install failed\n", 15, "text/plain");
    }
}

#else

/* (PORT_NET=0: no server) */
void Net_Start(int port)
{
    (void)port;
    NitroPort_Log("[debug] no net console in this build (PORT_NET=1 when building)");
}

void Net_Shutdown(void)
{
}

#endif

/* --------------------------------------------------------------- restart */

/* The relaunch's target set: the game itself, run again when it exits
 * (main_3ds.c's main loop then leaves through its safe exit). */
void Debug_RelaunchApp(void)
{
    NitroPort_Log("[debug] relaunching");
    Debug_FlushLog();
    Port_RelaunchSelf();
}

