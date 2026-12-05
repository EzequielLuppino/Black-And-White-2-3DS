#ifndef POKEBW2_TYPES_H
#define POKEBW2_TYPES_H

typedef unsigned char u8;
typedef unsigned short u16;
#if defined(SDK_PORT_3DS)
// The port's compiler has 32-bit ints on the 3DS and on a 64-bit PC, where long is 8 bytes
typedef unsigned int u32;
typedef signed int s32;
#else
typedef unsigned long u32;
typedef signed long s32;
#endif
#if defined(SDK_PORT_3DS)
// The port: aligned to 4 bytes as on the DS (MWCC), where GCC's ARM ABI gives 8. With 8, the save's structs got
// padding the DS's don't have, which moved six blocks' checksums: the DS's saves and the port's didn't fit each
// other. The port converts its older saves (port_card.c)
typedef unsigned long long u64 __attribute__((aligned(4)));
#else
typedef unsigned long long u64;
#endif
typedef signed char s8;
typedef signed short s16;
#if defined(SDK_PORT_3DS)
typedef signed long long s64 __attribute__((aligned(4)));
#else
typedef signed long long s64;
#endif

typedef volatile u8 vu8;
typedef volatile u16 vu16;
typedef volatile u32 vu32;
typedef volatile s8 vs8;
typedef volatile s16 vs16;
typedef volatile s32 vs32;

typedef float f32;
typedef double f64;

// An address held as an integer, which a native port widens to the size of a pointer
#if defined(SDK_PORT_3DS)
typedef unsigned long uptr;
#else
typedef u32 uptr;
#endif

typedef int BOOL;
#define TRUE 1
#define FALSE 0

#define NULL ((void *)0)

#define NELEMS(array) (sizeof(array) / sizeof((array)[0]))

// NitroSDK's alignment attribute, as in `static u8 buffer[64] ATTRIBUTE_ALIGN(32);`
#define ATTRIBUTE_ALIGN(num) __attribute__((aligned(num)))

#if defined(SDK_PORT_3DS)
// CodeWarrior's sources call its built-in copy by name; GCC's is memcpy.
// Declared here because a header named string.h is the MSL one, and the
// files that use this don't include it.
void *__memcpy(void *dest, const void *src, unsigned long size);
#endif

#endif // POKEBW2_TYPES_H
