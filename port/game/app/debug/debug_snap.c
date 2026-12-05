/*
 * State snapshots (debug_snap.c): snapshot.bin holds everything a frame is
 * made of - the DS's main memory, the I/O registers, the five VRAM views,
 * the palettes, the OAM and the two screen pictures - so a frame that goes
 * wrong on the console can be looked at off it. The BMP writer makes the
 * two pictures visible anywhere; the periodic captures use it too.
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "debug_debug.h"
#include "debug_internal.h"

/* The port's memory areas (declared here, not through the SDK's headers,
 * which don't mix with libctru's). */
extern unsigned char NitroPort_MainMem[];
extern unsigned char NitroPort_IoReg[];
extern unsigned char NitroPort_BgVram[];
extern unsigned char NitroPort_DbBgVram[];
extern unsigned char NitroPort_ObjVram[];
extern unsigned char NitroPort_DbObjVram[];
extern unsigned char NitroPort_LcdcVram[];
extern unsigned char NitroPort_Pltt[];
extern unsigned char NitroPort_Oam[];

#define MAINMEM_SIZE 0x800000
#define IOREG_SIZE 0x110000
#define BGVRAM_SIZE 0x80000
#define DBVRAM_SIZE 0x20000
#define OBJVRAM_SIZE 0x40000
#define LCDCVRAM_SIZE 0xA4000
#define PLTT_SIZE 0x800
#define OAM_SIZE 0x800
#define PIXELS_SIZE (DS_SCREEN_W * DS_SCREEN_H * 2)

/* The snapshot's sections, in file order. */
typedef struct {
    const void *data;
    u32 size;
} SnapSection;

#define SNAP_MAGIC "P2SNAP01"
typedef struct {
    char magic[8];
    u32 frame;
    u32 sections;
    struct {
        u32 offset;
        u32 size;
    } table[10];
} SnapHeader;

static void build_sections(SnapSection *s)
{
    s[0].data = NitroPort_MainMem;
    s[0].size = MAINMEM_SIZE;
    s[1].data = NitroPort_IoReg;
    s[1].size = IOREG_SIZE;
    s[2].data = NitroPort_BgVram;
    s[2].size = BGVRAM_SIZE;
    s[3].data = NitroPort_DbBgVram;
    s[3].size = DBVRAM_SIZE;
    s[4].data = NitroPort_ObjVram;
    s[4].size = OBJVRAM_SIZE;
    s[5].data = NitroPort_DbObjVram;
    s[5].size = DBVRAM_SIZE;
    s[6].data = NitroPort_LcdcVram;
    s[6].size = LCDCVRAM_SIZE;
    s[7].data = NitroPort_Pltt;
    s[7].size = PLTT_SIZE;
    s[8].data = NitroPort_Oam;
    s[8].size = OAM_SIZE;
    s[9].data = Debug_Pixels(0);
    s[9].size = PIXELS_SIZE * 2; /* both screens, one after the other */
}

int Snap_Write(const char *path)
{
    SnapSection sections[10];
    SnapHeader header;
    FILE *file;
    u32 offset = sizeof(header);
    u32 i;

    build_sections(sections);
    memcpy(header.magic, SNAP_MAGIC, 8);
    header.frame = (u32)Debug_Frame();
    header.sections = 10;
    for (i = 0; i < 10; i++) {
        header.table[i].offset = offset;
        header.table[i].size = sections[i].size;
        offset += sections[i].size;
    }
    file = fopen(path, "wb");
    if (file == NULL) {
        NitroPort_Log("[debug] snapshot: cannot write %s", path);
        return 0;
    }
    if (fwrite(&header, sizeof(header), 1, file) != 1) {
        goto failed;
    }
    for (i = 0; i < 10; i++) {
        if (fwrite(sections[i].data, sections[i].size, 1, file) != 1) {
            goto failed;
        }
    }
    fclose(file);
    Snap_WriteBmp(DEBUG_DATA_DIR "/snapshot-top.bmp", Debug_Pixels(0));
    Snap_WriteBmp(DEBUG_DATA_DIR "/snapshot-bottom.bmp", Debug_Pixels(1));
    NitroPort_Log("[debug] snapshot: %u bytes at frame %lu", (unsigned)offset, (unsigned long)header.frame);
    return 1;
failed:
    fclose(file);
    remove(path);
    return 0;
}

/* A 256x192 RGB555 picture as a 24-bit BMP, rows top-down. */
int Snap_WriteBmp(const char *path, const u16 *pixels)
{
    FILE *file;
    u8 header[54] = { 0 };
    u32 size = 54 + DS_SCREEN_W * DS_SCREEN_H * 3;
    int y;

    file = fopen(path, "wb");
    if (file == NULL) {
        return 0;
    }
    header[0] = 'B';
    header[1] = 'M';
    header[2] = (u8)size;
    header[3] = (u8)(size >> 8);
    header[4] = (u8)(size >> 16);
    header[5] = (u8)(size >> 24);
    header[10] = 54;
    header[14] = 40;
    header[18] = (u8)DS_SCREEN_W;
    header[19] = (u8)(DS_SCREEN_W >> 8);
    /* Negative height: the rows are top-down. */
    header[22] = 0x40;
    header[23] = 0xFF;
    header[24] = 0xFF;
    header[25] = 0xFF;
    header[26] = 1;
    header[28] = 24;
    fwrite(header, 1, 54, file);
    for (y = 0; y < DS_SCREEN_H; y++) {
        u8 row[DS_SCREEN_W * 3];
        int x;

        for (x = 0; x < DS_SCREEN_W; x++) {
            u16 v = pixels[y * DS_SCREEN_W + x] & 0x7FFF;

            /* A BMP's pixels are B, G, R bytes (not R, G, B as the RGB555's
             * bits run). */
            row[x * 3 + 0] = (u8)(((v >> 10) & 0x1F) * 255 / 31);
            row[x * 3 + 1] = (u8)(((v >> 5) & 0x1F) * 255 / 31);
            row[x * 3 + 2] = (u8)((v & 0x1F) * 255 / 31);
        }
        fwrite(row, 1, sizeof(row), file);
    }
    fclose(file);
    return 1;
}
