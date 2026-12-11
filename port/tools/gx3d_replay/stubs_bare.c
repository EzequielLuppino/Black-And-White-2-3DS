/* stubs.c for the bare ARM build (arm_profile.py): no log, no clock, no
 * environment, and the C library's few calls the engine makes. */
#include <stddef.h>
#include <stdint.h>

unsigned char NitroPort_IoReg[0x2000] __attribute__((aligned(4)));
/* (port_os.c's: the game's V-blanks, for NitroPort_Gx3dHalfRate, off here) */
volatile uint32_t NitroPort_VBlankSerial;

void NitroPort_Log(const char *fmt, ...)
{
    (void)fmt;
}

int NitroPort_SunShadows(void)
{
    return 0;
}

int NitroPort_FieldEffect(void)
{
    return 0;
}

uint64_t NitroPortPlatform_Nanoseconds(void)
{
    return 0;
}

uint64_t NitroPortPlatform_Ticks(void)
{
    return 0;
}

double NitroPortPlatform_TicksToMs(uint64_t ticks)
{
    return (double)ticks;
}

void NitroPortPlatform_Sleep(uint32_t microseconds)
{
    (void)microseconds;
}

char *getenv(const char *name)
{
    (void)name;
    return NULL;
}

/* (the heap: a bump allocator over a fixed area; nothing is freed back) */
static unsigned char sHeap[8u << 20] __attribute__((aligned(8)));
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

void *calloc(size_t a, size_t b)
{
    unsigned char *p = malloc(a * b);
    size_t i;

    if (p != NULL) {
        for (i = 0; i < a * b; i++) {
            p[i] = 0;
        }
    }
    return p;
}

void *realloc(void *old, size_t n)
{
    unsigned char *p = malloc(n);
    size_t i;

    if (p != NULL && old != NULL) {
        for (i = 0; i < n; i++) {
            p[i] = ((unsigned char *)old)[i];
        }
    }
    return p;
}

void free(void *p)
{
    (void)p;
}

/* (an engine without the second stage: the replay can still link) */
__attribute__((weak)) void NitroPort_Gx3dStartStageB(void (*wait)(void), void (*wake)(void))
{
    (void)wait;
    (void)wake;
}
