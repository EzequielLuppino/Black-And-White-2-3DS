// NitroSDK libmath's leading zero count and population count, which are in the SDK's math.c, as ntrtwl's
// reconstruction of NitroSDK has it.
// The split from math_md5.c is certain (the first two functions of libmath, in front of the MD5 code).
#include "nitro/math.h"

#if defined(SDK_PORT_3DS)
// The port's MATH_CountLeadingZeros is GCC's builtin, with 32 for 0 as the DS's CLZ gives
u32 MATH_CountLeadingZerosFunc(u32 x) {
    return MATH_CountLeadingZeros(x);
}
#else
// The SDK wrote this in assembly: a CLZ and a return, in ARM, for Thumb code to call.
#pragma thumb off
// clang-format off
asm u32 MATH_CountLeadingZerosFunc(u32 x) {
    clz r0, r0
    bx lr
}

// clang-format on
#pragma thumb on
#endif

u8 MATH_CountPopulation(u32 x) {
    x = x - ((x >> 1) & 0x55555555);
    x = (x & 0x33333333) + ((x >> 2) & 0x33333333);
    x = (x + (x >> 4)) & 0x0f0f0f0f;
    x = x + (x >> 8);
    x = x + (x >> 16);
    return (u8)x;
}
