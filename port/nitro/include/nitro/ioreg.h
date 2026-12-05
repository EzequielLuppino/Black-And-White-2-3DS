#ifndef NITRO_PORT_IOREG_H
#define NITRO_PORT_IOREG_H

/*
 * <nitro/ioreg.h>, the original NitroSDK's header of every I/O register.
 *
 * In this repository the registers are declared with the module they belong
 * to, so this forwards to the modules the port's code reads: the OS and
 * display registers, the maths coprocessor, the 2D and 3D engines, and the
 * memory and DMA registers.
 */
#include <nitro/hw.h>
#include <nitro/cp.h>
#include <nitro/gx.h>
#include <nitro/mi.h>

#endif // NITRO_PORT_IOREG_H
