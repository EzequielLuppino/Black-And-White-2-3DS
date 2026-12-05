#ifndef NITRO_PORT_TYPES_H
#define NITRO_PORT_TYPES_H

/*
 * <nitro/types.h> for the port.
 *
 * The repository's NitroSDK is a decompilation and keeps the SDK's basic
 * types in the game's own include/types.h, which defines the same u8, u16,
 * u32, s8..., BOOL, TRUE and FALSE that the original <nitro/types.h> did.
 * The port's sources were written against the original header name, so this
 * one forwards to the game's.
 *
 * The parentheses matter: the game's header is reached through the include
 * path (-Iinclude), not relative to this file.
 */
#include <types.h>

#endif // NITRO_PORT_TYPES_H
