#ifndef NITRO_PORT_MMAP_GLOBAL_H
#define NITRO_PORT_MMAP_GLOBAL_H

/*
 * <nitro/hw/ARM9/mmap_global.h>, the header the original NitroSDK kept the
 * DS's memory map in.
 *
 * This repository's NitroSDK is a decompilation: its memory map and register
 * definitions live in one header per module (nitro/hw.h, nitro/gx.h,
 * nitro/os.h...), and the port's code includes this path for the one
 * constant that has no other home. It forwards to the SDK's headers so that
 * a caller gets the map along with it.
 */
#include <nitro/hw.h>

#define HW_IOREG_SIZE 0x110000 // 0x04000000-0x0410ffff: the ARM9's registers, the ARM7's IPC and card ports

#endif // NITRO_PORT_MMAP_GLOBAL_H
