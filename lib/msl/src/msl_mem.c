// MSL C's mem.c: the memory functions of <string.h>, which copy and compare a byte at a time: memcpy, memmove, memset,
// memchr and memcmp. (The name is MSL's mem.c with the library's prefix, as pokediamond names its object.)
#include "types.h"
#include "mem_funcs.h"
#include <string.h>

#if defined(SDK_PORT_3DS)
// The port's copies. Everything the 3DS program links (the game, the SDKs, the
// port, newlib and libctru) calls these, and a byte a loop turn was the
// frame's biggest cost on the 3DS and in the emulator: four instructions a
// byte for every picture, scene and structure copied. Words (and blocks of
// eight, where the two ranges are 32 bytes apart or more) are read before
// they are written, so copying forward gives the byte loop's result whenever
// dst is not inside (src, src + n), and backward whenever src is not inside
// (dst, dst + n); there the byte loops stay, with the result the game's code
// may count on (a forward copy onto itself repeats a pattern).
typedef unsigned int PortWord __attribute__((may_alias));
typedef unsigned short PortHalf __attribute__((may_alias));
// (eight words copied as one structure: GCC moves it with ldm and stm)
typedef struct PortBlock {
    PortWord w[8];
} PortBlock;

__attribute__((optimize("no-tree-loop-distribute-patterns")))
static void PortCopyForward(unsigned char *d, const unsigned char *s, size_t n) {
    if (n >= 8 && (((unsigned long)d ^ (unsigned long)s) & 3) == 0) {
        while (((unsigned long)d & 3) != 0) {
            *d++ = *s++;
            n--;
        }
        {
            PortWord *dw = (PortWord *)d;
            const PortWord *sw = (const PortWord *)s;

            // (a block only where it can't overlap its own source: the
            // compiler's structure copy need not read all before writing)
            while (n >= 32 && (unsigned long)((const unsigned char *)sw - (unsigned char *)dw) >= 32) {
                *(PortBlock *)dw = *(const PortBlock *)sw;
                dw += 8;
                sw += 8;
                n -= 32;
            }
            while (n >= 4) {
                *dw++ = *sw++;
                n -= 4;
            }
            d = (unsigned char *)dw;
            s = (const unsigned char *)sw;
        }
    } else if (n >= 8 && (((unsigned long)d | (unsigned long)s) & 1) == 0) {
        PortHalf *dh = (PortHalf *)d;
        const PortHalf *sh = (const PortHalf *)s;

        while (n >= 8) {
            PortHalf a = sh[0], b = sh[1], c = sh[2], e = sh[3];

            dh[0] = a; dh[1] = b; dh[2] = c; dh[3] = e;
            dh += 4;
            sh += 4;
            n -= 8;
        }
        d = (unsigned char *)dh;
        s = (const unsigned char *)sh;
    }
    while (n != 0) {
        *d++ = *s++;
        n--;
    }
}

__attribute__((optimize("no-tree-loop-distribute-patterns")))
static void PortCopyBackward(unsigned char *d, const unsigned char *s, size_t n) {
    d += n;
    s += n;
    if (n >= 8 && (((unsigned long)d ^ (unsigned long)s) & 3) == 0) {
        while (((unsigned long)d & 3) != 0) {
            *--d = *--s;
            n--;
        }
        {
            PortWord *dw = (PortWord *)d;
            const PortWord *sw = (const PortWord *)s;

            while (n >= 32 && (unsigned long)((unsigned char *)dw - (const unsigned char *)sw) >= 32) {
                dw -= 8;
                sw -= 8;
                *(PortBlock *)dw = *(const PortBlock *)sw;
                n -= 32;
            }
            while (n >= 4) {
                *--dw = *--sw;
                n -= 4;
            }
            d = (unsigned char *)dw;
            s = (const unsigned char *)sw;
        }
    }
    while (n != 0) {
        *--d = *--s;
        n--;
    }
}

void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = dst;
    const unsigned char *s = src;

    if (d > s && d < s + n) {
        // (dst inside the source: the byte loop's own result)
        if (n != 0) {
            do {
                *d++ = *s++;
            } while (--n != 0);
        }
    } else {
        PortCopyForward(d, s, n);
    }
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    if ((const unsigned char *)src >= (unsigned char *)dst) {
        PortCopyForward(dst, src, n);
    } else {
        PortCopyBackward(dst, src, n);
    }
    return dst;
}
#else
void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = dst;
    const unsigned char *s = src;

    if (n != 0) {
        do {
            *d++ = *s++;
        } while (--n != 0);
    }
    return dst;
}

// Copies forward when src is not below dst, and backward from the ends otherwise, so that the ranges can overlap
void *memmove(void *dst, const void *src, size_t n) {
    const unsigned char *s;
    unsigned char *d;

    if (src >= dst) {
        s = src;
        d = dst;
        if (n != 0) {
            do {
                *d++ = *s++;
            } while (--n != 0);
        }
    } else {
        s = (const unsigned char *)src + n;
        d = (unsigned char *)dst + n;
        if (n != 0) {
            do {
                *--d = *--s;
            } while (--n != 0);
        }
    }
    return dst;
}

#endif

void *memset(void *dst, int c, size_t n) {
    __fill_mem(dst, c, n);
    return dst;
}

void *memchr(const void *s, int c, size_t n) {
    const unsigned char *p = s;
    unsigned char ch = c;

    if (n != 0) {
        do {
            if (*p++ == ch) {
                return (void *)(p - 1);
            }
        } while (--n != 0);
    }
    return NULL;
}

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *p = a;
    const unsigned char *q = b;

    if (n != 0) {
        do {
            if (*p++ != *q++) {
                return p[-1] < q[-1] ? -1 : 1;
            }
        } while (--n != 0);
    }
    return 0;
}
