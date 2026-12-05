// NitroSDK's mi_swap.c: MI_SwapWord. The SDK wrote it in assembly, for the SWP instruction that C has no way to
// ask for.
#include "nitro/mi.h"

#if defined(SDK_PORT_3DS)
// The port runs one thread, so a plain load and store is the exchange the SWP instruction makes
u32 MI_SwapWord(u32 data, vu32 *destp) {
    u32 old = *destp;

    *destp = data;
    return old;
}
#else
// Stores data at destp and returns the word that was there, in one step. OSi_DoTryLockByWord uses it
// clang-format off
asm u32 MI_SwapWord(u32 data, vu32 *destp) {
    swp r0, r0, [r1]
    bx lr
}
// clang-format on
#endif
