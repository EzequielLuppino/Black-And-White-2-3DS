/*
 * The DS's fixed memory areas, as ordinary memory.
 *
 * With SDK_PORT_3DS, the SDK's HW_MAIN_MEM, HW_ITCM, HW_WRAM, palette, OAM and
 * VRAM addresses point here instead of at DS hardware addresses (see
 * patches/NitroSDK, mmap_global.h). Sizes match the DS.
 *
 * About 14 MB in total. The New 3DS has plenty; the PC test build doesn't care.
 */

#include <nitro/types.h>
#include <string.h>

#define ALIGNED __attribute__((aligned(32)))

/* 8 MB: the SDK's shared/system area lives at offset 0x7FF000-0x7FFFFF.
 * On a 64-bit PC the system-work structure at its very end (OSSystemWork)
 * holds 8-byte pointers and runs a few bytes past it, so leave room there. */
#if defined(__SIZEOF_POINTER__) && __SIZEOF_POINTER__ != 4
unsigned char NitroPort_MainMem[0x800000 + 0x100] ALIGNED;
#else
unsigned char NitroPort_MainMem[0x800000] ALIGNED;
#endif

unsigned char NitroPort_Itcm[0x8000] ALIGNED;
unsigned char NitroPort_Wram[0x8000] ALIGNED;

/* The linker symbol the SDK uses for the start of DTCM (16 KB). */
u32 SDK_AUTOLOAD_DTCM_START[0x4000 / sizeof(u32)] ALIGNED;

/* Palettes: BG A, OBJ A, BG B, OBJ B, 0x200 bytes each. */
unsigned char NitroPort_Pltt[0x800] ALIGNED;

/* OAM: engine A then engine B, 0x400 bytes each. */
unsigned char NitroPort_Oam[0x800] ALIGNED;

/* CPU views of VRAM (see the note in mmap_global.h). */
unsigned char NitroPort_BgVram[0x80000] ALIGNED;
unsigned char NitroPort_DbBgVram[0x20000] ALIGNED;
unsigned char NitroPort_ObjVram[0x40000] ALIGNED;
unsigned char NitroPort_DbObjVram[0x20000] ALIGNED;
/* 4 KB aligned: the texture loader stores LCDC addresses as 4 KB page numbers. */
unsigned char NitroPort_LcdcVram[0xA4000] __attribute__((aligned(4096)));

/* The DS's VRAM is one memory behind every CPU view of it; the port keeps
 * each view in its own block (see above), so a clear through one view leaves
 * the others as they were. The game's "clear the VRAM" (GFL_BGSysInitVRAM)
 * maps every bank to the LCDC view, clears that, and maps them back: on the
 * DS that clears all of it, so here the BG and OBJ views are cleared too.
 * Without this the start menu, whose BG 0 fills its panels with a tile it
 * never loads, drew the intro movie's leftover bitmap as a column every four
 * pixels down the whole screen (2026-11-25). */
void NitroPort_ClearVramViews(void)
{
    memset(NitroPort_BgVram, 0, sizeof(NitroPort_BgVram));
    memset(NitroPort_DbBgVram, 0, sizeof(NitroPort_DbBgVram));
    memset(NitroPort_ObjVram, 0, sizeof(NitroPort_ObjVram));
    memset(NitroPort_DbObjVram, 0, sizeof(NitroPort_DbObjVram));
}

/* The DS has one memory per VRAM bank, which the CPU and the engines see at
 * the address its VRAMCNT gives it; the port keeps each view in a block of
 * its own (above). So that a bank's contents follow it between the views,
 * as one memory's would, every change of the banks' mapping (gx_vramcnt.c
 * calls this after each) moves the contents of each bank whose place
 * changed: out of its old place into its own slot of the LCDC block, then
 * from there into its new place. The LCDC block is where a bank used for
 * LCDC, textures, palettes or the ARM7 keeps them (what the 3D's textures
 * read). A disabled bank keeps them where they were. Without it, a bank the
 * game cleared through the LCDC view kept its old contents in the BG view
 * (the Pokedex's scene showed rows of a field's leftovers, 2026-11-26). */
extern unsigned char NitroPort_IoReg[];

static const unsigned kBankSize[9] = {0x20000, 0x20000, 0x20000, 0x20000, 0x10000, 0x4000, 0x4000, 0x8000, 0x4000};
static const unsigned kBankLcdc[9] = {0x00000, 0x20000, 0x40000, 0x60000, 0x80000, 0x90000, 0x94000, 0x98000, 0xa0000};

/* Where bank `bank` keeps its contents with VRAMCNT `cnt` (its slot of the
 * LCDC block unless it is in a BG or OBJ view). */
static unsigned char *bank_home(int bank, unsigned cnt)
{
    unsigned mst = cnt & 7u, ofs = (cnt >> 3) & 3u;
    unsigned fg = 0x4000u * (ofs & 1u) + 0x10000u * (ofs >> 1);

    switch (bank) {
    case 0: case 1:
        if (mst == 1) return NitroPort_BgVram + 0x20000u * ofs;
        if (mst == 2) return NitroPort_ObjVram + 0x20000u * (ofs & 1u);
        break;
    case 2:
        if (mst == 1) return NitroPort_BgVram + 0x20000u * ofs;
        if (mst == 4) return NitroPort_DbBgVram;
        break;
    case 3:
        if (mst == 1) return NitroPort_BgVram + 0x20000u * ofs;
        if (mst == 4) return NitroPort_DbObjVram;
        break;
    case 4:
        if (mst == 1) return NitroPort_BgVram;
        if (mst == 2) return NitroPort_ObjVram;
        break;
    case 5: case 6:
        if (mst == 1) return NitroPort_BgVram + fg;
        if (mst == 2) return NitroPort_ObjVram + fg;
        break;
    case 7:
        if (mst == 1) return NitroPort_DbBgVram;
        break;
    case 8:
        if (mst == 1) return NitroPort_DbBgVram + 0x8000u;
        if (mst == 2) return NitroPort_DbObjVram;
        break;
    }
    return NitroPort_LcdcVram + kBankLcdc[bank];
}

static unsigned char *sHome[9];   /* (each bank's contents: where they are now) */

/* Where bank `bank` (0-8, A-I) keeps its contents now: what the display
 * capture writes to and reads its VRAM source from, as the DS's capture
 * does whatever the bank is mapped to. */
unsigned char *NitroPort_VramBankHome(int bank)
{
    return sHome[bank] != NULL ? sHome[bank] : NitroPort_LcdcVram + kBankLcdc[bank];
}

void NitroPort_VramBanksChanged(void)
{
    unsigned char *now[9];
    int bank;

    for (bank = 0; bank < 9; bank++) {
        unsigned cnt = NitroPort_IoReg[0x240 + bank + (bank >= 7 ? 1 : 0)];

        now[bank] = (cnt & 0x80u) ? bank_home(bank, cnt) : sHome[bank];
        if (sHome[bank] == NULL) {
            sHome[bank] = now[bank] != NULL ? now[bank] : NitroPort_LcdcVram + kBankLcdc[bank];
            now[bank] = sHome[bank];
        }
    }
    /* out of the old places first, into the banks' own LCDC slots ... */
    for (bank = 0; bank < 9; bank++) {
        unsigned char *slot = NitroPort_LcdcVram + kBankLcdc[bank];

        if (now[bank] != sHome[bank] && sHome[bank] != slot) {
            memcpy(slot, sHome[bank], kBankSize[bank]);
        }
    }
    /* ... then into the new ones */
    for (bank = 0; bank < 9; bank++) {
        unsigned char *slot = NitroPort_LcdcVram + kBankLcdc[bank];

        if (now[bank] != sHome[bank] && now[bank] != slot) {
            memcpy(now[bank], slot, kBankSize[bank]);
        }
        sHome[bank] = now[bank];
    }
}
