/*
 * The ARM7's side of the card library's backup memory: the 4 Mbit (512 KiB)
 * flash chip that Black 2 and White 2 save to, as a raw .sav image. The ARM9's
 * library (lib/nitro/src/card) owns CARDiCommandArg and does the locking,
 * paging, verification and callbacks; this file executes the command in the
 * shared block and acknowledges it, as the ARM7's firmware would.
 */
#include <nitro.h>
#include <nitro_port.h>
#include "card_common.h"
#include "port_platform.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SAVE_BYTES (512u * 1024u)
#define ERASE_SECTOR_BYTES (64u * 1024u)
#define ERASE_SUBSECTOR_BYTES 4096u
#define ERASE_PAGE_BYTES 256u

static char *sSavePath;
static FILE *sSave;
static CARDiCommandArg *sCommand;
static BOOL sAwaitInitAddress;

/* The save's lock: a card request, or NitroPort_CardFlush from the HOME
 * menu's or closing's thread. */
static volatile char sLock;

static void lock(void)
{
    while (__atomic_test_and_set(&sLock, __ATOMIC_ACQUIRE)) {
        NitroPortPlatform_Sleep(100);
    }
}

static BOOL try_lock(uint32_t ms)
{
    while (__atomic_test_and_set(&sLock, __ATOMIC_ACQUIRE)) {
        if (ms-- == 0) {
            return FALSE;
        }
        NitroPortPlatform_Sleep(1000);
    }
    return TRUE;
}

static void unlock(void)
{
    __atomic_clear(&sLock, __ATOMIC_RELEASE);
}

static void flush_locked(void);

void NitroPort_SetSavePath(const char *path)
{
    char *copy = NULL;
    if (path && *path) {
        size_t len = strlen(path);
        copy = (char *)malloc(len + 1);
        if (!copy) {
            NitroPort_Log("[ARM7 CARD] cannot allocate save path");
            return;
        }
        memcpy(copy, path, len + 1);
    }
    lock();
    flush_locked();   /* (the old save's last changes into its file) */
    if (sSave) {
        fclose(sSave);
        sSave = NULL;
    }
    free(sSavePath);
    sSavePath = copy;
    unlock();
}

/* The save, as it is in the file, kept in memory: read once (one request
 * to the SD card), reads served from here, and each change written to the
 * file before the request that ends it completes. (Read and written in
 * pieces of 256 bytes through stdio's 1 KB buffer, loading a save at
 * Continue was some 2000 requests to the card, 1.8 s, and saving 1.7 s;
 * 2026-10-15.)
 *
 * The SDK writes a save 256 bytes (a page) a request: a full save was 512
 * writes to the SD card, 3.3 s on the 3DS with the game held up all that
 * time (2026-10-16). The pages of one write (CARD_WriteAndVerifyFlash...:
 * the game's block of the save, then each footer) go into the file
 * together, with its last page: what the game waits for (its callback,
 * its result) is the whole write in the file, as before; a write cut
 * short (the 3DS turned off) leaves the file as it was, the save's other
 * copy whole, as a write cut short on the DS's flash would. */
static unsigned char sImage[SAVE_BYTES];
static u32 sPendingLo = SAVE_BYTES, sPendingHi;   /* changed, not in the file yet */
static u32 sFileWrites;

static BOOL store(u32 offset, u32 length);

/* ------------------------------------------------- the older ports' saves */

/* The port's builds before 2026-12-05 laid six of the save's blocks out with
 * GCC's 8-byte alignment of 64-bit numbers, padding the DS's layout hasn't:
 * a 4-byte gap before a 64-bit field, or at a struct's end. Such a save,
 * whole in that layout, has the gaps taken out here (both copies), with its
 * blocks' footers, the checksum table and the save's footer made again; the
 * file as it was is kept beside it. Offsets are each block's own. */
#define SAVE_COPY_BYTES 0x26000
#define SAVE_FOOTER_END 0x25fa4             /* (the save's size: its footer ends there) */
#define SAVE_CRCS (SAVE_FOOTER_END - 0x10 - 74 * 2)

static const struct {
    u16 block;
    u32 offset, oldSize;
    u16 gaps[3];                            /* (0: none) */
} sLayoutFix[] = {
    { 33, 0x1c100, 1632, { 1572, 1628, 0 } }, /* the time signature (badges) */
    { 37, 0x1d900, 104, { 52, 76, 100 } },    /* the adventure's times */
    { 50, 0x20d00, 472, { 460, 0, 0 } },      /* the day care */
    { 52, 0x21100, 248, { 84, 244, 0 } },     /* the trainer's game info */
    { 53, 0x21200, 440, { 428, 0, 0 } },      /* the High Link */
    { 59, 0x22900, 176, { 164, 0, 0 } },      /* the play records */
};

static u16 save_crc(const u8 *p, u32 n)
{
    u16 c = 0xFFFF;                         /* (MATH_CalcCRC16CCITT's) */

    while (n--) {
        int i;

        c ^= (u16)(*p++ << 8);
        for (i = 0; i < 8; i++) {
            c = (c & 0x8000) ? (u16)((c << 1) ^ 0x1021) : (u16)(c << 1);
        }
    }
    return c;
}

static u16 rd16le(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static void wr16le(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }

/* 1: the copy at base is whole in the older layout and not in the DS's */
static BOOL old_layout(const u8 *copy)
{
    u32 i;

    for (i = 0; i < sizeof(sLayoutFix) / sizeof(sLayoutFix[0]); i++) {
        const u8 *b = copy + sLayoutFix[i].offset;
        u16 want = rd16le(copy + SAVE_CRCS + sLayoutFix[i].block * 2);
        u32 gaps = 0, g;

        for (g = 0; g < 3 && sLayoutFix[i].gaps[g] != 0; g++) {
            gaps += 4;
        }
        if (rd16le(b + sLayoutFix[i].oldSize + 2) != want || save_crc(b, sLayoutFix[i].oldSize) != want) {
            return FALSE;
        }
        if (rd16le(b + sLayoutFix[i].oldSize - gaps + 2) == want &&
            save_crc(b, sLayoutFix[i].oldSize - gaps) == want) {
            return FALSE; /* (the DS's layout fits as well: leave it) */
        }
    }
    return TRUE;
}

static void fix_layout(u8 *copy)
{
    u32 i;

    for (i = 0; i < sizeof(sLayoutFix) / sizeof(sLayoutFix[0]); i++) {
        u8 *b = copy + sLayoutFix[i].offset;
        u8 old[1640];
        u32 from = 0, to = 0, g = 0, size;
        u16 count = rd16le(b + sLayoutFix[i].oldSize);

        memcpy(old, b, sLayoutFix[i].oldSize + 4);
        while (from < sLayoutFix[i].oldSize) {
            if (g < 3 && sLayoutFix[i].gaps[g] != 0 && from == sLayoutFix[i].gaps[g]) {
                from += 4;
                g++;
                continue;
            }
            b[to++] = old[from++];
        }
        size = to;
        memset(b + size, 0, sLayoutFix[i].oldSize + 4 - size);
        wr16le(b + size, count);
        wr16le(b + size + 2, save_crc(b, size));
        wr16le(copy + SAVE_CRCS + sLayoutFix[i].block * 2, save_crc(b, size));
    }
    wr16le(copy + SAVE_FOOTER_END - 2, save_crc(copy + SAVE_CRCS, 74 * 2));
}

/* The older layout's save made the DS's: 1 if the image changed */
static BOOL convert_old_save(u8 *image)
{
    BOOL changed = FALSE;
    u32 copy;

    for (copy = 0; copy < 2; copy++) {
        if (old_layout(image + copy * SAVE_COPY_BYTES)) {
            fix_layout(image + copy * SAVE_COPY_BYTES);
            changed = TRUE;
        }
    }
    return changed;
}

static void close_save(void)
{
    if (sSave) {
        fclose(sSave);
        sSave = NULL;
    }
}

static BOOL open_save(void)
{
    long size;
    if (sSave) return TRUE;
    if (!sSavePath) return FALSE;
    sSave = fopen(sSavePath, "r+b");
    if (!sSave) {
        sSave = fopen(sSavePath, "w+b");
        if (!sSave) return FALSE;
        (void)setvbuf(sSave, NULL, _IONBF, 0);
        memset(sImage, 0xff, sizeof(sImage));
        if (fwrite(sImage, 1, SAVE_BYTES, sSave) != SAVE_BYTES || fflush(sSave) != 0)
            goto invalid;
    } else {
        (void)setvbuf(sSave, NULL, _IONBF, 0);
    }
    if (fseek(sSave, 0, SEEK_END) != 0 ||
        (size = ftell(sSave)) != (long)SAVE_BYTES) goto invalid;
    if (fseek(sSave, 0, SEEK_SET) != 0 ||
        fread(sImage, 1, SAVE_BYTES, sSave) != SAVE_BYTES) goto invalid;
    {
        static u8 sOriginal[SAVE_BYTES];

        memcpy(sOriginal, sImage, SAVE_BYTES);
        if (convert_old_save(sImage)) {
            /* (the file as it was, beside it; then the DS's layout in it) */
            char keep[512];
            FILE *f;

            snprintf(keep, sizeof(keep), "%s.old-layout", sSavePath);
            f = fopen(keep, "wb");
            if (f == NULL || fwrite(sOriginal, 1, SAVE_BYTES, f) != SAVE_BYTES || fclose(f) != 0) {
                if (f != NULL) {
                    fclose(f);
                }
                NitroPort_Log("[card] the save is in the older ports' layout, but %s can't be written: left as it is",
                              keep);
                memcpy(sImage, sOriginal, SAVE_BYTES);
            } else if (!store(0, SAVE_BYTES)) {
                NitroPort_Log("[card] the save couldn't be converted to the DS's layout");
            } else {
                NitroPort_Log("[card] the save converted from the older ports' layout to the DS's (the old one: %s)",
                              keep);
            }
        }
    }
    return TRUE;
invalid:
    close_save();
    return FALSE;
}

static BOOL range_ok(u32 offset, u32 length)
{
    return offset <= SAVE_BYTES && length <= SAVE_BYTES - offset;
}

static BOOL read_save(u32 offset, void *dst, u32 length)
{
    if (!range_ok(offset, length) || (length && !dst) || !open_save())
        return FALSE;
    memcpy(dst, sImage + offset, length);
    return TRUE;
}

/* The image's bytes offset .. offset + length into the file. If that
 * fails, the image is read back from the file there (it stays what the
 * file holds), and the request fails. */
static BOOL store(u32 offset, u32 length)
{
    /* The ARM9 must not see a write complete before it's in the file at
     * the stdio level (async CARD APIs included): this is its last page's
     * request, the write's earlier pages with it (flush_pending). */
    if (fseek(sSave, (long)offset, SEEK_SET) == 0 &&
        fwrite(sImage + offset, 1, length, sSave) == length && fflush(sSave) == 0) {
        /* On the card now: the 3DS's file system keeps writes until the
         * file is flushed or closed, and the program may not get to close
         * it (closed from the HOME Menu, the power off). */
        (void)fsync(fileno(sSave));
        return TRUE;
    }
    if (fseek(sSave, (long)offset, SEEK_SET) != 0 ||
        fread(sImage + offset, 1, length, sSave) != length) {
        /* (can't tell what the file has: read it all again next time) */
        close_save();
    }
    return FALSE;
}

/* What's changed and not in the file yet, into it (one write): FALSE if
 * that failed (the image is the file's again there). */
static BOOL flush_pending(void)
{
    u32 lo = sPendingLo, hi = sPendingHi;
    u64 start;
    BOOL ok;

    if (lo >= hi) {
        return TRUE;
    }
    sPendingLo = SAVE_BYTES;
    sPendingHi = 0;
    if (!open_save()) {
        return FALSE;
    }
    start = NitroPortPlatform_Nanoseconds();
    ok = store(lo, hi - lo);
    sFileWrites++;
    if (hi - lo >= 4096) {
        NitroPort_Log("[save] %u KB into the file in %.0f ms%s", (unsigned)((hi - lo) / 1024),
                      (double)(NitroPortPlatform_Nanoseconds() - start) / 1e6, ok ? "" : ": it FAILED");
    }
    return ok;
}

static void flush_locked(void)
{
    if (sPendingLo < sPendingHi && sSave != NULL) {
        (void)flush_pending();
    }
}

static void note_pending(u32 offset, u32 length)
{
    if (offset < sPendingLo) {
        sPendingLo = offset;
    }
    if (offset + length > sPendingHi) {
        sPendingHi = offset + length;
    }
}

/* later: a page of a longer write, not its last (into the file with that) */
static BOOL write_save(u32 offset, const void *src, u32 length, BOOL program, BOOL later)
{
    const unsigned char *data = (const unsigned char *)src;
    u32 i;
    if (!range_ok(offset, length) || (length && !src) || !open_save())
        return FALSE;
    if (program) {
        for (i = 0; i < length; ++i)
            sImage[offset + i] &= data[i];
    } else {
        memcpy(sImage + offset, data, length);
    }
    note_pending(offset, length);
    return later ? TRUE : flush_pending();
}

static BOOL verify_save(u32 offset, const void *source, u32 length)
{
    if (!range_ok(offset, length) || (length && !source) || !open_save()) return FALSE;
    return memcmp(sImage + offset, source, length) == 0 ? TRUE : FALSE;
}

static BOOL erase_save(u32 offset, u32 length)
{
    if (!range_ok(offset, length) || !open_save()) return FALSE;
    memset(sImage + offset, 0xff, length);
    note_pending(offset, length);
    return flush_pending();
}

static CARDResult execute_card_command(CARDRequest request)
{
    CARDiCommandArg *cmd = sCommand;
    BOOL okay = FALSE, later = FALSE;
    if (!cmd) return CARD_RESULT_NO_RESPONSE;
    if (request == CARD_REQ_WRITE_BACKUP) {
        /* A page of a longer write (CARDi_RequestStreamCommandCore, the
         * only one that asks for WRITE: the ARM9's task, waiting for this
         * request, has the rest of it still to go, this page included),
         * not its last: into the file with the last. */
        later = cardi_common.len > cmd->len && cardi_common.dst == cmd->dst;
    } else if (request != CARD_REQ_VERIFY_BACKUP && sSave != NULL &&
               sPendingLo < sPendingHi && !flush_pending()) {
        /* (anything else: what's changed into the file first) */
        return CARD_RESULT_FAILURE;
    }
    if (request == CARD_REQ_IDENTIFY) {
        /* Black 2 and White 2 use the 4 Mbit flash chip. Reject other sizes
         * so the port can never silently corrupt a 512 KiB .sav image. */
        return cmd->type == CARD_BACKUP_TYPE_FLASH_4MBITS_EX && open_save()
                   ? CARD_RESULT_SUCCESS : CARD_RESULT_UNSUPPORTED;
    }
    if (cmd->type != CARD_BACKUP_TYPE_FLASH_4MBITS_EX)
        return CARD_RESULT_UNSUPPORTED;

    switch (request) {
    case CARD_REQ_READ_BACKUP:
        okay = read_save(cmd->src, (void *)(uintptr_t)cmd->dst, cmd->len);
        break;
    case CARD_REQ_WRITE_BACKUP:
        okay = write_save(cmd->dst, (const void *)(uintptr_t)cmd->src,
                          cmd->len, FALSE, later);
        break;
    case CARD_REQ_PROGRAM_BACKUP:
        okay = write_save(cmd->dst, (const void *)(uintptr_t)cmd->src,
                          cmd->len, TRUE, FALSE);
        break;
    case CARD_REQ_VERIFY_BACKUP:
        okay = verify_save(cmd->dst, (const void *)(uintptr_t)cmd->src, cmd->len);
        break;
    case CARD_REQ_ERASE_PAGE_BACKUP:
        okay = cmd->len <= ERASE_PAGE_BYTES && erase_save(cmd->dst, cmd->len);
        break;
    case CARD_REQ_ERASE_SECTOR_BACKUP:
        okay = cmd->len <= ERASE_SECTOR_BYTES && erase_save(cmd->dst, cmd->len);
        break;
    case CARD_REQ_ERASE_SUBSECTOR_BACKUP:
        okay = cmd->len <= ERASE_SUBSECTOR_BYTES && erase_save(cmd->dst, cmd->len);
        break;
    case CARD_REQ_ERASE_CHIP_BACKUP:
        okay = erase_save(0, SAVE_BYTES);
        break;
    case CARD_REQ_WRITE_STATUS:
        okay = TRUE;
        break;
    default:
        return CARD_RESULT_UNSUPPORTED;
    }
    return okay ? CARD_RESULT_SUCCESS : CARD_RESULT_FAILURE;
}

void NitroPort_HandleCard(int tag, u32 data, BOOL err)
{
    CARDRequest req;
    (void)tag;
    if (!err) return; /* CARD messages set the PXI error/type bit. */
    if (sAwaitInitAddress) {
        sAwaitInitAddress = FALSE;
        /* Use the actual ARM9-owned command block, never an untrusted
         * pointer reconstructed from a PXI word on a 64-bit host. */
        if (data == (u32)(uintptr_t)cardi_common.cmd)
            sCommand = cardi_common.cmd;
        if (sCommand) sCommand->result = CARD_RESULT_SUCCESS;
        NitroPort_Arm7Reply(PXI_FIFO_TAG_FS, 0, TRUE);
        return;
    }
    req = (CARDRequest)data;
    if (req == CARD_REQ_INIT) {
        sAwaitInitAddress = TRUE;
        return; /* ACK after ARM9 sends its shared-memory address. */
    }
    if (!sCommand) sCommand = cardi_common.cmd;
    if (sCommand) {
        lock();
        sCommand->result = execute_card_command(req);
        unlock();
    }
    NitroPort_Arm7Reply(PXI_FIFO_TAG_FS, 0, TRUE);
}

void NitroPort_CardFlush(void)
{
    /* (a request under way: its last page writes it all, soon) */
    if (try_lock(200)) {
        flush_locked();
        unlock();
    }
}

uint32_t NitroPort_CardFileWrites(void)
{
    return sFileWrites;
}
