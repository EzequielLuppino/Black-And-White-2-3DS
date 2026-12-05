/*
 * Odds and ends the SDK expects from the DS toolchain or linker.
 */

#include <nitro.h>
#include <nitro_port.h>

#include <ctype.h>
#include <string.h>

/* SDK_REFER_SYMBOL: makes sure the linker keeps a symbol. Nothing to do. */
void OSi_ReferSymbol(void *symbol)
{
    (void)symbol;
}

/* Decompresses an overlay compressed backwards from its end (the DS stores
 * overlays this way). The port links all overlays into the program, so
 * nothing should call this; report it if something does. */
void MIi_UncompressBackward(void *bottom)
{
    (void)bottom;
    NITRO_PORT_UNIMPLEMENTED();
}

/* Metrowerks' built-in copy, which the game's Wi-Fi sources call by name */
void *__memcpy(void *dest, const void *src, unsigned long size)
{
    return memcpy(dest, src, size);
}

/* The symbols that the matching build's linker script draws as absolute
 * values. The SDK reads them as numbers (the overlay count, the stack sizes)
 * or as addresses, and the port's arenas map the addresses into its memory
 * (os_arena.c). */
__asm__(".globl OV290_BSS_END\n"
        ".set OV290_BSS_END, 0x021fd080\n");
__asm__(".globl ITCM_BSS_END\n"
        ".set ITCM_BSS_END, 0x01ff939c\n");
__asm__(".globl LTD_AUTOLOAD_0_TEXT_START\n"
        ".set LTD_AUTOLOAD_0_TEXT_START, 0x02700000\n");
__asm__(".globl LTD_AUTOLOAD_0_BSS_END\n"
        ".set LTD_AUTOLOAD_0_BSS_END, 0x0276dde0\n");
__asm__(".globl SDK_MAINEX_ARENA_LO\n"
        ".set SDK_MAINEX_ARENA_LO, 0x02400060\n");
__asm__(".globl __OVERLAY_COUNT\n"
        ".set __OVERLAY_COUNT, 344\n");
__asm__(".globl SDK_IRQ_STACKSIZE\n"
        ".set SDK_IRQ_STACKSIZE, 2048\n");
__asm__(".globl SDK_SYS_STACKSIZE\n"
        ".set SDK_SYS_STACKSIZE, 0\n");

/* CodeWarrior's runtime division that the game's own code calls by name
 * (include/system/aeabi.h declares it u64): the quotient in the low word and
 * the remainder in the high one, as its assembly returns them. A zero divisor
 * gives back the dividend and a zero remainder. */
u64 _u32_div_f(u32 dividend, u32 divisor)
{
    if (divisor == 0) {
        return dividend;
    }
    return (u64)(dividend / divisor) | ((u64)(dividend % divisor) << 32);
}

/* The DS's boot code loads the ROM's modules and calls this when it is done;
 * the port has no modules to load. mb_segment.c (download play) refers to it
 * as an address. */
void AutoloadCallback(void)
{
}

/* MSL's case-blind comparison, which extras_string.c's strnicmp calls; it is
 * in file_io.c there, a file the port leaves to the C library. */
int __msl_strnicmp(const char *str1, const char *str2, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        unsigned char c1 = (unsigned char)tolower((unsigned char)*str1++);
        unsigned char c2 = (unsigned char)tolower((unsigned char)*str2++);

        if (c1 < c2) {
            return -1;
        }
        if (c1 > c2) {
            return 1;
        }
        if (c1 == 0) {
            return 0;
        }
    }
    return 0;
}

/* The input recording's hooks (the program's debug harness defines them):
 * the game's input, once a game frame, when it reads the keys (src/gfl/
 * ui.c); a fixed random seed, and a clock that runs on game frames, while
 * recording or playing input, so that a replay goes as the recording did.
 * Without the harness: the real input, seed and clock. */
__attribute__((weak)) void NitroPort_GameFrameInput(void)
{
}

__attribute__((weak)) void NitroPort_ReplaySeed(u64 *seed)
{
    (void)seed;
}

__attribute__((weak)) int NitroPort_ReplayClock(long long *seconds)
{
    (void)seconds;
    return 0;
}
