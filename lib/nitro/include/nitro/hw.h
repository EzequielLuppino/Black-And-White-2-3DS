#ifndef POKEBW2_NITRO_HW_H
#define POKEBW2_NITRO_HW_H

#include "types.h"

// Where the ARM9's I/O registers are: 0x04000000 on the DS. The port keeps
// them in an array of ordinary memory (port/nitro/src/port_ioreg.c), so that
// a value written reads back, and the port's emulated devices (the display,
// the DMA channels, the timers, the sound FIFO) can watch the array. Every
// register macro in the SDK's headers has an SDK_PORT_3DS form that goes
// through this base; the matching build keeps the literal address.
#if defined(SDK_PORT_3DS)
extern unsigned char NitroPort_IoReg[];
#define HW_IOREG ((uptr)NitroPort_IoReg)
#else
#define HW_IOREG ((uptr)0x04000000)
#endif

#if defined(SDK_PORT_3DS)
#define reg_OS_IME (*(vu16 *)(HW_IOREG + 0x00208))
#else
#define reg_OS_IME (*(vu16 *)0x04000208)
#endif
#if defined(SDK_PORT_3DS)
#define reg_OS_IE (*(vu32 *)(HW_IOREG + 0x00210))
#else
#define reg_OS_IE (*(vu32 *)0x04000210)
#endif
// The interrupt request flags
#if defined(SDK_PORT_3DS)
#define reg_OS_IF (*(vu32 *)(HW_IOREG + 0x00214))
#else
#define reg_OS_IF (*(vu32 *)0x04000214)
#endif

// The counters and controls of the timers that the OS uses, the system timer (0) and the alarms' (1). A control
// register's bits: running, interrupting when it wraps and counting every 64 cycles
#if defined(SDK_PORT_3DS)
#define reg_OS_TM0CNT_L (*(vu16 *)(HW_IOREG + 0x00100))
#else
#define reg_OS_TM0CNT_L (*(vu16 *)0x04000100)
#endif
#if defined(SDK_PORT_3DS)
#define reg_OS_TM0CNT_H (*(vu16 *)(HW_IOREG + 0x00102))
#else
#define reg_OS_TM0CNT_H (*(vu16 *)0x04000102)
#endif
#if defined(SDK_PORT_3DS)
#define reg_OS_TM1CNT_L (*(vu16 *)(HW_IOREG + 0x00104))
#else
#define reg_OS_TM1CNT_L (*(vu16 *)0x04000104)
#endif
#if defined(SDK_PORT_3DS)
#define reg_OS_TM1CNT_H (*(vu16 *)(HW_IOREG + 0x00106))
#else
#define reg_OS_TM1CNT_H (*(vu16 *)0x04000106)
#endif
#define REG_OS_TMCNT_H_E_MASK 0x80
#define REG_OS_TMCNT_H_I_MASK 0x40
#define OS_TIMER_PRESCALER_64 1

// The state of the buttons, a bit for each that is up
#if defined(SDK_PORT_3DS)
#define reg_PAD_KEYINPUT (*(vu16 *)(HW_IOREG + 0x00130))
#else
#define reg_PAD_KEYINPUT (*(vu16 *)0x04000130)
#endif

// The card's SPI bus to its backup memory (and the infrared chip): control and data
#if defined(SDK_PORT_3DS)
#define reg_MI_MCCNT0 (*(vu16 *)(HW_IOREG + 0x001a0))
#else
#define reg_MI_MCCNT0 (*(vu16 *)0x040001a0)
#endif
#if defined(SDK_PORT_3DS)
#define reg_MI_MCD0 (*(vu16 *)(HW_IOREG + 0x001a2))
#else
#define reg_MI_MCD0 (*(vu16 *)0x040001a2)
#endif
#define REG_MI_MCCNT0_E_MASK 0x8000
#define REG_MI_MCCNT0_I_MASK 0x4000
#define REG_MI_MCCNT0_SEL_MASK 0x2000
#define REG_MI_MCCNT0_BUSY_MASK 0x0080
#define REG_MI_MCCNT0_MODE_MASK 0x0040
// The card's registers: the control of the transfer that a command starts, the command itself in two words that the
// card reads in the other byte order, and the data that comes back
#if defined(SDK_PORT_3DS)
#define reg_MI_MCCNT1 (*(vu32 *)(HW_IOREG + 0x001a4))
#else
#define reg_MI_MCCNT1 (*(vu32 *)0x040001a4)
#endif
#if defined(SDK_PORT_3DS)
#define reg_MI_MCCMD0 (*(vu32 *)(HW_IOREG + 0x001a8))
#else
#define reg_MI_MCCMD0 (*(vu32 *)0x040001a8)
#endif
#if defined(SDK_PORT_3DS)
#define reg_MI_MCCMD1 (*(vu32 *)(HW_IOREG + 0x001ac))
#else
#define reg_MI_MCCMD1 (*(vu32 *)0x040001ac)
#endif
#if defined(SDK_PORT_3DS)
#define reg_MI_MCD1 (*(vu32 *)(HW_IOREG + 0x100010))
#else
#define reg_MI_MCD1 (*(vu32 *)0x04100010)
#endif
// A command is running while START is set, and READY says that the card has a word for MCD1. The control word that the
// ROM header gives for the normal commands has the rest: the size of the answer (PC) and the clock cycles before it
// (L1). RESB is the card's reset line
#define REG_MI_MCCNT1_START_MASK 0x80000000
#define REG_MI_MCCNT1_RESB_MASK 0x20000000
#define REG_MI_MCCNT1_RDY_MASK 0x00800000
#define REG_MI_MCCNT1_PC_MASK 0x07000000
#define REG_MI_MCCNT1_PC_512B 0x01000000
#define REG_MI_MCCNT1_PC_4B 0x07000000
#define REG_MI_MCCNT1_L1_MASK 0x00001fff

#if defined(SDK_PORT_3DS)
#define reg_GX_DISPSTAT (*(vu16 *)(HW_IOREG + 0x00004))
#else
#define reg_GX_DISPSTAT (*(vu16 *)0x04000004)
#endif
#define REG_GX_DISPSTAT_HBLK_MASK 0x0002
#if defined(SDK_PORT_3DS)
#define reg_GX_VCOUNT (*(vu16 *)(HW_IOREG + 0x00006))
#else
#define reg_GX_VCOUNT (*(vu16 *)0x04000006)
#endif
#if defined(SDK_PORT_3DS)
#define reg_GX_POWCNT (*(vu16 *)(HW_IOREG + 0x00304))
#else
#define reg_GX_POWCNT (*(vu16 *)0x04000304)
#endif
// Swaps the screens, so that the main engine drives the top screen
#define REG_GX_POWCNT_DSEL_MASK 0x8000

#if defined(SDK_PORT_3DS)
#define REG_BLDCNT_ADDR (HW_IOREG + 0x00050)
#else
#define REG_BLDCNT_ADDR 0x04000050
#endif
#if defined(SDK_PORT_3DS)
#define REG_DB_BLDCNT_ADDR (HW_IOREG + 0x01050)
#else
#define REG_DB_BLDCNT_ADDR 0x04001050
#endif
#if defined(SDK_PORT_3DS)
#define REG_MOSAIC_ADDR (HW_IOREG + 0x0004c)
#else
#define REG_MOSAIC_ADDR 0x0400004c
#endif
#if defined(SDK_PORT_3DS)
#define REG_DB_MOSAIC_ADDR (HW_IOREG + 0x0104c)
#else
#define REG_DB_MOSAIC_ADDR 0x0400104c
#endif
#if defined(SDK_PORT_3DS)
#define REG_BLDALPHA_ADDR (HW_IOREG + 0x00052)
#else
#define REG_BLDALPHA_ADDR 0x04000052
#endif
#if defined(SDK_PORT_3DS)
#define REG_DB_BLDALPHA_ADDR (HW_IOREG + 0x01052)
#else
#define REG_DB_BLDALPHA_ADDR 0x04001052
#endif

// Palette memory: the BG and OBJ palettes of the main and sub (DB) screens
#define HW_BG_PLTT 0x05000000
#define HW_OBJ_PLTT 0x05000200
#define HW_DB_BG_PLTT 0x05000400
#define HW_DB_OBJ_PLTT 0x05000600
// The main screen's OBJ VRAM, and the sub screen's
#define HW_OBJ_VRAM 0x06400000
#define HW_DB_OBJ_VRAM 0x06600000
#if defined(SDK_PORT_3DS)
#define REG_MASTER_BRIGHT_ADDR (HW_IOREG + 0x0006c)
#else
#define REG_MASTER_BRIGHT_ADDR 0x0400006c
#endif
#if defined(SDK_PORT_3DS)
#define REG_DB_MASTER_BRIGHT_ADDR (HW_IOREG + 0x0106c)
#else
#define REG_DB_MASTER_BRIGHT_ADDR 0x0400106c
#endif

// The instruction TCM's image, which ends where main memory starts, and the size of the data TCM
#define HW_ITCM_IMAGE 0x01ff8000
#define HW_MAIN_MEM 0x02000000
#define HW_DTCM_SIZE 0x4000

// VBlank counter in shared memory, from the DSi mirror of main memory
#define HW_VBLANK_COUNT_BUF 0x02fffc3c
// The end of the instruction TCM, and where the DS's cartridge slot is mapped
#define HW_ITCM_END 0x02000000
#define HW_CTRDG_ROM 0x08000000
// The ROM header that the card's boot leaves at the end of main memory, the copy of it that the system keeps, and the
// header of a DSi game, which the system leaves in the memory the processors share
#define HW_CARD_ROM_HEADER 0x02fffa80
#define HW_CARD_ROM_HEADER_SIZE 0x160
#define HW_ROM_HEADER_BUF 0x02fffe00
#define HW_TWL_ROM_HEADER_BUF 0x02ffe000
// The low word of the DSi's title ID, its game code, in the system area
#define HW_TWL_TITLE_ID 0x02ffe230

static inline BOOL OS_DisableIrq(void) {
    u16 prev = reg_OS_IME;
    reg_OS_IME = 0;
    return prev;
}

static inline BOOL OS_EnableIrq(void) {
    u16 prev = reg_OS_IME;
    reg_OS_IME = 1;
    return prev;
}

// NitroSDK's OS_RestoreIrq, which puts back the IME that OS_DisableIrq returned. It reads IME as it writes it
static inline BOOL OS_RestoreIrq(BOOL enable) {
    u16 prev = reg_OS_IME;
    reg_OS_IME = enable;
    return prev;
}

#if defined(SDK_PORT_3DS)
// The DS's fixed memory areas, as the port's arrays of ordinary memory
// (port/nitro/src/port_memory.c): the same sizes and offsets as the DS, so
// code that indexes into them works unchanged.
//
// Main memory is 8 MB here. The system's shared work area is the last
// kilobyte of it, at 0x7FFC00: on a DS, address 0x02FFFC00 is the mirror of
// 0x027FFC00, the top of the 8 MB development unit's memory.
extern unsigned char NitroPort_MainMem[];
extern unsigned char NitroPort_Itcm[];
extern unsigned char NitroPort_Pltt[];
extern unsigned char NitroPort_Oam[];
extern unsigned char NitroPort_Wram[];
extern unsigned char NitroPort_ObjVram[];
extern unsigned char NitroPort_DbObjVram[];

#undef HW_MAIN_MEM
#define HW_MAIN_MEM ((u32)(uptr)NitroPort_MainMem)
#undef HW_ITCM
#define HW_ITCM ((u32)(uptr)NitroPort_Itcm)
#undef HW_ITCM_IMAGE
#define HW_ITCM_IMAGE ((u32)(uptr)NitroPort_Itcm)
#undef HW_ITCM_END
#define HW_ITCM_END (HW_ITCM_IMAGE + 0x8000)

// The shared WRAM, the 32 KB that the two processors split
#undef HW_WRAM
#define HW_WRAM ((u32)(uptr)NitroPort_Wram)

// Palettes: BG A, OBJ A, BG B, OBJ B, 0x200 bytes each
#undef HW_BG_PLTT
#define HW_BG_PLTT ((u32)(uptr)NitroPort_Pltt)
#undef HW_OBJ_PLTT
#define HW_OBJ_PLTT (HW_BG_PLTT + 0x200)
#undef HW_DB_BG_PLTT
#define HW_DB_BG_PLTT (HW_BG_PLTT + 0x400)
#undef HW_DB_OBJ_PLTT
#define HW_DB_OBJ_PLTT (HW_BG_PLTT + 0x600)

// The main and sub screens' object tiles
#undef HW_OBJ_VRAM
#define HW_OBJ_VRAM ((u32)(uptr)NitroPort_ObjVram)
#undef HW_DB_OBJ_VRAM
#define HW_DB_OBJ_VRAM ((u32)(uptr)NitroPort_DbObjVram)

// The buffers that the system keeps at the top of main memory
#undef HW_VBLANK_COUNT_BUF
#define HW_VBLANK_COUNT_BUF (HW_MAIN_MEM + 0x7ffc3c)
#undef HW_CARD_ROM_HEADER
#define HW_CARD_ROM_HEADER (HW_MAIN_MEM + 0x7ffa80)
#undef HW_ROM_HEADER_BUF
#define HW_ROM_HEADER_BUF (HW_MAIN_MEM + 0x7ffe00)
#undef HW_TWL_ROM_HEADER_BUF
#define HW_TWL_ROM_HEADER_BUF (HW_MAIN_MEM + 0x7fe000)
#undef HW_TWL_TITLE_ID
#define HW_TWL_TITLE_ID (HW_MAIN_MEM + 0x7fe230)
#endif

#endif // POKEBW2_NITRO_HW_H

