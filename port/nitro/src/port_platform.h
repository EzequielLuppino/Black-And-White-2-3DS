/*
 * What the port needs from the machine it runs on: threads, a way for one
 * thread to wake another, and a clock. Two implementations:
 *
 *   src/platform/host.c   the PC (POSIX threads), for the tests
 *   src/platform/3ds.c    the 3DS (libctru)
 *
 * The Makefile compiles the one for TARGET. Private to libnitro.
 */

#ifndef NITRO_PORT_PLATFORM_H_
#define NITRO_PORT_PLATFORM_H_

/* Plain C types only: the 3DS implementation includes libctru's headers,
 * whose u32 & co. would clash with NitroSDK's. */
#include <stdint.h>

/* A wake-up call between two threads: Post lets one Wait return. A Post
 * with nobody waiting is kept until the next Wait (a counting semaphore
 * that never goes above 1 in the way the port uses it). Created once and
 * never freed. */
typedef struct NitroPortSignal NitroPortSignal;

NitroPortSignal *NitroPortPlatform_NewSignal(void);
void NitroPortPlatform_Wait(NitroPortSignal *signal);
void NitroPortPlatform_Post(NitroPortSignal *signal);

/* Start a thread of the machine running entry(arg), with at least
 * stackSize bytes of stack. Returns 0 if it couldn't. The thread is
 * detached: it ends with NitroPortPlatform_ExitThread. */
int NitroPortPlatform_StartThread(void (*entry)(void *), void *arg, uint32_t stackSize);

/* End the calling thread (one started with NitroPortPlatform_StartThread). */
void NitroPortPlatform_ExitThread(void) __attribute__((noreturn));

#if defined(__3DS__)
/* Fibers: the 3DS plays the SDK's threads with these, all on the game's own
 * thread, as only one of them runs at a time (port_thread.c). A 3DS program
 * has 32 threads at most, and the Wi-Fi stack alone starts more than ten SDK
 * threads (2026-12-05). A new fiber runs entry(arg) on a stack of its own at
 * its first switch; entry must never return. */
#ifndef NITRO_PORT_FIBERS
#define NITRO_PORT_FIBERS 1
#endif
typedef struct NitroPortFiber NitroPortFiber;

/* The calling thread's own fiber (no stack of its own: the thread's) */
NitroPortFiber *NitroPortPlatform_ThreadFiber(void);
/* NULL if there's no memory for its stack */
NitroPortFiber *NitroPortPlatform_NewFiber(void (*entry)(void *), void *arg, uint32_t stackSize);
/* Saves the running fiber's registers in from and carries on with to */
void NitroPortPlatform_SwitchFiber(NitroPortFiber *from, NitroPortFiber *to);
/* Not the running one */
void NitroPortPlatform_FreeFiber(NitroPortFiber *fiber);
/* Its stack's ends (the top is the high address), for the stall detector */
void NitroPortPlatform_FiberStack(const NitroPortFiber *fiber, uintptr_t *top, uintptr_t *bottom);
#endif

/* A clock that only goes forward, in nanoseconds since some fixed point. */
uint64_t NitroPortPlatform_Nanoseconds(void);

/* A cheap clock for timing hot paths (one call is a single system call),
 * in units whose meaning is NitroPortPlatform_TicksToMs's: svcGetSystemTick
 * on the 3DS, nanoseconds on the PC. */
uint64_t NitroPortPlatform_Ticks(void);
double NitroPortPlatform_TicksToMs(uint64_t ticks);

/* The process's own CPU time, in NitroPortPlatform_Ticks's units: it
 * advances only while this process runs, so summing many short intervals
 * measures work, not the wall clock (a coarse emulator's tick reads
 * measure wall time and can't be summed). The engine's phase profiling. */
uint64_t NitroPortPlatform_WorkTicks(void);

/* Let other threads run for a while (at least the given microseconds),
 * including ones of lower priority on the same CPU core. */
void NitroPortPlatform_Sleep(uint32_t microseconds);

#endif
