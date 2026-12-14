/*
 * snd_bench: the sound mixer (port_sound_chip.c) on a made-up load,
 * NitroSound_Bench: 16 looping channels. On the PC it prints the output's
 * checksum for each format (a change to the mixer must leave them alone)
 * and the time; built bare (build_arm.sh) it's snd_entry for
 * ../gx3d_replay/arm_profile.py --entry snd_entry --r1 FORMAT --r2 FRAMES.
 */
#include <stdint.h>
#include <string.h>

#include <nitro_port_sound_chip.h>

static NitroSoundChip sChip;
static uint8_t sData[65536] __attribute__((aligned(4)));

static void fill(void)
{
    uint32_t x = 12345u, i;

    for (i = 0; i < sizeof(sData); i++) {
        x = x * 1664525u + 1013904223u;
        sData[i] = (uint8_t)(x >> 24);
    }
}

#ifdef SND_BENCH_BARE
/* (no heap here: the cache's from a fixed area, nothing given back) */
#include <stddef.h>
static unsigned char sHeap[4u << 20] __attribute__((aligned(8)));
static size_t sHeapUsed;
void *malloc(size_t n)
{
    void *p;

    n = (n + 7u) & ~(size_t)7u;
    if (sHeapUsed + n > sizeof(sHeap)) {
        return NULL;
    }
    p = &sHeap[sHeapUsed];
    sHeapUsed += n;
    return p;
}
void free(void *p)
{
    (void)p;
}
unsigned long snd_entry(unsigned long unused, unsigned long format, unsigned long frames, unsigned long interp)
{
    extern volatile int NitroSound_Fast;

    (void)unused;
    NitroSound_Fast = !(interp & 2u);   /* (interp's bit 1: the old way) */
    interp &= 1u;
    fill();
    return NitroSound_Bench(&sChip, (unsigned)format, sData, sizeof(sData), 16384u, (uint32_t)frames, (int)interp);
}
#else
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
int main(void)
{
    extern volatile int NitroSound_Fast;
    unsigned format;
    int interp;

    if (getenv("SND_OLD") != NULL) {
        NitroSound_Fast = 0;   /* (the old way, for the reference checksums) */
    }

    for (interp = 1; interp >= 0; interp--) {
        for (format = 0; format < 3; format++) {
            struct timespec a, b;
            uint32_t h;

            fill();
            clock_gettime(CLOCK_MONOTONIC, &a);
            h = NitroSound_Bench(&sChip, format | (getenv("SND_NOREWRITE") ? 16u : 0u), sData, sizeof(sData), 16384u, 16384u * 12u, interp);
            clock_gettime(CLOCK_MONOTONIC, &b);
            {
                extern uint32_t NitroSound_CacheStats[10];

                printf("format %u interpolate %d: checksum %08x, %.2f ms for 12 s of sound (cache: blocks %u from it, "
                       "%u not, %u fills)\n",
                       format, interp, (unsigned)h, (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6,
                       NitroSound_CacheStats[0], NitroSound_CacheStats[1], NitroSound_CacheStats[2]);
                memset(NitroSound_CacheStats, 0, sizeof(NitroSound_CacheStats));
            }
        }
    }
    return 0;
}
#endif
