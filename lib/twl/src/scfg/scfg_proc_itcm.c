// The ITCM part of TwlSDK's scfg_proc.c: switch the ARM9 clock, then wait for it to settle.
#include "twl/scfg.h"

// The settling delay is a fixed instruction loop; C eliminates an empty loop and a volatile counter adds memory
// accesses, so the SDK implements this hardware timing in assembly.
// clang-format off
#if defined(SDK_PORT_3DS)
// The port has no clock to switch: the register write is all that is left, and the delay is a volatile count so that
// the compiler keeps it
void SCFGi_SwitchCpuSpeed(SCFGCpuSpeed speed) {
    #if defined(SDK_PORT_3DS)
    vu16 *clock = (vu16 *)(HW_IOREG + 0x04004);
    #else
    vu16 *clock = (vu16 *)0x04004004;
    #endif
    volatile int delay;

    *clock = (u16)((*clock & ~1) | speed);
    for (delay = (speed == 0) ? 10 : 20; delay > 0; delay -= 4) {
    }
}
#else
asm void SCFGi_SwitchCpuSpeed(SCFGCpuSpeed speed) {
    #if defined(SDK_PORT_3DS)
    ldr r2, =(HW_IOREG + 0x04004)
    #else
    ldr r2, =0x04004004
    #endif
    ldrh r1, [r2]
    bic r1, r1, #1
    orr r1, r0, r1
    strh r1, [r2]
    cmp r0, #0
    moveq r0, #10
    movne r0, #20
@wait:
    subs r0, r0, #4
    bhs @wait
    bx lr
}
#endif
// clang-format on
