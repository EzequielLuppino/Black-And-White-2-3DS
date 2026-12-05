// TwlSDK OS: OS_Init (os_init.c, the SDK's name for the module). Thumb code, with the one function that waits for the
// first line of the screen in ARM.
#include "nitro/card.h"
#include "nitro/ctrdg.h"
#include "nitro/mi.h"
#include "nitro/mic.h"
#include "nitro/os.h"
#include "nitro/pm.h"
#include "nitro/pxi.h"
#include "twl/scfg.h"
#if defined(SDK_PORT_3DS)
#include "nitro_port.h"
#define PORT_LOG(...) NitroPort_Log(__VA_ARGS__)
#else
#define PORT_LOG(...)
#endif

// clang-format off
#pragma thumb off

#if defined(SDK_PORT_3DS)
// The port's screen line counter is a register in its I/O block, which starts at 0
static void OSi_WaitVCount0(void) {
    u16 ime = reg_OS_IME;

    reg_OS_IME = 0;
    while (reg_GX_VCOUNT != 0) {
    }
    reg_OS_IME = ime;
}
#else
// TwlSDK's OSi_WaitVCount0, which is assembly there: waits for the screen's line counter to be 0, with the interrupts
// off (IME is stored from the register that holds its address, a value whose bit 0 is clear)
static asm void OSi_WaitVCount0(void) {
    mov ip, #0x4000000
    ldr r1, [ip, #0x208]
    str ip, [ip, #0x208]
@wait:
    ldrh r0, [ip, #6]
    cmp r0, #0
    bne @wait
    str r1, [ip, #0x208]
    bx lr
}
#endif
#pragma thumb on
// clang-format on

static void OSi_InitBody(void);

// NitroSDK's OS_Init, which only starts the function that does the work
void OS_Init(void) {
    OSi_InitBody();
}

// The work of OS_Init (the name is ours): starts the OS and the libraries that the SDK starts with it, in this order
static void OSi_InitBody(void) {
    PORT_LOG("[os] PXI_Init"); PXI_Init();
    PORT_LOG("[os] OS_InitArena"); OS_InitArena();
    PORT_LOG("[os] OS_InitLock"); OS_InitLock();
    PORT_LOG("[os] OS_InitArenaEx"); OS_InitArenaEx();
    PORT_LOG("[os] OS_InitIrqTable"); OS_InitIrqTable();
    PORT_LOG("[os] OS_SetIrqStackChecker"); OS_SetIrqStackChecker();
    PORT_LOG("[os] OS_InitException"); OS_InitException();
    PORT_LOG("[os] MI_Init"); MI_Init();
    PORT_LOG("[os] OS_InitVAlarm"); OS_InitVAlarm();
    PORT_LOG("[os] OSi_InitVramExclusive"); OSi_InitVramExclusive();
    PORT_LOG("[os] OS_InitThread"); OS_InitThread();
    PORT_LOG("[os] OS_InitReset"); OS_InitReset();
    PORT_LOG("[os] CTRDG_Init"); CTRDG_Init(); // the game's, which replaces the SDK's weak CTRDG_Init
    PORT_LOG("[os] CARD_Init"); CARD_Init();
    PORT_LOG("[os] MI_InitWramManager"); MI_InitWramManager(); // TwlSDK's shared WRAM manager, on a DSi
    PORT_LOG("[os] OS_IsRunOnTwl"); if (OS_IsRunOnTwl() == TRUE) {
        PORT_LOG("[os] SCFG_Init"); SCFG_Init(); // SCFG: sets the PXI callback for its tag
    }
    PORT_LOG("[os] PM_Init"); PM_Init();
    PORT_LOG("[os] OSi_WaitVCount0"); OSi_WaitVCount0();
    if (OS_IsRunOnTwl() == TRUE) {
        PORT_LOG("[os] OSi_InitPrevTitleId"); OSi_InitPrevTitleId();
    }
    PORT_LOG("[os] done");
}
