// NitroSDK OS: the processor's interrupt state and waiting (os_system.c, as ntrtwl's reconstruction of NitroSDK has
// it). The functions that change the CPSR are assembly in the SDK, in ARM code; the others are Thumb.
#include "nitro/os.h"
#include "nitro/svc.h"
#include "twl/scfg.h"
#if defined(SDK_PORT_3DS)
#include "nitro_port.h"
#endif

#if defined(SDK_PORT_3DS)
static void OS_SpinWait(u32 cycles);
#else
static asm void OS_SpinWait(u32 cycles);
#endif
static u16 *sys_get_boot_indicator_ptr(void);

#pragma thumb off
#if defined(SDK_PORT_3DS)
// The port keeps the CPSR in a variable, since the 3DS's CPU has no DS CPSR to read and write
extern u32 OSi_PortCpsr;

// The port takes a pending interrupt where the DS's CPU would take it: as
// soon as its IRQ bit is clear while IME and IE/IF ask for one. The SDK
// replies to some requests (the ARM7 services) while IRQs are disabled and
// then waits for the callback, so the request has to run here.
static void OSi_PortTakePendingIrq(void) {
    if (!(OSi_PortCpsr & 0x80) && reg_OS_IME != 0 && (reg_OS_IE & reg_OS_IF) != 0) {
        NitroPort_RaiseIrq(0);
    }
}

OSIntrMode OS_EnableInterrupts(void) {
    u32 old = OSi_PortCpsr;

    OSi_PortCpsr = old & ~0x80;
    OSi_PortTakePendingIrq();
    return (OSIntrMode)(old & 0x80);
}

OSIntrMode OS_DisableInterrupts(void) {
    u32 old = OSi_PortCpsr;

    OSi_PortCpsr = old | 0x80;
    return (OSIntrMode)(old & 0x80);
}

OSIntrMode OS_RestoreInterrupts(OSIntrMode mask) {
    u32 old = OSi_PortCpsr;

    OSi_PortCpsr = (old & ~0x80) | (u32)mask;
    OSi_PortTakePendingIrq();
    return (OSIntrMode)(old & 0x80);
}

OSIntrMode OS_DisableInterrupts_IrqAndFiq(void) {
    u32 old = OSi_PortCpsr;

    OSi_PortCpsr = old | 0xc0;
    return (OSIntrMode)(old & 0xc0);
}

OSIntrMode OS_RestoreInterrupts_IrqAndFiq(OSIntrMode mask) {
    u32 old = OSi_PortCpsr;

    OSi_PortCpsr = (old & ~0xc0) | (u32)mask;
    return (OSIntrMode)(old & 0xc0);
}

OSIntrMode_Irq OS_GetCpsrIrq(void) {
    return (OSIntrMode_Irq)(OSi_PortCpsr & 0x80);
}

OSProcMode OS_GetProcMode(void) {
    return (OSProcMode)(OSi_PortCpsr & 0x1f);
}

// A timing delay for DS hardware; nothing on the 3DS needs it
static void OS_SpinWait(u32 cycles) {
    (void)cycles;
}
#else
// clang-format off
// NitroSDK's OS_EnableInterrupts, assembly in the SDK like every function here that reads or changes the CPSR: clears
// the IRQ bit and gives the one the CPSR had
asm OSIntrMode OS_EnableInterrupts(void) {
    mrs r0, cpsr
    bic r1, r0, #0x80
    msr cpsr_c, r1
    and r0, r0, #0x80
    bx lr
}

// NitroSDK's OS_DisableInterrupts, assembly in the SDK: sets the IRQ bit and gives the one the CPSR had
asm OSIntrMode OS_DisableInterrupts(void) {
    mrs r0, cpsr
    orr r1, r0, #0x80
    msr cpsr_c, r1
    and r0, r0, #0x80
    bx lr
}

// NitroSDK's OS_RestoreInterrupts, assembly in the SDK: sets the IRQ bit to mask and gives the one the CPSR had
asm OSIntrMode OS_RestoreInterrupts(OSIntrMode mask) {
    mrs r1, cpsr
    bic r2, r1, #0x80
    orr r2, r2, r0
    msr cpsr_c, r2
    and r0, r1, #0x80
    bx lr
}

// NitroSDK's OS_DisableInterrupts_IrqAndFiq, assembly in the SDK: OS_DisableInterrupts for both the IRQ and FIQ bits
asm OSIntrMode OS_DisableInterrupts_IrqAndFiq(void) {
    mrs r0, cpsr
    orr r1, r0, #0xc0
    msr cpsr_c, r1
    and r0, r0, #0xc0
    bx lr
}

// NitroSDK's OS_RestoreInterrupts_IrqAndFiq, assembly in the SDK: OS_RestoreInterrupts for both bits
asm OSIntrMode OS_RestoreInterrupts_IrqAndFiq(OSIntrMode mask) {
    mrs r1, cpsr
    bic r2, r1, #0xc0
    orr r2, r2, r0
    msr cpsr_c, r2
    and r0, r1, #0xc0
    bx lr
}

// NitroSDK's OS_GetCpsrIrq, assembly in the SDK: the IRQ bit of the CPSR
asm OSIntrMode_Irq OS_GetCpsrIrq(void) {
    mrs r0, cpsr
    and r0, r0, #0x80
    bx lr
}

// NitroSDK's OS_GetProcMode, assembly in the SDK: the processor's mode, from the CPSR
asm OSProcMode OS_GetProcMode(void) {
    mrs r0, cpsr
    and r0, r0, #0x1f
    bx lr
}

// NitroSDK's OS_SpinWait, assembly in the SDK: a loop of four CPU cycles per turn
static asm void OS_SpinWait(u32 cycles) {
@loop:
    subs r0, r0, #4
    bhs @loop
    bx lr
}
// clang-format on
#endif
#pragma thumb on

// TwlSDK's OS_SpinWaitSysCycles: waits for some cycles of the system clock. The ARM9 runs at twice its rate, or at four
// times with the speed bit of SCFG_CLK set (the DSi's 134 MHz), and 16 of its cycles are the cost of the call
void OS_SpinWaitSysCycles(u32 cycles) {
#if defined(SDK_PORT_3DS)
    /* The stall watchdog: note where the spin came from. */
    NitroPort_SpinNotePC(__builtin_return_address(0));
#endif
    cycles <<= ((reg_SCFG_CLK & SCFG_CLK_CPU_2X) == 1) ? 2 : 1;
    if (cycles > 16) {
        OS_SpinWait(cycles - 16);
    }
}

// NitroSDK's OS_WaitInterrupt: waits for one of the interrupts, after forgetting the ones that happened if clear is
// set. It halts the CPU with IME on, and lets the IRQ through for a moment every time the CPU wakes
void OS_WaitInterrupt(BOOL clear, OSIrqMask interrupts) {
    OSIntrMode irq = OS_DisableInterrupts();
    BOOL ime = OS_EnableIrq();

    if (clear) {
        *(vu32 *)HW_INTR_CHECK_BUF &= ~interrupts;
    }
    while (!(*(vu32 *)HW_INTR_CHECK_BUF & interrupts)) {
        OS_Halt();
        OS_EnableInterrupts();
        OS_DisableInterrupts();
    }
    *(vu32 *)HW_INTR_CHECK_BUF &= ~interrupts;
    OS_RestoreIrq(ime);
    OS_RestoreInterrupts(irq);
}

// NitroSDK's OS_WaitVBlankIntr
void OS_WaitVBlankIntr(void) {
    SVC_WaitByLoop(1);
    OS_WaitIrq(TRUE, OS_IE_V_BLANK);
}

// NitroSDK's OS_GetBootType, and the address that it reads
u32 OS_GetBootType(void) {
    return *sys_get_boot_indicator_ptr();
}

static u16 *sys_get_boot_indicator_ptr(void) {
    return (u16 *)HW_BOOT_CHECK_INFO_BUF;
}
