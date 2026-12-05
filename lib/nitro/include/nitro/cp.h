#ifndef POKEBW2_NITRO_CP_H
#define POKEBW2_NITRO_CP_H

#include "types.h"
#if defined(SDK_PORT_3DS)
// HW_IOREG: the port keeps the registers in ordinary memory
#include "nitro/hw.h"
#endif

// Snapshot of the divider and square-root hardware registers.
typedef struct {
    u64 div_numer;
    u64 div_denom;
    u64 sqrt;
    u16 div_mode;
    u16 sqrt_mode;
} CPContext;

// The divider and square root unit's registers
#if defined(SDK_PORT_3DS)
#define reg_CP_DIVCNT (*(vu16 *)(HW_IOREG + 0x00280))
#else
#define reg_CP_DIVCNT (*(vu16 *)0x04000280)
#endif
#if defined(SDK_PORT_3DS)
#define reg_CP_DIV_NUMER (*(volatile u64 *)(HW_IOREG + 0x00290))
#else
#define reg_CP_DIV_NUMER (*(volatile u64 *)0x04000290)
#endif
#if defined(SDK_PORT_3DS)
#define reg_CP_DIV_NUMER_L (*(vu32 *)(HW_IOREG + 0x00290))
#else
#define reg_CP_DIV_NUMER_L (*(vu32 *)0x04000290)
#endif
#if defined(SDK_PORT_3DS)
#define reg_CP_DIV_DENOM (*(volatile u64 *)(HW_IOREG + 0x00298))
#else
#define reg_CP_DIV_DENOM (*(volatile u64 *)0x04000298)
#endif
// Not volatile: FX_InvFx64c and FX_GetDivResultFx64c read the 64-bit result as plain memory, after the busy wait
#if defined(SDK_PORT_3DS)
#define reg_CP_DIV_RESULT (*(u64 *)(HW_IOREG + 0x002a0))
#else
#define reg_CP_DIV_RESULT (*(u64 *)0x040002a0)
#endif
#if defined(SDK_PORT_3DS)
#define reg_CP_DIV_RESULT_L (*(vu32 *)(HW_IOREG + 0x002a0))
#else
#define reg_CP_DIV_RESULT_L (*(vu32 *)0x040002a0)
#endif
#if defined(SDK_PORT_3DS)
#define reg_CP_DIVREM_RESULT (*(vu32 *)(HW_IOREG + 0x002a8))
#else
#define reg_CP_DIVREM_RESULT (*(vu32 *)0x040002a8)
#endif
#if defined(SDK_PORT_3DS)
#define reg_CP_SQRTCNT (*(vu16 *)(HW_IOREG + 0x002b0))
#else
#define reg_CP_SQRTCNT (*(vu16 *)0x040002b0)
#endif
#if defined(SDK_PORT_3DS)
#define reg_CP_SQRT_RESULT (*(vu32 *)(HW_IOREG + 0x002b4))
#else
#define reg_CP_SQRT_RESULT (*(vu32 *)0x040002b4)
#endif
#if defined(SDK_PORT_3DS)
#define reg_CP_SQRT_PARAM (*(volatile u64 *)(HW_IOREG + 0x002b8))
#else
#define reg_CP_SQRT_PARAM (*(volatile u64 *)0x040002b8)
#endif
#define REG_CP_BUSY_MASK 0x8000

// The divider's registers by address, which NitroSDK's divider inlines write and read through plain pointers
#if defined(SDK_PORT_3DS)
#define REG_DIV_NUMER_ADDR (HW_IOREG + 0x00290)
#else
#define REG_DIV_NUMER_ADDR 0x04000290
#endif
#if defined(SDK_PORT_3DS)
#define REG_DIV_DENOM_ADDR (HW_IOREG + 0x00298)
#else
#define REG_DIV_DENOM_ADDR 0x04000298
#endif
#if defined(SDK_PORT_3DS)
#define REG_DIV_RESULT_ADDR (HW_IOREG + 0x002a0)
#else
#define REG_DIV_RESULT_ADDR 0x040002a0
#endif
// The square root unit's, which its inlines use the same way
#if defined(SDK_PORT_3DS)
#define REG_SQRT_RESULT_ADDR (HW_IOREG + 0x002b4)
#else
#define REG_SQRT_RESULT_ADDR 0x040002b4
#endif
#if defined(SDK_PORT_3DS)
#define REG_SQRT_PARAM_ADDR (HW_IOREG + 0x002b8)
#else
#define REG_SQRT_PARAM_ADDR 0x040002b8
#endif

// The divider's modes: a 64-bit numerator over a 32-bit or a 64-bit denominator
#define CP_DIV_64_32BIT_MODE 1
#define CP_DIV_64_64BIT_MODE 2
// The square root unit's mode for a 64-bit parameter
#define CP_SQRT_64BIT_MODE 1

#if defined(SDK_PORT_3DS)
// The port has no divider or square root hardware: it computes the result
// when the operands are written (port/nitro/src/port_cp.c), so the "busy" bit
// is never set and a result is ready before the game reads it.
void CPi_PortUpdateDiv(void);
void CPi_PortUpdateSqrt(void);
#define CPi_PORT_DIV_WRITTEN() CPi_PortUpdateDiv()
#define CPi_PORT_SQRT_WRITTEN() CPi_PortUpdateSqrt()
#else
// On the DS the hardware works things out while the CPU runs on
#define CPi_PORT_DIV_WRITTEN() ((void)0)
#define CPi_PORT_SQRT_WRITTEN() ((void)0)
#endif

static inline void CP_SetDivImm64_32(u64 numer, u32 denom) {
    *(u64 *)REG_DIV_NUMER_ADDR = numer;
    *(u64 *)REG_DIV_DENOM_ADDR = denom;
    CPi_PORT_DIV_WRITTEN();
}

static inline void CP_SetDiv64_32(u64 numer, u32 denom) {
    reg_CP_DIVCNT = CP_DIV_64_32BIT_MODE;
    CP_SetDivImm64_32(numer, denom);
}

static inline void CP_SetDivImm64_64(u64 numer, u64 denom) {
    *(u64 *)REG_DIV_NUMER_ADDR = numer;
    *(u64 *)REG_DIV_DENOM_ADDR = denom;
    CPi_PORT_DIV_WRITTEN();
}

static inline void CP_SetDiv64_64(u64 numer, u64 denom) {
    reg_CP_DIVCNT = CP_DIV_64_64BIT_MODE;
    CP_SetDivImm64_64(numer, denom);
}

static inline s32 CP_IsDivBusy(void) {
    return reg_CP_DIVCNT & REG_CP_BUSY_MASK;
}

static inline void CP_WaitDiv(void) {
    while (CP_IsDivBusy()) {
    }
}

static inline s32 CP_GetDivResultImm32(void) {
    return (s32)(*(u32 *)REG_DIV_RESULT_ADDR);
}

static inline s32 CP_GetDivResult32(void) {
    CP_WaitDiv();
    return CP_GetDivResultImm32();
}

static inline s64 CP_GetDivResultImm64(void) {
    return *(s64 *)REG_DIV_RESULT_ADDR;
}

static inline s64 CP_GetDivResult64(void) {
    CP_WaitDiv();
    return CP_GetDivResultImm64();
}

static inline void CP_SetSqrtImm64(u64 param) {
    *(u64 *)REG_SQRT_PARAM_ADDR = param;
    CPi_PORT_SQRT_WRITTEN();
}

static inline void CP_SetSqrt64(u64 param) {
    reg_CP_SQRTCNT = CP_SQRT_64BIT_MODE;
    CP_SetSqrtImm64(param);
}

static inline s32 CP_IsSqrtBusy(void) {
    return reg_CP_SQRTCNT & REG_CP_BUSY_MASK;
}

static inline void CP_WaitSqrt(void) {
    while (CP_IsSqrtBusy()) {
    }
}

static inline u32 CP_GetSqrtResultImm32(void) {
    return *(u32 *)REG_SQRT_RESULT_ADDR;
}

static inline u32 CP_GetSqrtResult32(void) {
    CP_WaitSqrt();
    return CP_GetSqrtResultImm32();
}

void CP_SaveContext(CPContext *context);
void CPi_RestoreContext(const CPContext *context);

#endif // POKEBW2_NITRO_CP_H
