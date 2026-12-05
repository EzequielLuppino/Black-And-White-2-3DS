/*
 * ROM archive backed by the player's locally generated Platinum data pack.
 * No copyrighted game bytes are included in the program or repository.
 */
#ifndef NITRO_PORT_FS_H_
#define NITRO_PORT_FS_H_

#include <nitro/fs.h>
#include <pak.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Call after mounting SD (on 3DS), before game file access.
 * manifest_path is the extracted builder/manifest.json, copied alongside
 * the .pak to make filename -> original NitroFS ID lookup possible. v1
 * .pak deliberately contains IDs, not filenames.
 *
 * Call NitroPort_ClosePak only after all FSFile handles have been closed.
 * The same hook accepts regular host filesystem paths in PC tests.
 */
PakResult NitroPort_OpenPak(const char *pak_path, const char *manifest_path,
                            const char *expected_build_id);
/* The game's files straight from the player's own cartridge image (.nds,
 * full or trimmed): its FAT for the files, its name table for the paths.
 * Check the ROM before (port_rompick.c); replaces any open pack. */
PakResult NitroPort_OpenRom(const char *rom_path);
/* The opened ROM's header bytes 0x00-0x1f (title, game and maker codes,
 * version): 1, or 0 with no ROM opened (a data pack) */
int NitroPort_RomIdentity(unsigned char out[0x20]);
void NitroPort_ClosePak(void);
BOOL NitroPort_IsPakOpen(void);
/* The port's own files in the pack (docs/PAK_FORMAT.md): a size (0: none),
 * and a read of [offset, offset + size). The game's thread. */
uint32_t NitroPort_PakOwnFileSize(uint32_t id);
BOOL NitroPort_PakOwnFileRead(uint32_t id, uint32_t offset, void *dest, uint32_t size);

/* Called when the game asks for a path the pack doesn't have. Weak; the
 * default logs it. */
void NitroPort_FileMissing(const char *path);

/* The game's file reads since the start (for the log: a long frame's
 * reads): how many, their bytes, and the time they took in microseconds. */
void NitroPort_FsReadStats(uint32_t *reads, uint64_t *bytes, uint64_t *micros);
/* Of those, the reads of the pack file itself (not from what's kept in
 * memory of it): how many, their bytes. */
void NitroPort_PakDiskStats(uint32_t *reads, uint64_t *bytes);

/* More of the pack kept in memory (8 KB blocks, 2048 at most: a New
 * 3DS's 16 MB), and the small files the field reads at every turn read
 * into it now (NitroPort_PakWarmField: before the game starts, so a
 * route's first crossing doesn't go to the SD card for them). The
 * kilobytes read. */
void NitroPort_PakCacheBlocks(uint32_t blocks);
uint32_t NitroPort_PakWarmField(void);

/* A read-ahead (the platform's thread): the pack's lock, taken around every
 * read (no-ops unless the platform defines them), the hook told of each
 * game read, and the read that keeps a piece of a file in memory. */
void NitroPort_PakLock(void);
void NitroPort_PakUnlock(void);
void NitroPort_PakReadDone(uint32_t id, uint32_t end, uint32_t fileSize);
void NitroPort_PakPrefetch(uint32_t id, uint32_t offset, uint32_t size);

/* A music stream kept whole in memory from when it starts (NitroSystem's
 * stream player, snd_arc_stream.c): its part of the open file, filled by
 * the platform's thread, told by NitroPort_PakKeepStart, a piece at a time
 * (NitroPort_PakKeepFill, FALSE once done). */
void NitroPort_PakKeepFile(FSFile *file, uint32_t offset, uint32_t size);
void NitroPort_PakKeepStart(void);
BOOL NitroPort_PakKeepFill(void);
extern uint32_t NitroPort_PakKeepHits;

/* NitroSDK ROM archive command processor (SDK_PORT_3DS only). */
FSResult NitroPort_PakArchiveProc(FSFile *file, FSCommandType command);

#ifdef __cplusplus
}
#endif
#endif
