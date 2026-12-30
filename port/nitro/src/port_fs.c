/*
 * Read-only NitroSDK ROM archive backed by portable libpak.
 *
 * In v1 the pack contains sparse NitroFS IDs, sizes and payloads, but no
 * filenames. The player's manifest.json is loaded as a small sidecar to
 * map paths to IDs. Neither ROM nor whole pack is ever loaded into RAM.
 *
 * The SDK command processor retains FSFile's own position/length fields;
 * FS_SeekFile and FS_GetLength thus keep their original SDK behaviour.
 * FS_LoadOverlayImage uses the same FS_OpenFileFast + FS_ReadFile path.
 */
#include <nitro_port_fs.h>
#include <nitro_port.h>
#include "port_platform.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MANIFEST_MAX_BYTES (2u * 1024u * 1024u)
#define PORT_CARD_READ_START_CYCLES 3351u   /* ~100 us */
#define PORT_CARD_CYCLES_PER_BYTE   16u     /* ~2 MB/s */
#define PATH_MAX_BYTES 1024u

typedef struct {
    char *path;
    u32 id;
    u32 size;
} RomPath;

static Pak *sPak;
/* (the pack's path: the kept stream's fill reads it with a handle of its
 * own, NitroPort_PakKeepFill) */
static char *sPakPath;
static FILE *sFillFile;
static RomPath *sPaths;
static size_t sPathCount;

static void free_paths(RomPath *paths, size_t count)
{
    size_t i;
    if (!paths) return;
    for (i = 0; i < count; ++i) free(paths[i].path);
    free(paths);
}

void NitroPort_ClosePak(void)
{
    if (sFillFile != NULL) {
        fclose(sFillFile);
        sFillFile = NULL;
    }
    pak_close(sPak);
    sPak = NULL;
    free_paths(sPaths, sPathCount);
    sPaths = NULL;
    sPathCount = 0;
}

BOOL NitroPort_IsPakOpen(void)
{
    return sPak != NULL ? TRUE : FALSE;
}

static const char *space(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    return p;
}

static int expect(const char **p, char ch)
{
    *p = space(*p);
    if (**p != ch) return 0;
    ++*p;
    return 1;
}

/* Parse only JSON strings representable as ASCII paths/keys, as generated
 * by the builder. Escaped ASCII and \u00XX escapes are handled as well. */
static int parse_string(const char **p, char **out)
{
    char *buf;
    size_t len = 0;
    const char *s;
    if (!expect(p, '"')) return 0;
    s = *p;
    buf = (char *)malloc(PATH_MAX_BYTES + 1);
    if (!buf) return 0;
    while (*s && *s != '"') {
        unsigned int c = (unsigned char)*s++;
        if (c == '\\') {
            if (!*s) goto invalid;
            c = (unsigned char)*s++;
            if (c == '"' || c == '\\' || c == '/') {
                /* literal escaped character */
            } else if (c == 'u') {
                int n;
                c = 0;
                for (n = 0; n < 4; ++n) {
                    unsigned int digit;
                    if (!*s) goto invalid;
                    digit = (unsigned char)*s++;
                    if (digit >= '0' && digit <= '9') digit -= '0';
                    else if (digit >= 'a' && digit <= 'f') digit = digit - 'a' + 10;
                    else if (digit >= 'A' && digit <= 'F') digit = digit - 'A' + 10;
                    else goto invalid;
                    c = (c << 4) | digit;
                }
            } else {
                goto invalid;
            }
        }
        if (c < 32 || c > 127 || len >= PATH_MAX_BYTES) goto invalid;
        buf[len++] = (char)c;
    }
    if (*s != '"') goto invalid;
    buf[len] = '\0';
    *p = s + 1;
    *out = buf;
    return 1;
invalid:
    free(buf);
    return 0;
}

static int parse_u32(const char **p, u32 *out)
{
    unsigned long long value = 0;
    const char *s = space(*p);
    if (*s < '0' || *s > '9') return 0;
    if (*s == '0' && s[1] >= '0' && s[1] <= '9') return 0;
    do {
        value = value * 10 + (unsigned int)(*s++ - '0');
        if (value > UINT32_MAX) return 0;
    } while (*s >= '0' && *s <= '9');
    *out = (u32)value;
    *p = s;
    return 1;
}

static int safe_path(const char *path)
{
    const char *p = path;
    if (!*p || *p == '/' || *p == '\\') return 0;
    while (*p) {
        const char *component = p;
        size_t len;
        while (*p && *p != '/') {
            if (*p == '\\' || *p == ':' || (unsigned char)*p < 32) return 0;
            ++p;
        }
        len = (size_t)(p - component);
        if (len == 0 || (len == 1 && component[0] == '.') ||
            (len == 2 && component[0] == '.' && component[1] == '.')) return 0;
        if (*p == '/') ++p;
        if (*p == '\0' && p[-1] == '/') return 0;
    }
    return 1;
}

static int parse_entry(const char **p, RomPath *out)
{
    unsigned int fields = 0;
    memset(out, 0, sizeof(*out));
    if (!expect(p, '{')) return 0;
    do {
        char *key = NULL;
        if (!parse_string(p, &key) || !expect(p, ':')) {
            free(key);
            return 0;
        }
        if (strcmp(key, "id") == 0 && !(fields & 1u)) {
            fields |= 1u;
            if (!parse_u32(p, &out->id)) { free(key); return 0; }
        } else if (strcmp(key, "path") == 0 && !(fields & 2u)) {
            fields |= 2u;
            if (!parse_string(p, &out->path)) { free(key); return 0; }
        } else if (strcmp(key, "size") == 0 && !(fields & 4u)) {
            fields |= 4u;
            if (!parse_u32(p, &out->size)) { free(key); return 0; }
        } else {
            free(key);
            return 0;
        }
        free(key);
        *p = space(*p);
        if (**p != ',') break;
        ++*p;
    } while (1);
    return fields == 7u && expect(p, '}') && safe_path(out->path);
}

static int equal_path(const char *candidate, const char *wanted)
{
    while (*wanted == '/' || *wanted == '\\') ++wanted;
    while (*candidate && *wanted) {
        unsigned int a = (unsigned char)*candidate++;
        unsigned int b = (unsigned char)*wanted++;
        if (b == '\\') b = '/';
        if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
        if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
        if (a != b) return 0;
    }
    return !*candidate && !*wanted;
}

static PakResult load_paths(const char *manifest_path, Pak *pak,
                            RomPath **out_paths, size_t *out_count)
{
    FILE *file;
    char *json = NULL;
    long length;
    const char *p;
    RomPath *paths = NULL;
    size_t count = 0, capacity = 0, i;
    PakResult result = PAK_ERR_FORMAT;

    *out_paths = NULL;
    *out_count = 0;
    file = fopen(manifest_path, "rb");
    if (!file) return PAK_ERR_IO;
    if (fseek(file, 0, SEEK_END) || (length = ftell(file)) < 0 ||
        (unsigned long)length > MANIFEST_MAX_BYTES ||
        fseek(file, 0, SEEK_SET)) goto done;
    json = (char *)malloc((size_t)length + 1u);
    if (!json) { result = PAK_ERR_MEMORY; goto done; }
    if (fread(json, 1, (size_t)length, file) != (size_t)length) {
        result = PAK_ERR_IO;
        goto done;
    }
    json[length] = '\0';

    /* The builder writes a top-level "files" array; look only for that
     * literal field and validate every object, not arbitrary text lines. */
    p = strstr(json, "\"files\"");
    if (!p) goto done;
    p += sizeof("\"files\"") - 1;
    if (!expect(&p, ':') || !expect(&p, '[')) goto done;
    p = space(p);
    while (*p != ']') {
        RomPath entry;
        RomPath *new_paths;
        u32 size;
        if (!parse_entry(&p, &entry)) {
            free(entry.path);
            goto done;
        }
        if (pak_find(pak, entry.id, &size) != PAK_OK || size != entry.size) {
            free(entry.path);
            goto done;
        }
        for (i = 0; i < count; ++i) {
            if (paths[i].id == entry.id || equal_path(paths[i].path, entry.path)) {
                free(entry.path);
                goto done;
            }
        }
        if (count == capacity) {
            size_t next = capacity ? capacity * 2u : 32u;
            if (next > MANIFEST_MAX_BYTES / sizeof(RomPath)) {
                free(entry.path);
                goto done;
            }
            new_paths = (RomPath *)realloc(paths, next * sizeof(*paths));
            if (!new_paths) {
                free(entry.path);
                result = PAK_ERR_MEMORY;
                goto done;
            }
            paths = new_paths;
            capacity = next;
        }
        paths[count++] = entry;
        p = space(p);
        if (*p == ']') break;
        if (!expect(&p, ',')) goto done;
    }
    if (!expect(&p, ']')) goto done;
    result = PAK_OK;
    *out_paths = paths;
    *out_count = count;
    paths = NULL;
    count = 0;
done:
    fclose(file);
    free(json);
    free_paths(paths, count);
    return result;
}

/* A file the game asked for isn't in the pack: with a pack made from the
 * game's own cartridge that shouldn't happen, so say which. Weak: a
 * program can stop there instead. */
__attribute__((weak)) void NitroPort_FileMissing(const char *path)
{
    NitroPort_Log("[nitro] the game asked for a file that isn't in the data pack: %s", path);
}

PakResult NitroPort_OpenPak(const char *pak_path, const char *manifest_path,
                            const char *expected_build_id)
{
    Pak *pak = NULL;
    RomPath *paths = NULL;
    size_t count = 0;
    PakResult result;
    if (!manifest_path) return PAK_ERR_ARGUMENT;
    /* Keep the old pack on failure, so a typo cannot break a working mount. */
    result = pak_open(pak_path, expected_build_id, &pak);
    if (result != PAK_OK) return result;
    result = load_paths(manifest_path, pak, &paths, &count);
    if (result != PAK_OK) {
        pak_close(pak);
        return result;
    }
    NitroPort_ClosePak();
    sPak = pak;
    free(sPakPath);
    sPakPath = strdup(pak_path);
    sPaths = paths;
    sPathCount = count;
    return PAK_OK;
}

/* The ROM's file name table walked into paths ("a/0/0/1"), as the pack
 * builder's parse_nitrofs (port/builder/extract_rom.py) names them. */
typedef struct {
    const unsigned char *fnt;
    u32 size, dirs;
    RomPath *paths;
    size_t count, capacity;
    unsigned char visited[4096];   /* (the directories walked: 0xF000 + index) */
} FntWalk;

static u32 fnt_u32(const unsigned char *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static int fnt_walk(FntWalk *w, u32 dir, const char *prefix, int depth)
{
    u32 idx = dir - 0xF000u, off, id;

    if (dir < 0xF000u || idx >= w->dirs || idx >= sizeof(w->visited) || w->visited[idx] || depth > 32) return 0;
    w->visited[idx] = 1;
    off = fnt_u32(w->fnt + idx * 8u);
    id = (u32)w->fnt[idx * 8u + 4] | ((u32)w->fnt[idx * 8u + 5] << 8);
    for (;;) {
        unsigned kind, len;
        char name[128], path[PATH_MAX_BYTES];

        if (off >= w->size) return 0;
        kind = w->fnt[off++];
        if (kind == 0) return 1;
        len = kind & 0x7Fu;
        if (len == 0 || off + len > w->size) return 0;
        memcpy(name, w->fnt + off, len);
        name[len] = '\0';
        off += len;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strpbrk(name, "/\\:") != NULL) return 0;
        if ((size_t)snprintf(path, sizeof(path), "%s%s%s", prefix, *prefix ? "/" : "", name) >= sizeof(path)) {
            return 0;
        }
        if (kind & 0x80u) {
            u32 child;

            if (off + 2u > w->size) return 0;
            child = (u32)w->fnt[off] | ((u32)w->fnt[off + 1] << 8);
            off += 2u;
            if (!fnt_walk(w, child, path, depth + 1)) return 0;
        } else {
            if (w->count == w->capacity) {
                size_t next = w->capacity ? w->capacity * 2u : 256u;
                RomPath *grown = (RomPath *)realloc(w->paths, next * sizeof(*grown));

                if (grown == NULL) return 0;
                w->paths = grown;
                w->capacity = next;
            }
            w->paths[w->count].path = strdup(path);
            if (w->paths[w->count].path == NULL) return 0;
            w->paths[w->count].id = id++;
            w->paths[w->count].size = 0;
            w->count++;
        }
    }
}

/* The cartridge's identity from the header of the player's ROM: the title,
 * game code, maker code, unit code (0x00-0x13) and the ROM version (0x1e),
 * which the online login sends. The rest of the header (its tables) stays
 * empty in the port. */
static unsigned char sRomIdentity[0x20];
static int sRomIdentityKnown;

int NitroPort_RomIdentity(unsigned char out[0x20])
{
    if (!sRomIdentityKnown) return 0;
    memcpy(out, sRomIdentity, sizeof(sRomIdentity));
    return 1;
}

PakResult NitroPort_OpenRom(const char *rom_path)
{
    Pak *pak = NULL;
    unsigned char header[0x200];
    unsigned char *fnt = NULL;
    FntWalk *walk = NULL;
    u32 fnt_off, fnt_size;
    size_t i;
    PakResult result;

    result = pak_open_nds(rom_path, &pak);
    if (result != PAK_OK) return result;
    result = pak_read_at(pak, 0, header, sizeof(header));
    if (result != PAK_OK) goto fail;
    memcpy(sRomIdentity, header, sizeof(sRomIdentity));
    sRomIdentityKnown = 1;
    fnt_off = fnt_u32(header + 0x40);
    fnt_size = fnt_u32(header + 0x44);
    result = PAK_ERR_FORMAT;
    if (fnt_size < 8u || fnt_off < sizeof(header)) goto fail;
    fnt = (unsigned char *)malloc(fnt_size);
    walk = (FntWalk *)calloc(1, sizeof(*walk));
    if (fnt == NULL || walk == NULL) {
        result = PAK_ERR_MEMORY;
        goto fail;
    }
    result = pak_read_at(pak, fnt_off, fnt, fnt_size);
    if (result != PAK_OK) goto fail;
    walk->fnt = fnt;
    walk->size = fnt_size;
    walk->dirs = (u32)fnt[6] | ((u32)fnt[7] << 8);
    result = PAK_ERR_FORMAT;
    if (walk->dirs == 0 || walk->dirs * 8u > fnt_size || !fnt_walk(walk, 0xF000u, "", 0)) goto fail;
    for (i = 0; i < walk->count; ++i) {
        if (pak_find(pak, walk->paths[i].id, &walk->paths[i].size) != PAK_OK) goto fail;
    }
    NitroPort_ClosePak();
    sPak = pak;
    free(sPakPath);
    sPakPath = strdup(rom_path);
    sPaths = walk->paths;
    sPathCount = walk->count;
    NitroPort_Log("[nitro] the game's files read from %s: %u files", rom_path, (unsigned)walk->count);
    free(walk);
    free(fnt);
    return PAK_OK;

fail:
    if (walk != NULL) free_paths(walk->paths, walk->count);
    free(walk);
    free(fnt);
    pak_close(pak);
    return result;
}

/* The port's own files in the pack (docs/PAK_FORMAT.md, "The port's own
 * files": the follower Pokémon's sprites), at IDs no NitroFS file has: the
 * size of one (0: not in the pack), and its bytes [offset, offset + size). */
uint32_t NitroPort_PakOwnFileSize(uint32_t id)
{
    uint32_t size = 0;

    if (sPak == NULL || pak_find(sPak, id, &size) != PAK_OK) {
        return 0;
    }
    return size;
}

BOOL NitroPort_PakOwnFileRead(uint32_t id, uint32_t offset, void *dest, uint32_t size)
{
    uint32_t total = NitroPort_PakOwnFileSize(id);

    if (total == 0 || offset > total || size > total - offset) {
        return FALSE;
    }
    {
        PakResult r;

        NitroPort_PakLock();
        r = pak_read(sPak, id, offset, dest, size);
        NitroPort_PakUnlock();
        return r == PAK_OK ? TRUE : FALSE;
    }
}

/* The pack read by more than one thread (the platform's read-ahead,
 * NitroPort_PakPrefetch): its lock. None by default. */
__attribute__((weak)) void NitroPort_PakLock(void) {}
/* (the platform's: a read of the game's, inside the kept stream (stream)
 * or not; the stream's fill backs off for the others only) */
__attribute__((weak)) void NitroPort_PakNoteRead(int stream) { (void)stream; }
/* (the platform's: the kept stream's own lock, held for a copy out of it or
 * while it's let go; the fill, which writes past what's loaded under the
 * pack's lock, doesn't take it, so a read from memory doesn't wait for the
 * fill's piece from the SD card) */
__attribute__((weak)) void NitroPort_KeepLock(void) {}
__attribute__((weak)) void NitroPort_KeepUnlock(void) {}
__attribute__((weak)) void NitroPort_PakUnlock(void) {}
/* (each game read: the file and where it ended, for a read-ahead) */
__attribute__((weak)) void NitroPort_PakReadDone(uint32_t id, uint32_t end, uint32_t fileSize)
{
    (void)id;
    (void)end;
    (void)fileSize;
}

/* A part of a file kept whole in memory (a music stream, from when it
 * starts: NitroPort_PakKeepFile), filled a piece at a time by the
 * platform's read-ahead thread (NitroPort_PakKeepFill); the game's reads
 * inside what's filled are copies. The game's thread sets it up and frees
 * it, under the pack's lock, as the filling does its pieces. */
static struct {
    uint32_t id, start, size;
    unsigned char *data;
    volatile uint32_t loaded;
    uint32_t generation;
} sKeep;

__attribute__((weak)) void NitroPort_PakKeepStart(void) {}
uint64_t NitroPort_HeapFree(void);   /* (the platform's: the heap's free bytes; below) */

/* The kept stream let go once nothing has read it for KEEP_LINGER_NS
 * (playing, its refills read it every few frames): the title's, 14 MB,
 * stayed for the whole game, its file never closed. sKeepLastUse: the
 * last read of it, or when it was set up. */
#define KEEP_LINGER_NS 3000000000ull
static void res_extend(void);
static uint64_t sKeepLastUse;
static void keep_linger(void)
{
    if (sKeep.data == NULL || sKeep.loaded < sKeep.size ||
        NitroPortPlatform_Nanoseconds() - sKeepLastUse < KEEP_LINGER_NS) return;
    NitroPort_PakLock();
    NitroPort_KeepLock();
    NitroPort_Log("[pak] the kept stream let go: %lu KB (not read for 3 s)", (unsigned long)(sKeep.size / 1024u));
    free(sKeep.data);
    sKeep.data = NULL;
    sKeep.loaded = 0;
    sKeep.size = 0;
    sKeep.id = 0xFFFFFFFFu;
    NitroPort_KeepUnlock();
    NitroPort_PakUnlock();
    res_extend();
}

void NitroPort_PakKeepFile(FSFile *file, uint32_t offset, uint32_t size)
{
    uint32_t id = file->body.file.fileId;
    unsigned char *data;

    if (sPak == NULL || size == 0 || size > 16u * 1024u * 1024u) {
        return;
    }
    sKeepLastUse = NitroPortPlatform_Nanoseconds();
    if (sKeep.data != NULL && sKeep.id == id && sKeep.start == offset && sKeep.size == size) {
        return;   /* (the same stream again: kept already) */
    }
    /* (the stream before let go first: two of them, 14 MB the title's,
     * needn't fit at once) */
    NitroPort_PakLock();
    NitroPort_KeepLock();
    free(sKeep.data);
    sKeep.data = NULL;
    sKeep.loaded = 0;
    NitroPort_KeepUnlock();
    NitroPort_PakUnlock();
    /* (kept only with 4 MB of the heap left after it: the title's 14 MB,
     * with the resident set and the read log in, left 2.9 MB of 57, and a
     * replay stopped at the title's end, 2026-12-03) */
    data = NitroPort_HeapFree() >= (uint64_t)size + 4ull * 1024u * 1024u ? (unsigned char *)malloc(size) : NULL;
    NitroPort_PakLock();
    NitroPort_KeepLock();
    sKeep.data = data;
    sKeep.id = id;
    sKeep.start = offset;
    sKeep.size = data != NULL ? size : 0;
    sKeep.loaded = 0;
    sKeep.generation++;
    NitroPort_KeepUnlock();
    NitroPort_PakUnlock();
    NitroPort_Log("[pak] keeping %lu KB of file %lu (a stream) in memory%s", (unsigned long)(size / 1024u),
                  (unsigned long)id, data != NULL ? "" : ": no memory for it");
    if (data != NULL) {
        NitroPort_PakKeepStart();
    }
}

/* One piece (64 KB) of the kept part; FALSE once it's all there. Read
 * with a handle of its own on the pack, under no lock, into a buffer, then
 * copied in under the kept stream's lock if the stream is still the same:
 * under the pack's lock, the stream's reads past what was filled (from
 * the pack's cache, mostly) waited for each piece from the SD card, ~20
 * ms; 1.2 s of waits in the second after the title's music started
 * (2026-12-03). */
BOOL NitroPort_PakKeepFill(void)
{
    static unsigned char piece[64 * 1024];
    uint32_t id, start, at, n, generation, size;
    uint64_t base;
    BOOL more = FALSE;

    NitroPort_KeepLock();
    if (sKeep.data == NULL || sKeep.loaded >= sKeep.size) {
        NitroPort_KeepUnlock();
        return FALSE;
    }
    id = sKeep.id;
    start = sKeep.start;
    at = sKeep.loaded;
    n = sKeep.size - at;
    generation = sKeep.generation;
    NitroPort_KeepUnlock();
    if (n > sizeof(piece)) {
        n = sizeof(piece);
    }
    if (sFillFile == NULL && sPakPath != NULL) {
        sFillFile = fopen(sPakPath, "rb");
        if (sFillFile != NULL) {
            setvbuf(sFillFile, NULL, _IONBF, 0);
        }
    }
    if (sFillFile == NULL || pak_locate(sPak, id, &base, &size) != PAK_OK ||
        fseek(sFillFile, (long)(base + start + at), SEEK_SET) != 0 || fread(piece, 1, n, sFillFile) != n) {
        /* (as before: through the pack, under its lock) */
        NitroPort_PakLock();
        NitroPort_KeepLock();
        if (sKeep.data != NULL && sKeep.generation == generation && sKeep.loaded == at &&
            pak_read(sPak, id, start + at, sKeep.data + at, n) == PAK_OK) {
            __atomic_store_n(&sKeep.loaded, at + n, __ATOMIC_RELEASE);
            more = sKeep.loaded < sKeep.size;
        }
        NitroPort_KeepUnlock();
        NitroPort_PakUnlock();
        return more;
    }
    NitroPort_KeepLock();
    if (sKeep.data != NULL && sKeep.generation == generation && sKeep.loaded == at) {
        memcpy(sKeep.data + at, piece, n);
        __atomic_store_n(&sKeep.loaded, at + n, __ATOMIC_RELEASE);
        more = sKeep.loaded < sKeep.size;
    } else {
        more = sKeep.data != NULL && sKeep.loaded < sKeep.size;   /* (another stream since: its turn) */
    }
    NitroPort_KeepUnlock();
    return more;
}

/* ------------------------------------------------------------ the resident set
 * Parts of the pack kept in memory for good, filled once after the start by
 * the platform's read-ahead thread (NitroPort_PakResidentFill, 64 KB at a
 * time, its lock let go between pieces): a map's first visit read 20-60
 * pieces from the SD card at 5-6 ms each, whatever their size (the replayed
 * map changes, 2026-11-29: 100-400 ms a change, a frame of 100-140 ms), most
 * of them small: the archives' tables, the sound data's sequences and banks.
 * In it: each big NARC's header (its file tables), the sound archive from
 * its start to the end of its sequences, sequence archives and banks (all
 * before its wave archives), and every file up to PORT_RESIDENT_KB (128)
 * whole (1024; those up to 128 KB first); at most PORT_RESIDENT_MB (28) in
 * all, and never less than 38 MB of the heap left free then. PORT_RESIDENT=0:
 * none. */
#define RES_MAX 512u
typedef struct {
    uint32_t id, start, size;
    unsigned char *data;
    volatile uint32_t loaded;
} Resident;
static Resident sRes[RES_MAX];   /* (sorted by id once planned) */
static uint32_t sResCount, sResFill, sResPlanned;
static uint64_t sResBytes;
uint32_t NitroPort_PakResidentHits;
__attribute__((weak)) void NitroPort_PakResidentStart(void) {}

static uint32_t rd32(const unsigned char *b)
{
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static uint32_t sResById[RES_MAX];   /* (the parts' indexes, by file ID: res_read's binary search) */
static int res_by_id(const void *a, const void *b)
{
    uint32_t x = sRes[*(const uint32_t *)a].id, y = sRes[*(const uint32_t *)b].id;
    return x < y ? -1 : x > y;
}

/* (the platform: the heap's free bytes, for the resident set to leave
 * RES_HEAP_LEFT of; unknown, as much as asked) */
__attribute__((weak)) uint64_t NitroPort_HeapFree(void) { return ~0ull; }
/* (planned at the first read, before the title's music stream (14 MB, kept
 * whole) and the pack's block cache (up to 16 MB) are taken: both, and
 * 8 MB more, left) */
#define RES_HEAP_LEFT (26ull * 1024u * 1024u)
/* (whole from the start: big archives the map changes read in many small
 * scattered pieces, 7 ms each from the SD card; they waited for the title's
 * stream to be let go, which the replayed map changes beat by seconds,
 * 100-200 ms of card reads at each of the first two, 2026-12-03. The
 * title's heap at its most, the stream in, was 40 of 57 MB: these 10 MB
 * more leave 7) */
static const char *const sResBig[] = { "a/0/4/8", "a/0/0/2" };
static int res_big(const char *path)
{
    uint32_t k;

    for (k = 0; k < sizeof(sResBig) / sizeof(sResBig[0]); k++) {
        if (strcmp(path, sResBig[k]) == 0) return 1;
    }
    return 0;
}
static BOOL res_add(uint32_t id, uint32_t start, uint32_t size, uint64_t budget, uint64_t left)
{
    unsigned char *data;
    uint32_t i;

    if (size == 0 || sResCount >= RES_MAX || sResBytes + size > budget) return FALSE;
    if (NitroPort_HeapFree() < (uint64_t)size + left) return FALSE;
    for (i = 0; i < sResCount; i++) if (sRes[i].id == id) return FALSE;
    data = (unsigned char *)malloc(size);
    if (data == NULL) return FALSE;
    sRes[sResCount].id = id;
    sRes[sResCount].start = start;
    sRes[sResCount].size = size;
    sRes[sResCount].data = data;
    sRes[sResCount].loaded = 0;
    sResCount++;
    sResBytes += size;
    return TRUE;
}

/* (the sound archive: the end of its sequences', sequence archives' and
 * banks' files, from its INFO and FAT blocks; 0 if it can't tell) */
static uint32_t sdat_front(uint32_t id, uint32_t total)
{
    unsigned char h[48], *info = NULL, *fat = NULL;
    uint32_t infoAt, infoLen, fatAt, fatLen, n, end = 0, t;
    PakResult r;

    if (pak_read(sPak, id, 0, h, sizeof(h)) != PAK_OK || memcmp(h, "SDAT", 4) != 0) return 0;
    infoAt = rd32(h + 24); infoLen = rd32(h + 28); fatAt = rd32(h + 32); fatLen = rd32(h + 36);
    if (infoLen < 64 || fatLen < 12 || infoAt + infoLen > total || fatAt + fatLen > total) return 0;
    info = (unsigned char *)malloc(infoLen);
    fat = (unsigned char *)malloc(fatLen);
    if (info == NULL || fat == NULL) goto done;
    r = pak_read(sPak, id, infoAt, info, infoLen);
    if (r != PAK_OK || pak_read(sPak, id, fatAt, fat, fatLen) != PAK_OK) goto done;
    n = rd32(fat + 8);
    if (12 + n * 16 > fatLen) goto done;
    /* (INFO's record tables 0 sequences, 1 sequence archives, 2 banks:
     * each a count and the records' offsets; a record starts with its
     * file's ID) */
    for (t = 0; t < 3; t++) {
        uint32_t tab = rd32(info + 8 + t * 4), c, k;
        if (tab + 4 > infoLen) continue;
        c = rd32(info + tab);
        for (k = 0; k < c && tab + 4 + k * 4 + 4 <= infoLen; k++) {
            uint32_t rec = rd32(info + tab + 4 + k * 4), file;
            if (rec == 0 || rec + 2 > infoLen) continue;
            file = (uint32_t)info[rec] | ((uint32_t)info[rec + 1] << 8);
            if (file < n) {
                uint32_t e = rd32(fat + 12 + file * 16) + rd32(fat + 16 + file * 16);
                if (e > end && e <= total) end = e;
            }
        }
    }
done:
    free(info);
    free(fat);
    return end;
}

/* ------------------------------------------------------------ the read log
 * The 8 KB pieces of the pack the game had to read from the SD card,
 * written to pak-warm.bin when the game closes (NitroPort_PakWarmSave), and
 * read into memory in the background at the next start, before the resident
 * set: what the resident set can't hold, scattered pieces of the big
 * archives and of the sound archive, 5-7 ms each from the card whatever
 * their size (the replayed map changes, 2026-12-03: 20-100 ms of them at
 * each, and 34 at the start, 210 ms). The pieces that cost the most for
 * their size kept, at most WARM_MAX (4.5 MB), and in memory only while the
 * heap keeps WARM_HEAP_LEFT free: the title's music stream (14 MB) comes
 * after, and the title's heap at its most was 52.9 of 57.4 MB. Pieces with
 * no memory are kept in the log all the same. PORT_WARM=0: none, nothing
 * written. */
#define WARM_BLOCK 8192u
#define WARM_MAX 576u   /* (4.5 MB) */
#define WARM_LONG_MAX 384u   /* (of them, at most, pieces of long reads: warm_note) */
#define WARM_LONG 0x80000000u
#define WARM_VALUE 0x7FFFFFFFu
#define WARM_NEW_MAX 1024u
#define WARM_HEAP_LEFT (20ull * 1024u * 1024u)
#define WARM_PATH "sdmc:/3ds/Black-And-White-2-3DS/pak-warm.bin"
typedef struct {
    uint32_t id, blk, len;
    uint32_t value;   /* (us a block it cost from the card) */
    uint32_t seq;     /* (its first use this run, in order; 0: not used) */
    unsigned char *data;
    volatile uint32_t ready;
} Warm;
typedef struct {
    uint32_t id, blk, value, seq;
} WarmKey;
static Warm sWarm[WARM_MAX];
static uint32_t sWarmById[WARM_MAX];   /* (sorted by file and block: warm_find) */
static uint32_t sWarmCount, sWarmFill, sWarmOn, sWarmTag, sWarmSeq, sWarmRuns;
static WarmKey sWarmNew[WARM_NEW_MAX];   /* (this run's misses outside the log) */
static uint32_t sWarmNewCount;
uint32_t NitroPort_PakWarmHits;
extern uint32_t NitroPort_PakRepeatHits;   /* (the repeats, below) */
static void miss_note(u32 id, u32 card, u64 nanos, u32 bytes);

static int warm_by_key(const void *a, const void *b)
{
    const Warm *x = &sWarm[*(const uint32_t *)a], *y = &sWarm[*(const uint32_t *)b];
    if (x->id != y->id) return x->id < y->id ? -1 : 1;
    return x->blk < y->blk ? -1 : x->blk > y->blk;
}

static int warm_find(uint32_t id, uint32_t blk)
{
    uint32_t lo = 0, hi = sWarmCount;

    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        const Warm *w = &sWarm[sWarmById[mid]];
        if (w->id < id || (w->id == id && w->blk < blk)) lo = mid + 1;
        else hi = mid;
    }
    if (lo < sWarmCount && sWarm[sWarmById[lo]].id == id && sWarm[sWarmById[lo]].blk == blk) {
        return (int)sWarmById[lo];
    }
    return -1;
}

/* (the pack the log is for: its files' count, first IDs and sizes) */
static uint32_t warm_tag(void)
{
    uint32_t t = (uint32_t)sPathCount * 2654435761u, i;

    for (i = 0; i < sPathCount && i < 64; i++) {
        uint32_t size = 0;
        if (pak_find(sPak, sPaths[i].id, &size) == PAK_OK) t = t * 31u + size + sPaths[i].id;
    }
    return t;
}

/* (res_plan, under the pack's lock) */
static void warm_load(void)
{
    const char *v = getenv("PORT_WARM");
    unsigned char h[16];
    uint32_t n, i, kb = 0;
    FILE *f;

    sWarmOn = sPak != NULL && (v == NULL || atoi(v) != 0);
    if (!sWarmOn) return;
    sWarmTag = warm_tag();
    f = fopen(WARM_PATH, "rb");
    if (f == NULL) {
        NitroPort_Log("[pak] read log: none yet");
        return;
    }
    if (fread(h, 1, sizeof(h), f) == sizeof(h) && memcmp(h, "PWRM", 4) == 0 && rd32(h + 4) == 2 &&
        rd32(h + 8) == sWarmTag) {
        n = rd32(h + 12);
        for (i = 0; i < n && sWarmCount < WARM_MAX; i++) {
            unsigned char e[12];
            uint32_t size = 0, len;
            Warm *w = &sWarm[sWarmCount];

            if (fread(e, 1, sizeof(e), f) != sizeof(e)) break;
            if (pak_find(sPak, rd32(e), &size) != PAK_OK || (uint64_t)rd32(e + 4) * WARM_BLOCK >= size) continue;
            len = size - rd32(e + 4) * WARM_BLOCK;
            if (len > WARM_BLOCK) len = WARM_BLOCK;
            w->id = rd32(e);
            w->blk = rd32(e + 4);
            w->value = rd32(e + 8);
            w->len = len;
            w->seq = 0;
            w->ready = 0;
            w->data = NitroPort_HeapFree() >= (uint64_t)len + WARM_HEAP_LEFT ? (unsigned char *)malloc(len) : NULL;
            if (w->data != NULL) kb += len;
            sWarmById[sWarmCount] = sWarmCount;
            sWarmCount++;
        }
        qsort(sWarmById, sWarmCount, sizeof(sWarmById[0]), warm_by_key);
        NitroPort_Log("[pak] read log: %lu pieces, %lu KB of them read into memory", (unsigned long)sWarmCount,
                      (unsigned long)(kb / 1024u));
        for (i = 0; i < sWarmCount;) {
            uint32_t id = sWarm[sWarmById[i]].id, c = 0, first = i;
            const char *path = "?";
            size_t p;

            while (i < sWarmCount && sWarm[sWarmById[i]].id == id) c++, i++;
            for (p = 0; p < sPathCount; p++) {
                if (sPaths[p].id == id) path = sPaths[p].path;
            }
            NitroPort_Log("[pak] read log:   %s: %lu pieces, from block %lu", path, (unsigned long)c,
                          (unsigned long)sWarm[sWarmById[first]].blk);
        }
    } else {
        NitroPort_Log("[pak] read log: another pack's or version's, started again");
    }
    fclose(f);
}

/* (under the pack's lock) Piece w and those next to it in the file, up to
 * 64 KB in one read: one at a time, 5-7 ms each from the card, the sound
 * archive's opening at the start beat the log's 192 pieces (2026-12-03). */
static void warm_fill_run(Warm *w)
{
    static unsigned char run[8 * WARM_BLOCK];
    uint32_t n, k, len, last;

    len = w->len;
    last = w->len;   /* (a short piece: the file's end) */
    for (n = 1; n < 8 && last == WARM_BLOCK; n++) {
        int i = warm_find(w->id, w->blk + n);
        if (i < 0 || sWarm[i].data == NULL || sWarm[i].ready) break;
        last = sWarm[i].len;
        len += last;
    }
    if (pak_read(sPak, w->id, w->blk * WARM_BLOCK, run, len) == PAK_OK) {
        for (k = 0; k < n; k++) {
            Warm *x = &sWarm[warm_find(w->id, w->blk + k)];
            memcpy(x->data, run + k * WARM_BLOCK, x->len);
            __atomic_store_n(&x->ready, 1u, __ATOMIC_RELEASE);
        }
    } else {
        free(w->data);
        w->data = NULL;
    }
    sWarmRuns++;
}

/* (the read-ahead thread, under the pack's lock) The next run; FALSE once
 * they're all there. */
static BOOL warm_fill(void)
{
    while (sWarmFill < sWarmCount && (sWarm[sWarmFill].data == NULL || sWarm[sWarmFill].ready)) sWarmFill++;
    if (sWarmFill >= sWarmCount) {
        static int told;
        if (sWarmCount && !told) {
            told = 1;
            NitroPort_Log("[pak] read log: its pieces in memory, in %lu reads", (unsigned long)sWarmRuns);
        }
        return FALSE;
    }
    warm_fill_run(&sWarm[sWarmFill++]);
    return TRUE;
}

/* (the game's thread, under the pack's lock) A read whose pieces are all
 * in memory: copied. */
static BOOL warm_read(uint32_t id, uint32_t position, void *dest, uint32_t length)
{
    uint32_t b, first, last, at;

    if (sWarmCount == 0 || length == 0) return FALSE;
    first = position / WARM_BLOCK;
    last = (position + length - 1) / WARM_BLOCK;
    for (b = first; b <= last; b++) {
        int i = warm_find(id, b);
        if (i < 0 || sWarm[i].data == NULL) return FALSE;
    }
    /* (pieces in the log not read yet: read now, with their run, the game
     * waiting for them either way; its next reads of the run are copies) */
    for (b = first; b <= last; b++) {
        int i = warm_find(id, b);
        if (!__atomic_load_n(&sWarm[i].ready, __ATOMIC_ACQUIRE)) {
            uint32_t card0, card1;
            uint64_t t0 = NitroPortPlatform_Nanoseconds(), bytes;

            pak_stats(sPak, &card0, &bytes);
            warm_fill_run(&sWarm[i]);
            pak_stats(sPak, &card1, &bytes);
            if (card1 != card0) miss_note(id, card1 - card0, NitroPortPlatform_Nanoseconds() - t0, length);
        }
        if (sWarm[i].data == NULL) return FALSE;
    }
    for (b = first, at = position; b <= last; b++) {
        Warm *w = &sWarm[warm_find(id, b)];
        uint32_t off = at - b * WARM_BLOCK, n = WARM_BLOCK - off;

        if (n > position + length - at) n = position + length - at;
        memcpy((unsigned char *)dest + (at - position), w->data + off, n);
        at += n;
        if (w->seq == 0) w->seq = ++sWarmSeq;
    }
    return TRUE;
}

/* (the game's thread, under the pack's lock) A read that went to the card:
 * its pieces noted, with what each cost. */
/* (a piece's value: the most us a block it cost, with WARM_LONG if any of
 * its reads was a long one) */
static uint32_t warm_merge(uint32_t a, uint32_t b)
{
    uint32_t lo = (a & WARM_VALUE) > (b & WARM_VALUE) ? a & WARM_VALUE : b & WARM_VALUE;
    return lo | ((a | b) & WARM_LONG);
}

static void warm_note(uint32_t id, uint32_t position, uint32_t length, uint64_t nanos)
{
    uint32_t b, first, last, value, k;

    if (!sWarmOn || length == 0) return;
    first = position / WARM_BLOCK;
    last = (position + length - 1) / WARM_BLOCK;
    value = (uint32_t)(nanos / 1000u / (last - first + 1));
    if (value == 0) value = 1;
    if (value > WARM_VALUE) value = WARM_VALUE;
    if (nanos >= 8000000u) {
        /* (a read of half a frame or more: frames missed unless all of it is
         * there; per block it ranked low, the title's 697 KB of a/1/5/8 in six
         * reads, 105 ms, never made the log against single 8 KB seeks: such
         * pieces have a pool of their own, WARM_LONG_MAX, 2026-12-04) */
        value |= WARM_LONG;
    }
    for (b = first; b <= last; b++) {
        int i = warm_find(id, b);

        if (i >= 0) {
            if (sWarm[i].seq == 0) sWarm[i].seq = ++sWarmSeq;
            sWarm[i].value = warm_merge(sWarm[i].value, value);
            continue;
        }
        for (k = 0; k < sWarmNewCount && !(sWarmNew[k].id == id && sWarmNew[k].blk == b); k++) {
        }
        if (k < sWarmNewCount) {
            sWarmNew[k].value = warm_merge(sWarmNew[k].value, value);
            continue;
        }
        if (sWarmNewCount == WARM_NEW_MAX) return;
        sWarmNew[k].id = id;
        sWarmNew[k].blk = b;
        sWarmNew[k].value = value;
        sWarmNew[k].seq = ++sWarmSeq;
        sWarmNewCount++;
    }
}

static int warm_by_value(const void *a, const void *b)
{
    const WarmKey *x = a, *y = b;
    uint32_t vx = x->value & WARM_VALUE, vy = y->value & WARM_VALUE;
    return vx > vy ? -1 : vx < vy;
}

static int warm_by_use(const void *a, const void *b)
{
    const WarmKey *x = a, *y = b;
    uint32_t sx = x->seq ? x->seq : UINT32_MAX, sy = y->seq ? y->seq : UINT32_MAX;
    if (sx != sy) return sx < sy ? -1 : 1;
    return warm_by_value(a, b);
}

/* (nitro_port_fs.h; the platform, when the game closes) The log written:
 * the pieces that cost the most for their size, this run's and the log's
 * (those not used this run at half their cost, so they fade), in the order
 * this run first needed them, the others after. */
void NitroPort_PakWarmSave(void)
{
    static WarmKey all[WARM_MAX + WARM_NEW_MAX];
    unsigned char h[16];
    uint32_t n = 0, i, fresh = 0, total;
    FILE *f;

    if (!sWarmOn) return;
    NitroPort_PakLock();
    for (i = 0; i < sWarmCount; i++) {
        WarmKey *k = &all[n];
        k->id = sWarm[i].id;
        k->blk = sWarm[i].blk;
        k->seq = sWarm[i].seq;
        k->value = sWarm[i].seq ? sWarm[i].value
                                : ((sWarm[i].value & WARM_VALUE) / 2u) | (sWarm[i].value & WARM_LONG);
        if ((k->value & WARM_VALUE) != 0) n++;
    }
    for (i = 0; i < sWarmNewCount; i++) all[n++] = sWarmNew[i];
    NitroPort_PakUnlock();
    qsort(all, n, sizeof(all[0]), warm_by_value);
    total = n;
    {
        /* (the long reads' pieces first, the best WARM_LONG_MAX, to the
         * front; then the rest by value) */
        uint32_t longs = 0, j;

        for (i = 0; i < n && longs < WARM_LONG_MAX; i++) {
            if (all[i].value & WARM_LONG) {
                WarmKey k = all[i];

                for (j = i; j > longs; j--) all[j] = all[j - 1];
                all[longs++] = k;
            }
        }
    }
    if (n > WARM_MAX) n = WARM_MAX;
    qsort(all, n, sizeof(all[0]), warm_by_use);
    f = fopen(WARM_PATH, "wb");
    if (f == NULL) {
        NitroPort_Log("[pak] read log: can't write it");
        return;
    }
    memcpy(h, "PWRM", 4);
    for (i = 0; i < 3; i++) {
        uint32_t x = i == 0 ? 2u : i == 1 ? sWarmTag : n;
        h[4 + i * 4] = (unsigned char)x;
        h[5 + i * 4] = (unsigned char)(x >> 8);
        h[6 + i * 4] = (unsigned char)(x >> 16);
        h[7 + i * 4] = (unsigned char)(x >> 24);
    }
    fwrite(h, 1, sizeof(h), f);
    for (i = 0; i < n; i++) {
        unsigned char e[12];
        uint32_t x[3] = { all[i].id, all[i].blk, all[i].value }, j;

        for (j = 0; j < 3; j++) {
            e[j * 4] = (unsigned char)x[j];
            e[j * 4 + 1] = (unsigned char)(x[j] >> 8);
            e[j * 4 + 2] = (unsigned char)(x[j] >> 16);
            e[j * 4 + 3] = (unsigned char)(x[j] >> 24);
        }
        fwrite(e, 1, sizeof(e), f);
        fresh += warm_find(all[i].id, all[i].blk) < 0;
    }
    fclose(f);
    NitroPort_Log("[pak] read log written: %lu pieces of %lu (%lu new; %lu KB were read from it this run; "
                  "%lu reads were repeats, copied)",
                  (unsigned long)n, (unsigned long)total, (unsigned long)fresh, (unsigned long)NitroPort_PakWarmHits,
                  (unsigned long)NitroPort_PakRepeatHits);
}

static void res_plan(void)
{
    const char *v = getenv("PORT_RESIDENT");
    uint32_t limit = 1024u * 1024u, i, pass;
    uint64_t budget = 28ull * 1024u * 1024u;   /* (2 MB less for the read log, 2026-12-03) */
    uint32_t narcs = 0, smalls = 0, sdat = 0;

    sResPlanned = 1;
    if (sPak == NULL || (v != NULL && atoi(v) == 0)) return;
    if ((v = getenv("PORT_RESIDENT_KB")) != NULL) limit = (uint32_t)atoi(v) * 1024u;
    if ((v = getenv("PORT_RESIDENT_MB")) != NULL) budget = (uint64_t)atoi(v) * 1024u * 1024u;
    NitroPort_PakLock();
    /* (first the big NARCs' tables and the sound archive's front, then the
     * small files: the fill goes in this order) */
    for (i = 0; i < sPathCount; i++) {
        uint32_t size = 0;
        unsigned char h[24];
        size_t len = strlen(sPaths[i].path);

        if (pak_find(sPak, sPaths[i].id, &size) != PAK_OK || size <= limit || res_big(sPaths[i].path)) continue;
        (void)pass;
        if (len > 5 && strcmp(sPaths[i].path + len - 5, ".sdat") == 0) {
            uint32_t end = sdat_front(sPaths[i].id, size);
            if (end) { res_add(sPaths[i].id, 0, end, budget, RES_HEAP_LEFT); sdat = end; }
            continue;
        }
        if (pak_read(sPak, sPaths[i].id, 0, h, sizeof(h)) == PAK_OK && memcmp(h, "NARC", 4) == 0 &&
            memcmp(h + 16, "BTAF", 4) == 0) {
            uint32_t fntAt = 16 + rd32(h + 20);
            unsigned char f[8];
            if (fntAt + 8 <= size && pak_read(sPak, sPaths[i].id, fntAt, f, sizeof(f)) == PAK_OK &&
                memcmp(f, "BTNF", 4) == 0) {
                uint32_t end = fntAt + rd32(f + 4) + 8;   /* (to the file images' header) */
                if (end <= size) { res_add(sPaths[i].id, 0, end, budget, RES_HEAP_LEFT); narcs++; }
            }
        }
    }
    for (i = 0; i < sPathCount; i++) {
        uint32_t size = 0;
        BOOL took;

        if (!res_big(sPaths[i].path) || pak_find(sPak, sPaths[i].id, &size) != PAK_OK) continue;
        took = res_add(sPaths[i].id, 0, size, budget, RES_HEAP_LEFT);
        smalls += took;
        NitroPort_Log("[pak] resident whole: %s, %lu KB%s", sPaths[i].path, (unsigned long)(size / 1024u),
                      took ? "" : ": no room");
    }
    /* (the mid-size files the replayed map changes read from the card most,
     * 2026-11-29, then the small files: up to 128 KB, then the rest up to
     * the limit) */
    {
        static const char *const hot[] = { "a/0/7/4", "a/0/2/3", "a/0/5/6", "a/0/6/8", "a/1/2/6", "a/0/6/0" };
        uint32_t h;
        for (h = 0; h < sizeof(hot) / sizeof(hot[0]); h++) {
            for (i = 0; i < sPathCount; i++) {
                uint32_t size = 0;
                if (strcmp(sPaths[i].path, hot[h]) != 0) continue;
                if (pak_find(sPak, sPaths[i].id, &size) == PAK_OK && size <= limit &&
                    res_add(sPaths[i].id, 0, size, budget, RES_HEAP_LEFT)) smalls++;
                break;
            }
        }
    }
    /* (the small files first: up to 128 KB, then the rest up to the limit) */
    for (pass = 0; pass < 2; pass++) {
        for (i = 0; i < sPathCount; i++) {
            uint32_t size = 0, cut = limit < 128u * 1024u ? limit : 128u * 1024u;
            if (pak_find(sPak, sPaths[i].id, &size) != PAK_OK || size > limit) continue;
            if ((pass == 0) != (size <= cut)) continue;
            if (res_add(sPaths[i].id, 0, size, budget, RES_HEAP_LEFT)) smalls++;
        }
    }
    NitroPort_PakUnlock();
    NitroPort_Log("[pak] resident set: %lu parts, %lu KB (%lu NARC tables, the sound archive's first %lu KB, "
                  "%lu files up to %lu KB), filled in the background", (unsigned long)sResCount,
                  (unsigned long)(sResBytes / 1024u), (unsigned long)narcs, (unsigned long)(sdat / 1024u),
                  (unsigned long)smalls, (unsigned long)(limit / 1024u));
    for (i = 0; i < sResCount; i++) sResById[i] = i;
    qsort(sResById, sResCount, sizeof(sResById[0]), res_by_id);
    NitroPort_PakLock();
    warm_load();
    NitroPort_PakUnlock();
    if (sResCount || sWarmCount) NitroPort_PakResidentStart();
}

/* (the title's stream let go: its memory for these, whole, with 10 MB of
 * the heap still left: mid-size archives the replayed map changes read
 * from the card, 2026-12-03; the field's heap was 36 of 57 MB) */
static void res_extend(void)
{
    static const char *const more[] = { "a/1/7/5", "a/2/2/0", "a/0/0/3", "a/1/7/4" };
    uint32_t h, i, added = 0, n0;
    uint64_t kb0 = sResBytes;

    if (!sResPlanned || sPak == NULL) return;
    {
        const char *v = getenv("PORT_RESIDENT");
        if (v != NULL && atoi(v) == 0) return;
    }
    NitroPort_PakLock();
    n0 = sResCount;
    for (h = 0; h < sizeof(more) / sizeof(more[0]); h++) {
        for (i = 0; i < sPathCount; i++) {
            uint32_t size = 0, k;
            if (strcmp(sPaths[i].path, more[h]) != 0) continue;
            if (pak_find(sPak, sPaths[i].id, &size) != PAK_OK) break;
            /* (its table resident already: replaced by the whole file) */
            for (k = 0; k < sResCount && sRes[k].id != sPaths[i].id; k++) {
            }
            if (k < sResCount && sRes[k].size >= size) break;
            if (NitroPort_HeapFree() < (uint64_t)size + 10ull * 1024u * 1024u) break;
            if (k < sResCount) {
                unsigned char *data = (unsigned char *)malloc(size);
                if (data == NULL) break;
                free(sRes[k].data);
                sResBytes += size - sRes[k].size;
                sRes[k].data = data;
                sRes[k].size = size;
                sRes[k].loaded = 0;
                if (sResFill > k) sResFill = k;
                added++;
            } else if (res_add(sPaths[i].id, 0, size, ~0ull, 10ull * 1024u * 1024u)) {
                added++;
            }
            break;
        }
    }
    for (i = 0; i < sResCount; i++) sResById[i] = i;
    qsort(sResById, sResCount, sizeof(sResById[0]), res_by_id);
    NitroPort_PakUnlock();
    if (added) {
        NitroPort_Log("[pak] resident set grown: %lu parts whole (%lu KB more, %lu KB in all; %lu parts were %lu)",
                      (unsigned long)added, (unsigned long)((sResBytes - kb0) / 1024u),
                      (unsigned long)(sResBytes / 1024u), (unsigned long)sResCount, (unsigned long)n0);
        NitroPort_PakResidentStart();
    }
}

/* One piece (64 KB) of the resident set, in the planned order; FALSE once
 * all of it is there. */
BOOL NitroPort_PakResidentFill(void)
{
    BOOL more = FALSE;

    NitroPort_PakLock();
    if (warm_fill()) {   /* (the read log's pieces first: what was needed) */
        NitroPort_PakUnlock();
        return TRUE;
    }
    while (sResFill < sResCount && sRes[sResFill].loaded >= sRes[sResFill].size) sResFill++;
    if (sResFill < sResCount) {
        Resident *r = &sRes[sResFill];
        uint32_t n = r->size - r->loaded;
        if (n > 64u * 1024u) n = 64u * 1024u;
        if (pak_read(sPak, r->id, r->start + r->loaded, r->data + r->loaded, n) == PAK_OK) {
            __atomic_store_n(&r->loaded, r->loaded + n, __ATOMIC_RELEASE);
        } else {
            r->size = r->loaded;   /* (a part that can't be read: as much as was) */
        }
        more = TRUE;
    } else if (sResCount) {
        static int logged;
        if (!logged) {
            logged = 1;
            NitroPort_Log("[pak] resident set filled: %lu KB", (unsigned long)(sResBytes / 1024u));
        }
    }
    NitroPort_PakUnlock();
    return more;
}

/* (the game's thread) A read inside a resident part that's filled: copied. */
static BOOL res_read(uint32_t id, uint32_t position, void *dest, uint32_t length)
{
    uint32_t lo = 0, hi = sResCount, loaded;
    const Resident *r = NULL;

    if (!sResCount) return FALSE;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (sRes[sResById[mid]].id < id) lo = mid + 1;
        else hi = mid;
    }
    if (lo < sResCount && sRes[sResById[lo]].id == id) r = &sRes[sResById[lo]];
    if (r == NULL) return FALSE;
    loaded = __atomic_load_n(&r->loaded, __ATOMIC_ACQUIRE);
    if (position < r->start || position - r->start > loaded || length > loaded - (position - r->start)) {
        static unsigned told;
        if (told < 20) {
            told++;
            NitroPort_Log("[pak] resident file %lu missed: read %lu+%lu, part %lu+%lu, %lu filled", (unsigned long)id,
                          (unsigned long)position, (unsigned long)length, (unsigned long)r->start,
                          (unsigned long)r->size, (unsigned long)loaded);
        }
        return FALSE;
    }
    memcpy(dest, r->data + (position - r->start), length);
    return TRUE;
}

/* ------------------------------------------------------------ the repeats
 * The last small reads that went to the SD card, kept as they were read:
 * the same read again is a copy. Each place's music, as the player walks
 * from a route into a town and back, read the same two 4.8 KB pieces of
 * the sound archive from the card every time, 20-30 ms each, frames of
 * 50-100 ms at each crossing (2026-12-30); the read log keeps them only
 * from the next start, and only with memory left for them. Reads up to
 * REP_LEN, REP_SLOTS of them, the oldest let go. PORT_REPEATS=0: none. */
#define REP_SLOTS 32u
#define REP_LEN (16u * 1024u)
static struct {
    uint32_t id, position, length, used;
    unsigned char *data;
} sRep[REP_SLOTS];
static uint32_t sRepClock;
uint32_t NitroPort_PakRepeatHits;

static int rep_on(void)
{
    static int on = -1;

    if (on < 0) {
        const char *v = getenv("PORT_REPEATS");
        on = v == NULL || atoi(v) != 0;
    }
    return on;
}

/* (the game's thread, under the pack's lock) */
static BOOL rep_read(uint32_t id, uint32_t position, void *dest, uint32_t length)
{
    uint32_t i;

    if (length == 0 || length > REP_LEN || !rep_on()) return FALSE;
    for (i = 0; i < REP_SLOTS; i++) {
        if (sRep[i].data != NULL && sRep[i].id == id && sRep[i].position == position && sRep[i].length == length) {
            memcpy(dest, sRep[i].data, length);
            sRep[i].used = ++sRepClock;
            NitroPort_PakRepeatHits++;
            return TRUE;
        }
    }
    return FALSE;
}

/* (the game's thread, under the pack's lock) A read that went to the card,
 * kept in the least recently used slot. */
static void rep_put(uint32_t id, uint32_t position, const void *src, uint32_t length)
{
    uint32_t i, best = 0;

    if (length == 0 || length > REP_LEN || !rep_on()) return;
    for (i = 0; i < REP_SLOTS; i++) {
        if (sRep[i].data == NULL) {
            best = i;   /* (an empty one) */
            break;
        }
        if (sRep[i].used < sRep[best].used) best = i;
    }
    if (sRep[best].data == NULL || sRep[best].length < length) {
        unsigned char *d = (unsigned char *)realloc(sRep[best].data, length);
        if (d == NULL) return;
        sRep[best].data = d;
    }
    memcpy(sRep[best].data, src, length);
    sRep[best].id = id;
    sRep[best].position = position;
    sRep[best].length = length;
    sRep[best].used = ++sRepClock;
}

/* (the game's thread) A read inside what's kept and filled: copied. */
static BOOL keep_read(uint32_t id, uint32_t position, void *dest, uint32_t length)
{
    uint32_t loaded = __atomic_load_n(&sKeep.loaded, __ATOMIC_ACQUIRE);

    if (sKeep.data == NULL || id != sKeep.id || position < sKeep.start ||
        position - sKeep.start > loaded || length > loaded - (position - sKeep.start)) {
        return FALSE;
    }
    memcpy(dest, sKeep.data + (position - sKeep.start), length);
    sKeepLastUse = NitroPortPlatform_Nanoseconds();
    return TRUE;
}

void NitroPort_PakPrefetch(uint32_t id, uint32_t offset, uint32_t size)
{
    static unsigned char buf[32 * 1024];
    uint32_t total;

    if (sPak == NULL || pak_find(sPak, id, &total) != PAK_OK || offset >= total) {
        return;
    }
    if (size > total - offset) {
        size = total - offset;
    }
    if (size > sizeof(buf)) {
        size = (uint32_t)sizeof(buf);
    }
    NitroPort_PakLock();
    (void)pak_read(sPak, id, offset, buf, size);
    NitroPort_PakUnlock();
}

void NitroPort_PakDiskStats(uint32_t *reads, uint64_t *bytes)
{
    pak_stats(sPak, reads, bytes);
}

void NitroPort_PakCacheBlocks(uint32_t blocks)
{
    pak_set_cache_blocks(sPak, blocks);
}

/* The field's small files, read at every turn. Black 2 and White 2 keep their
 * field data in a different set of archives from Platinum's, so the list is
 * filled in when the field first runs (see docs/3ds-port-plan.md). */
static const char *const sFieldWarm[] = {
    NULL,
};

uint32_t NitroPort_PakWarmField(void)
{
    static unsigned char buf[64 * 1024];
    uint64_t total = 0;
    size_t i, j;

    if (!sPak) return 0;
    for (i = 0; i < sizeof(sFieldWarm) / sizeof(sFieldWarm[0]); ++i) {
        if (sFieldWarm[i] == NULL) continue;
        for (j = 0; j < sPathCount; ++j) {
            uint32_t size, at;
            if (strcmp(sPaths[j].path, sFieldWarm[i]) != 0) continue;
            if (pak_find(sPak, sPaths[j].id, &size) != PAK_OK) break;
            /* (in pieces: each kept as it's read) */
            for (at = 0; at < size; at += (uint32_t)sizeof(buf)) {
                uint32_t n = size - at < sizeof(buf) ? size - at : (uint32_t)sizeof(buf);
                PakResult r;

                NitroPort_PakLock();
                r = pak_read(sPak, sPaths[j].id, at, buf, n);
                NitroPort_PakUnlock();
                if (r != PAK_OK) break;
            }
            total += size;
            break;
        }
    }
    return (uint32_t)(total / 1024u);
}

/* (NitroPort_FsReadStats; the game's thread only) */
static uint32_t sStatReads;
uint32_t NitroPort_PakKeepHits;   /* (reads served from the kept stream, for the [pak] line) */
static uint64_t sStatBytes, sStatNanos;

void NitroPort_FsReadStats(uint32_t *reads, uint64_t *bytes, uint64_t *micros)
{
    if (reads) *reads = sStatReads;
    if (bytes) *bytes = sStatBytes;
    if (micros) *micros = sStatNanos / 1000u;
}

static int sLogReads;

/* (the [pakmiss] line: the files whose reads went to the SD card in the
 * last second, by time: what a map's first load waits for, 2026-11-29) */
#define MISS_SLOTS 128
static struct { u32 id, reads, card; u64 nanos, bytes; } sMiss[MISS_SLOTS];
static u32 sMissCount;
static void miss_note(u32 id, u32 card, u64 nanos, u32 bytes)
{
    u32 i;
    for (i = 0; i < sMissCount && sMiss[i].id != id; i++) {
    }
    if (i == sMissCount) {
        if (sMissCount == MISS_SLOTS) return;
        sMissCount++;
        memset(&sMiss[i], 0, sizeof(sMiss[i]));
        sMiss[i].id = id;
    }
    sMiss[i].reads++;
    sMiss[i].card += card;
    sMiss[i].nanos += nanos;
    sMiss[i].bytes += bytes;
}
void NitroPort_PakMissLog(void)
{
    keep_linger();   /* (once a second: the field reads no files for minutes) */
    u32 k, i;
    u64 all = 0;
    for (i = 0; i < sMissCount; i++) all += sMiss[i].nanos;
    if (all < 20000000u) {   /* (under 20 ms of the card in the second: nothing) */
        sMissCount = 0;
        return;
    }
    NitroPort_Log("[pakmiss] %lu files read from the card for %lu us", (unsigned long)sMissCount,
                  (unsigned long)(all / 1000u));
    for (k = 0; k < 10 && sMissCount; k++) {
        u32 best = 0;
        size_t j;
        const char *path = "?";
        uint32_t size = 0;
        for (i = 1; i < sMissCount; i++) if (sMiss[i].nanos > sMiss[best].nanos) best = i;
        for (j = 0; j < sPathCount; j++) if (sPaths[j].id == sMiss[best].id) { path = sPaths[j].path; break; }
        (void)pak_find(sPak, sMiss[best].id, &size);
        NitroPort_Log("[pakmiss]   %s (id %lu, %lu bytes): %lu reads, %lu to the card, %lu KB, %lu us", path,
                      (unsigned long)sMiss[best].id, (unsigned long)size, (unsigned long)sMiss[best].reads,
                      (unsigned long)sMiss[best].card, (unsigned long)(sMiss[best].bytes / 1024u),
                      (unsigned long)(sMiss[best].nanos / 1000u));
        sMiss[best] = sMiss[--sMissCount];
    }
    sMissCount = 0;
}

FSResult NitroPort_PakArchiveProc(FSFile *file, FSCommandType command)
{
    size_t i;
    u32 size;
    if (command == FS_COMMAND_ACTIVATE || command == FS_COMMAND_IDLE ||
        command == FS_COMMAND_SUSPEND || command == FS_COMMAND_RESUME)
        return FS_RESULT_SUCCESS;
    if (!sPak || !file) return FS_RESULT_FAILURE;
    switch (command) {
    case FS_COMMAND_FINDPATH:
        /* Only files: the pack has no directory tree to enumerate (the game
         * opens what it needs by path). A directory lookup fails here rather
         * than falling through to the SDK's ROM-FAT code, which would read
         * the empty tables' offsets and abort (FS_SetCurrentDirectory("rom:")
         * asks for the root this way). */
        if (file->arg.findPath.isDirectory ||
            !file->arg.findPath.path || !file->arg.findPath.result) {
            NitroPort_Log("[pak] findpath '%s' dir=%d result=%p -> FAIL", 
                          file->arg.findPath.path ? file->arg.findPath.path : "(null)",
                          (int)file->arg.findPath.isDirectory, file->arg.findPath.result);
            return FS_RESULT_FAILURE;
        }
        for (i = 0; i < sPathCount; ++i) {
            if (equal_path(sPaths[i].path, file->arg.findPath.path)) {
                file->arg.findPath.result->file.arc = file->arc;
                file->arg.findPath.result->file.file_id = sPaths[i].id;
                NitroPort_Log("[pak] findpath '%s' -> id %lu", file->arg.findPath.path, (unsigned long)sPaths[i].id);
                return FS_RESULT_SUCCESS;
            }
        }
        NitroPort_Log("[pak] findpath '%s' -> MISSING", file->arg.findPath.path);
        NitroPort_FileMissing(file->arg.findPath.path);
        return FS_RESULT_FAILURE;
    case FS_COMMAND_OPENFILEFAST:
        if (pak_find(sPak, file->arg.openFileFast.file_id, &size) != PAK_OK) {
            NitroPort_Log("[pak] openfast id %lu failed", (unsigned long)file->arg.openFileFast.file_id);
            return FS_RESULT_FAILURE;
        }
        NitroPort_Log("[pak] openfast id %lu size %lu", (unsigned long)file->arg.openFileFast.file_id, (unsigned long)size);
        /* The archive hook runs before the SDK makes prop point at body
         * (FSi_ROMFAT_OpenFileFast does that when the command succeeds), so
         * the file's range is filled in where the SDK reads it. */
        file->body.file.fileId = file->arg.openFileFast.file_id;
        file->body.file.top = 0;
        file->body.file.position = 0;
        file->body.file.bottom = (s32)size;
        return FS_RESULT_SUCCESS;
    case FS_COMMAND_READFILE: {
        u32 position = (u32)file->body.file.position;
        u32 length = file->arg.readFile.length;
        u64 start = NitroPortPlatform_Nanoseconds();
        PakResult read;
        int kept;

        if (!sResPlanned) {
            res_plan();
        }
        NitroPort_PakNoteRead(sKeep.data != NULL && file->body.file.fileId == sKeep.id && position >= sKeep.start &&
                              position - sKeep.start < sKeep.size);
        /* (under the kept stream's lock: another thread may let it go,
         * keep_linger; under the pack's: another may grow the resident set) */
        NitroPort_KeepLock();
        kept = keep_read(file->body.file.fileId, position, file->arg.readFile.buffer, length) ? 1 : 0;
        NitroPort_KeepUnlock();
        if (!kept) {
            NitroPort_PakLock();
            kept = res_read(file->body.file.fileId, position, file->arg.readFile.buffer, length) ? 2 : 0;
            if (!kept && warm_read(file->body.file.fileId, position, file->arg.readFile.buffer, length)) {
                kept = 3;
                NitroPort_PakWarmHits += (length + 1023u) / 1024u;
            }
            if (!kept && rep_read(file->body.file.fileId, position, file->arg.readFile.buffer, length)) {
                kept = 4;
            }
            NitroPort_PakUnlock();
        }
        if (kept == 1) {
            NitroPort_PakKeepHits++;
            read = PAK_OK;
        } else if (kept >= 2) {
            NitroPort_PakResidentHits++;
            read = PAK_OK;
        } else {
            uint32_t card0, card1;
            uint64_t t0, b;

            NitroPort_PakLock();
            pak_stats(sPak, &card0, &b);
            t0 = NitroPortPlatform_Nanoseconds();
            read = pak_read(sPak, file->body.file.fileId, position, file->arg.readFile.buffer, length);
            pak_stats(sPak, &card1, &b);
            if (card1 != card0) {
                miss_note(file->body.file.fileId, card1 - card0, NitroPortPlatform_Nanoseconds() - t0, length);
                warm_note(file->body.file.fileId, position, length, NitroPortPlatform_Nanoseconds() - t0);
                if (read == PAK_OK) {
                    rep_put(file->body.file.fileId, position, file->arg.readFile.buffer, length);
                }
                {
                    /* (PORT_PAK_MISSLOG=1, a diagnosis: each read that went
                     * to the card, the [cardread] lines) */
                    static int on = -1;

                    if (on < 0) {
                        const char *v = getenv("PORT_PAK_MISSLOG");
                        on = v != NULL && v[0] == '1';
                    }
                    if (on) {
                        NitroPort_Log("[cardread] id %lu pos %lu len %lu: %lu card reads, %lu us",
                                      (unsigned long)file->body.file.fileId, (unsigned long)position,
                                      (unsigned long)length, (unsigned long)(card1 - card0),
                                      (unsigned long)((NitroPortPlatform_Nanoseconds() - t0) / 1000u));
                    }
                }
            }
            NitroPort_PakUnlock();
        }
        /* (a read-ahead after a read from the card only: one from memory
         * would read the card ahead of what's already there) */
        if (read == PAK_OK && kept == 0) {
            NitroPort_PakReadDone(file->body.file.fileId, position + length,
                                  (uint32_t)(file->body.file.bottom - file->body.file.top));
        }
        if (sLogReads < 12) {
            sLogReads++;
            NitroPort_Log("[pak] read id %lu pos %lu len %lu -> %d", (unsigned long)file->body.file.fileId,
                          (unsigned long)position, (unsigned long)length, (int)read);
        }
        sStatNanos += NitroPortPlatform_Nanoseconds() - start;
        sStatReads++;
        sStatBytes += length;
        if (read != PAK_OK)
            return FS_RESULT_FAILURE;
        file->body.file.position = (s32)(position + length);
        /* The DS card takes its time: about 2 MB/s (16 bus cycles a byte)
         * after ~100 us to start a read. An estimate; what matters is that
         * a load of hundreds of KB spans several frames, as on the DS. */
        NitroPort_SpendDsTime(PORT_CARD_READ_START_CYCLES +
                              (u64)length * PORT_CARD_CYCLES_PER_BYTE);
        return FS_RESULT_SUCCESS;
    }
    case FS_COMMAND_WRITEFILE:
        return FS_RESULT_UNSUPPORTED;
    default:
        /* Seeking, lengths and positions are the SDK's own bookkeeping over
         * the file's range; leave them to its default handlers. */
        return FS_RESULT_PROC_UNKNOWN;
    }
}
