/* What the geometry engine needs from the rest of the port, for the replay
 * (gx3d_replay.c): the I/O registers, the log, a clock, and the field's
 * switches (off). */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

unsigned char NitroPort_IoReg[0x2000] __attribute__((aligned(4)));
int NitroPort_ReplayVerbose;
/* (port_os.c's: the game's V-blanks, for NitroPort_Gx3dHalfRate, off here) */
volatile uint32_t NitroPort_VBlankSerial;

void NitroPort_Log(const char *fmt, ...)
{
    va_list ap;

    if (!NitroPort_ReplayVerbose) {
        return;
    }
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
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
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

uint64_t NitroPortPlatform_Ticks(void)
{
    return NitroPortPlatform_Nanoseconds();
}

double NitroPortPlatform_TicksToMs(uint64_t ticks)
{
    return (double)ticks / 1e6;
}

void NitroPortPlatform_Sleep(uint32_t microseconds)
{
    (void)microseconds;
}

/* (an engine without the second stage: the replay can still link) */
__attribute__((weak)) void NitroPort_Gx3dStartStageB(void (*wait)(void), void (*wake)(void))
{
    (void)wait;
    (void)wake;
}
