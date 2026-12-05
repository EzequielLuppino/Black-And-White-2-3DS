#ifndef POKEBW2_TWL_SCFG_H
#define POKEBW2_TWL_SCFG_H

#include "types.h"
#if defined(SDK_PORT_3DS)
// HW_IOREG: the port keeps the I/O registers in ordinary memory
#include "nitro/hw.h"
#endif

// TwlSDK's SCFG library (libscfg): the DSi's system configuration registers, of which this build keeps the ARM9 clock
// switch and the PXI service that collects configuration data from the ARM7

// SCFG_CLK, the DSi's clock register: bit 0 doubles the ARM9's clock (the DS's 67.03 MHz to the DSi's 134.06 MHz),
// bit 1 runs the DSP, bit 2 the camera's interface and bit 8 the camera
#if defined(SDK_PORT_3DS)
#define reg_SCFG_CLK (*(vu16 *)(HW_IOREG + 0x04004))
#else
#define reg_SCFG_CLK (*(vu16 *)0x04004004)
#endif
#define SCFG_CLK_CPU_2X 0x0001
#define SCFG_CLK_DSP 0x0002
#define SCFG_CLK_CAMERA_INTERFACE 0x0004
#define SCFG_CLK_CAMERA 0x0100
// SCFG_RST: bit 0 takes the DSP out of its reset, which it is held in while the bit is low
#if defined(SDK_PORT_3DS)
#define reg_SCFG_RST (*(vu16 *)(HW_IOREG + 0x04006))
#else
#define reg_SCFG_RST (*(vu16 *)0x04004006)
#endif
#define SCFG_RST_DSP 0x0001

typedef enum SCFGCpuSpeed {
    SCFG_CPU_SPEED_1X = 0,
    SCFG_CPU_SPEED_2X = 1,
} SCFGCpuSpeed;

// Called with the ARM7's answer to the request that registered it: the 64 bits of data that it sent in four words, or
// a single 16-bit value in the low bits
typedef void (*SCFGCallback)(u64 response, void *arg);

// Takes the PXI words of the SCFG service
void SCFG_Init(void);
// Switches the ARM9 to the DS or the DSi clock, with the interrupts off
void SCFG_SetCpuSpeed(SCFGCpuSpeed speed);

// SCFGi_SwitchCpuSpeed, in ITCM (the last function of it): writes bit 0 of SCFG_CLK and waits for the clock to settle
void SCFGi_SwitchCpuSpeed(SCFGCpuSpeed speed);

#endif // POKEBW2_TWL_SCFG_H
