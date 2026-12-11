/*
 * The DS CPU and system, as far as NitroSDK's OS library needs them.
 *
 * - The status register (interrupt enable bits, CPU mode) is a variable.
 * - Interrupts are raised by the port's emulated hardware, which runs
 *   OS_IrqHandler just like the real interrupt vector would, in the CPU's
 *   interrupt mode.
 * - OS_Halt ("sleep until the next interrupt") advances one frame.
 * - Thread switching is in port_thread.c. Reset and OS_Terminate have hooks
 *   for the main program.
 * - Replacements for SDK files that only configure the DS's ARM946 CPU
 *   (caches, tightly-coupled memory, the protection unit): there is nothing
 *   to configure on the 3DS, so they do nothing.
 */

#include <nitro.h>
#include <nitro_port.h>
#include <nitro_port_gx3d.h>
#include <stdlib.h>
#include <string.h>
#include "port_platform.h"

extern unsigned char NitroPort_IoReg[];

/* port_pm.c: the wake-up word after the game asked for a sleep */
void NitroPort_PmVBlank(void);

/* ---------------------------------------------------------------- the CPU */

/* System mode, interrupts enabled: how the DS CPU is set up before main. */
u32 OSi_PortCpsr = OS_PROCMODE_SYS;

/* ------------------------------------------------------------- interrupts */

/* The stall pump's interrupts: handlers run, the scheduler switch waits
 * for the game's thread (see OS_IrqHandler). */
static int sForeignIrq;

void NitroPort_RaiseIrq(u32 mask)
{
    int guard;
    u32 saved;

    reg_OS_IF |= mask;

    /* Run handlers while interrupts are enabled and something is pending,
     * one interrupt per call, lowest number first, as on the DS. The guard
     * only stops a handler that never clears its interrupt from hanging the
     * program; level-triggered ones (the 3D FIFO's) legitimately come back
     * many times in a row. */
    for (guard = 0; guard < 65536; guard++) {
        NitroPort_GxRefresh();   /* GXSTAT, and the GXFIFO level interrupt */
        if (OSi_PortCpsr & 0x80) {
            return;
        }
        if (reg_OS_IME == 0 || (reg_OS_IE & reg_OS_IF) == 0) {
            return;
        }
        /* Taking an interrupt puts the CPU in interrupt mode with further
         * interrupts masked until the handler returns, as the ARM CPU does.
         * Anything raised meanwhile stays pending and runs on the next pass
         * of this loop. In interrupt mode the SDK's scheduler only notes
         * that a switch is wanted; OS_IrqHandler switches at its end
         * (port_thread.c), and this thread carries on from there when it's
         * switched back to. */
        saved = OSi_PortCpsr;
        OSi_PortCpsr = (saved & ~0x1f) | OS_PROCMODE_IRQ | 0x80;
        OS_IrqHandler();
        OSi_PortCpsr = saved;
    }
}

/* The DS's interrupt dispatcher, in C. NitroPort_RaiseIrq runs it with the
 * CPU in interrupt mode: the lowest-numbered pending interrupt whose handler
 * is enabled runs, its request is cleared, and the thread switch that the DS
 * does at the end follows. */
void OS_IrqHandler(void)
{
    u32 pending = reg_OS_IE & reg_OS_IF;
    int irq;
    int n;

    if (pending == 0) {
        return;
    }
    for (n = 0; n < 32; n++) {
        if (pending & (1u << n)) {
            break;
        }
    }
    irq = 1 << n;
    reg_OS_IF &= ~irq;
    if (OS_IRQTable[n] != NULL) {
        OS_IRQTable[n]();
    }
    /* The stall pump's interrupts (the audio thread, while the game waits
     * for one of them) run the handlers but leave the switch to the game's
     * thread: the audio thread cannot hand the CPU over. */
    if (!sForeignIrq) {
        OS_IrqHandler_ThreadSwitch();
    }
}

/* The dispatcher's second half: switch to the highest-priority ready thread
 * if the interrupt woke one */
void OS_IrqHandler_ThreadSwitch(void)
{
    NitroPort_IrqThreadSwitch();
}

/* --------------------------------------------------- H-blank, line by line */

NitroLineRegs NitroPort_LineRegs;

/* A line's registers; not DISPSTAT and VCOUNT (0x04-0x07: they draw
 * nothing, and the V-count is each line's own: every frame with the
 * H-blank interrupt on, as the field has it, would have its lines differ). */
static void KeepLine(int y)
{
    memcpy(NitroPort_LineRegs.regs[0][y], NitroPort_IoReg, NITRO_LINE_REGS);
    memcpy(NitroPort_LineRegs.regs[1][y], NitroPort_IoReg + 0x1000, NITRO_LINE_REGS);
    memset(NitroPort_LineRegs.regs[0][y] + 4, 0, 4);
    memset(NitroPort_LineRegs.regs[1][y] + 4, 0, 4);
}

/* One H-blank, of line `line` (the V-count the game reads meanwhile, and
 * DISPSTAT's H-blank flag set: some handlers do nothing without it, e.g.
 * the field's poison wave and the window wipes): its DMAs (only on the 192
 * lines drawn, as on the DS), then its interrupt. */
static void HBlank(int line, BOOL irq, BOOL dma)
{
    reg_GX_VCOUNT = (u16)line;
    reg_GX_DISPSTAT |= REG_GX_DISPSTAT_HBLK_MASK;
    if (dma && line < NITRO_PORT_SCREEN_H) {
        NitroPort_DmaHBlank();
    }
    if (irq) {
        NitroPort_RaiseIrq(OS_IE_H_BLANK);
    }
}

/* The H-blank interrupt is taken if the display asks for it (DISPSTAT),
 * it's enabled (IE, IME) and the CPU takes interrupts now. */
static BOOL HBlankIrq(void)
{
    return (reg_GX_DISPSTAT & REG_GX_DISPSTAT_HBI_MASK) && (reg_OS_IE & OS_IE_H_BLANK) && reg_OS_IME &&
           !(OSi_PortCpsr & 0x80);
}

void NitroPort_HBlankLines(void)
{
    BOOL irq = HBlankIrq();
    BOOL dma = NitroPort_DmaHBlankArmed();
    u16 vcount = reg_GX_VCOUNT;
    int y;

    NitroPort_LineRegs.serial++;
    if (!irq && !dma) {
        NitroPort_LineRegs.active = 0;
        return;
    }
    /* Line 0 has what the last H-blank before it left (the frame's last
     * line's, in the V-blank: its interrupt only), then each line what
     * the H-blank of the line before did. */
    HBlank(262, irq, FALSE);
    for (y = 0; y < NITRO_PORT_SCREEN_H; y++) {
        KeepLine(y);
        HBlank(y, irq, dma);   /* (the last one's: for the DMAs' source, as on the DS) */
    }
    reg_OS_IF &= ~OS_IE_H_BLANK;   /* (not left pending for later) */
    reg_GX_DISPSTAT &= (u16)~REG_GX_DISPSTAT_HBLK_MASK;
    reg_GX_VCOUNT = vcount;
    NitroPort_LineRegs.active = 0;
    for (y = 1; y < NITRO_PORT_SCREEN_H && !NitroPort_LineRegs.active; y++) {
        NitroPort_LineRegs.active = memcmp(NitroPort_LineRegs.regs[0][y], NitroPort_LineRegs.regs[0][0], NITRO_LINE_REGS) != 0 ||
                                    memcmp(NitroPort_LineRegs.regs[1][y], NitroPort_LineRegs.regs[1][0], NITRO_LINE_REGS) != 0;
    }
}

/* The V-blanks so far (StartVBlank), and the one whose lines were last
 * worked out (NitroPort_HBlankLinesOnce). */
static u32 sVBlanks, sLinesVBlank = 0xFFFFFFFFu;
/* (the same count, for port_gx3d.c's NitroPort_Gx3dHalfRate: the game's
 * frames, one a V-blank raised) */
volatile u32 NitroPort_VBlankSerial;

BOOL NitroPort_LineRegsActive(void)
{
    return NitroPort_LineRegs.active != 0;
}

BOOL NitroPort_HBlankLinesDue(void)
{
    return sLinesVBlank != sVBlanks && (HBlankIrq() || NitroPort_DmaHBlankArmed());
}

BOOL NitroPort_HBlankLinesOnce(void)
{
    /* The game arms its H-blank DMAs again only in its V-blank interrupt:
     * a second time, they'd carry on past their tables (and the handlers
     * run twice as often). */
    if (sLinesVBlank == sVBlanks) {
        return FALSE;
    }
    sLinesVBlank = sVBlanks;
    NitroPort_HBlankLines();
    return TRUE;
}

__attribute__((weak)) void NitroPort_OnFrame(void)
{
}

__attribute__((weak)) void NitroPort_VBlankWorkDone(void)
{
}

/* V-blank starts: its interrupt is requested and V-blank DMAs run (masked
 * meanwhile, so the interrupts are then taken lowest first). */
static void StartVBlank(void)
{
    u32 saved = OSi_PortCpsr;

    /* The ARM7 counts the V-blanks in shared memory, for OS_GetVBlankCount:
     * the port's frame hook plays the ARM7's part. The game waits for this
     * count to move, and steps its animations by the number of V-blanks
     * since the last frame. */
    (*(vu32 *)HW_VBLANK_COUNT_BUF)++;
    OSi_PortCpsr |= 0x80;
    sVBlanks++;
    NitroPort_VBlankSerial = sVBlanks;
    NitroPort_VBlankStarts();
    NitroPort_VCountReadFrame();
    NitroPort_GxRefresh();
    reg_OS_IF |= OS_IE_V_BLANK;
    NitroPort_DmaVBlank();
    NitroPort_WmVBlank();   /* the wireless answers now due (port_wm.c) */
    NitroPort_PmVBlank();   /* the wake-up after a sleep (port_pm.c) */
    OSi_PortCpsr = saved;
    /* V-count stays in the V-blank's 192-200 window while the handler
     * runs (the game's V-blank tasks gate on it; see nitro_port.h). */
    NitroPort_VBlankIrqActive(TRUE);
    NitroPort_RaiseIrq(0);
    NitroPort_VBlankIrqActive(FALSE);
}

/* The stall pump (NitroPort_FrameStalled): the game stopped halting, so
 * the DS's own clock (the audio thread's) drives the V-blanks, timers and
 * alarm replies for it, as the hardware would. Its interrupts run with the
 * scheduler switch left to the game's thread (sForeignIrq): the pump's
 * thread only runs the handlers, whose callbacks set the flags the game's
 * loop waits on. */
void NitroPort_StallPump(void)
{
    static u64 sLastVBlank;
    u64 now = NitroPort_Cycles();

    sForeignIrq = 1;
    NitroPort_SyncTimers();
    NitroPort_SoundPumpReplies();
    /* A V-blank every 1/60 of a second of the DS's 33513982 Hz bus. */
    if (sLastVBlank == 0 || now - sLastVBlank >= 33513982ULL / 60u) {
        sLastVBlank = now;
        StartVBlank();
    }
    sForeignIrq = 0;
}

/* DS time spent this frame on work the port does instantly (game card
 * reads); see NitroPort_SpendDsTime. */
static u64 sWorkCycles;

/* NitroSystem's VRAM transfer manager, when the program has it
 * (patches/NitroSystem/0004): the 3D transfers queued for the V-blank. */
extern void NNSi_GfdDoVramTransfer3D(void) __attribute__((weak));

__attribute__((weak)) void NitroPort_Halt(void)
{
    /* The DS sleeps until an interrupt arrives. In a game the next one is
     * (almost always) V-blank, so: finish this frame, then raise it. If the
     * CPU has interrupts masked (OS_WaitInterrupt, OS_Terminate), it wakes
     * up but doesn't take them: they stay pending until it unmasks them. */

    /* The DS draws the 3D scene the game has just ended after the V-blank
     * work, which does the texture transfers the game queued for it; the
     * port draws it now. So those are done now. Unless the 3D drawing is
     * behind and a scene from before may still be drawn: that one would
     * get them too, so the V-blank work does them then, as on the DS. */
    if (NNSi_GfdDoVramTransfer3D != NULL && !NitroPort_Gx3dEarlierSceneUnread()) {
        NNSi_GfdDoVramTransfer3D();
    }
    NitroPort_OnFrame();
    sWorkCycles = 0;
    StartVBlank();
}

/* (the [slow] lines: the V-blanks raised for reads' DS time, and the time
 * their handlers took) */
uint64_t NitroPort_SpendVBlankTicks;
uint32_t NitroPort_SpendVBlanks;

void NitroPort_SpendDsTime(u64 cycles)
{
    /* A long load takes the DS several frames, and V-blank interrupts keep
     * coming meanwhile: the game relies on them, e.g. its V-blank task
     * list (32 entries) is emptied by the V-blank handler while a field
     * loads dozens of models that each queue a texture upload there. The
     * port reads instantly, so it raises those V-blanks itself: one for
     * every frame's worth of DS time the work in this frame adds up to.
     * The frame isn't shown; the next OS_Halt still ends it. */
    sWorkCycles += cycles;
    while (sWorkCycles >= NITRO_PORT_CYCLES_PER_FRAME) {
        uint64_t t0 = NitroPortPlatform_Ticks();

        sWorkCycles -= NITRO_PORT_CYCLES_PER_FRAME;
        StartVBlank();
        NitroPort_SpendVBlankTicks += NitroPortPlatform_Ticks() - t0;
        NitroPort_SpendVBlanks++;
    }
}

/* ----------------------------------------------------------- OS_Terminate */

/* Where the game called OS_Terminate from, for the report */
void *NitroPort_TerminateCaller;

__attribute__((weak, noreturn)) void NitroPort_Terminate(void)
{
    NitroPort_Log("[nitro] OS_Terminate: the game stopped itself");
    NitroPort_LogFlush();
    abort();
}

void OS_Terminate(void)
{
    /* The DS stops here for good (interrupts off, halted). The port tells
     * the main program, which reports it. */
    NitroPort_TerminateCaller = __builtin_return_address(0);
    (void)OS_DisableInterrupts();
    NitroPort_Terminate();
}

// NitroSDK's OS_Halt: the CPU sleeps until an interrupt. The port's halt
// finishes the frame and raises the V-blank; see NitroPort_Halt above.
void OS_Halt(void)
{
    NitroPort_Halt();
}

// The loop that OS_Terminate ends in: the DS halts for good. The port stops
// with a report, since a halted program can't be told from a hung one.
void OSi_TerminateCore(void)
{
    NitroPort_TerminateCaller = __builtin_return_address(0);
    NitroPort_Terminate();
}

/* ----------------------------------------------------- reset (os_reset.c) */
/* OS_InitReset, OS_IsResetOccurred and OS_ResetSystem are the SDK's
 * (lib/nitro/src/os/os_reset.c); only the part in ITCM, which restarts the
 * console, is missing. */

__attribute__((weak, noreturn)) void NitroPort_ResetSystem(u32 parameter)
{
    NitroPort_Log("[nitro] OS_ResetSystem(%lu): restarting isn't implemented yet",
                  (unsigned long)parameter);
    NitroPort_LogFlush();
    abort();
}

void OSi_DoResetSystem(void)
{
    NitroPort_ResetSystem(*(u32 *)HW_RESET_PARAMETER_BUF);
}

/* ---------------------------------------------- exceptions (os_exception.c) */
/* The DS's exception vectors are not there to set up on the 3DS: a crash is
 * the 3DS's to report. */

void OS_InitException(void)
{
}

/* ------------------------------------- CPU configuration (os_cache.c etc.) */
/* The DS's ARM946 has caches that must be flushed before DMA and the GPU
 * read memory, tightly-coupled memories, and a protection unit. The port's
 * "DMA" and "GPU" are ordinary code reading ordinary memory, so none of
 * this is needed. */

BOOL DC_Enable(void) { return TRUE; }
BOOL DC_Disable(void) { return TRUE; }
BOOL DC_Restore(BOOL enable) { (void)enable; return TRUE; }
void DC_InvalidateAll(void) {}
void DC_StoreAll(void) {}
void DC_FlushAll(void) {}
void DC_InvalidateRange(void *startAddr, u32 nBytes) { (void)startAddr; (void)nBytes; }
void DC_StoreRange(const void *startAddr, u32 nBytes) { (void)startAddr; (void)nBytes; }
void DC_FlushRange(const void *startAddr, u32 nBytes) { (void)startAddr; (void)nBytes; }
void DC_TouchRange(const void *startAddr, u32 nBytes) { (void)startAddr; (void)nBytes; }
void DC_LockdownRange(const void *startAddr, u32 nBytes) { (void)startAddr; (void)nBytes; }
void DC_UnlockdownAll(void) {}
void DC_Unlockdown(u32 num) { (void)num; }
void DC_WaitWriteBufferEmpty(void) {}

BOOL IC_Enable(void) { return TRUE; }
BOOL IC_Disable(void) { return TRUE; }
BOOL IC_Restore(BOOL enable) { (void)enable; return TRUE; }
void IC_InvalidateAll(void) {}
void IC_InvalidateRange(void *startAddr, u32 nBytes) { (void)startAddr; (void)nBytes; }
void IC_PrefetchRange(const void *startAddr, u32 nBytes) { (void)startAddr; (void)nBytes; }
void IC_LockdownRange(const void *startAddr, u32 nBytes) { (void)startAddr; (void)nBytes; }
void IC_UnlockdownAll(void) {}
void IC_Unlockdown(u32 num) { (void)num; }

