/*
 * The port's platform layer on the 3DS (src/port_platform.h), with libctru.
 *
 * Every game thread becomes a 3DS thread at the same priority as the main
 * one, on the same CPU core. Only one of them runs game code at a time (the
 * others wait on their signal; see src/port_thread.c), so the 3DS
 * scheduler's choices don't matter.
 */

#include <3ds.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#include "../port_platform.h"

/* From nitro_port.h, which can't be included next to libctru's headers. */
void NitroPort_CrashHandlerHere(void);
void NitroPort_Log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

struct NitroPortSignal {
    LightSemaphore sem;
};

NitroPortSignal *NitroPortPlatform_NewSignal(void)
{
    NitroPortSignal *signal = calloc(1, sizeof(*signal));

    if (signal == NULL) {
        NitroPort_Log("[nitro] out of memory for a thread signal");
        svcBreak(USERBREAK_PANIC);
    }
    LightSemaphore_Init(&signal->sem, 0, 0x7FFF);
    return signal;
}

void NitroPortPlatform_Wait(NitroPortSignal *signal)
{
    LightSemaphore_Acquire(&signal->sem, 1);
}

void NitroPortPlatform_Post(NitroPortSignal *signal)
{
    LightSemaphore_Release(&signal->sem, 1);
}

/* ---------------------------------------------------------------- fibers */

struct NitroPortFiber {
    uint32_t *sp;            /* its saved stack pointer while switched away */
    void *stack;             /* NULL: a thread's own */
    uint32_t stackSize;
    void (*entry)(void *);
    void *arg;
};

/* (the switch, in ARM: AAPCS's callee-saved registers r4-r11, lr and d8-d15
 * pushed on the old stack, its stack pointer saved, the new one's loaded and
 * its registers popped. A new fiber's stack is laid out as if it had been
 * switched away from at FiberStart, with r4 its fiber and r5 FiberMain.) */
void NitroPort_FiberSwap(uint32_t **save, uint32_t *load);
void NitroPort_FiberStart(void);
__asm__(".arm\n"
        ".align 2\n"
        ".global NitroPort_FiberSwap\n"
        ".type NitroPort_FiberSwap, %function\n"
        "NitroPort_FiberSwap:\n"
        "    push {r4-r11, lr}\n"
        "    vpush {d8-d15}\n"
        "    str sp, [r0]\n"
        "    mov sp, r1\n"
        "    vpop {d8-d15}\n"
        "    pop {r4-r11, pc}\n"
        ".global NitroPort_FiberStart\n"
        ".type NitroPort_FiberStart, %function\n"
        "NitroPort_FiberStart:\n"
        "    mov r0, r4\n"
        "    blx r5\n"
        "    bkpt #0\n");

static void FiberMain(NitroPortFiber *fiber)
{
    fiber->entry(fiber->arg);
    NitroPort_Log("[nitro] a fiber's function came back");
    svcBreak(USERBREAK_PANIC);
}

NitroPortFiber *NitroPortPlatform_ThreadFiber(void)
{
    NitroPortFiber *fiber = calloc(1, sizeof(*fiber));

    if (fiber == NULL) {
        NitroPort_Log("[nitro] out of memory for a fiber");
        svcBreak(USERBREAK_PANIC);
    }
    return fiber;
}

NitroPortFiber *NitroPortPlatform_NewFiber(void (*entry)(void *), void *arg, uint32_t stackSize)
{
    NitroPortFiber *fiber = calloc(1, sizeof(*fiber));
    uint32_t *top;

    /* (as the threads had: the game's stacks were sized for the DS, and the
     * port's and GCC's code need more) */
    if (stackSize < 64 * 1024) {
        stackSize = 64 * 1024;
    }
    stackSize = (stackSize + 7u) & ~7u;
    if (fiber == NULL || (fiber->stack = memalign(8, stackSize)) == NULL) {
        free(fiber);
        return NULL;
    }
    fiber->stackSize = stackSize;
    fiber->entry = entry;
    fiber->arg = arg;
    top = (uint32_t *)((uint8_t *)fiber->stack + stackSize);
    /* d8-d15 (16 words), r4-r11 (8), lr: popped by the first switch to it */
    fiber->sp = top - 25;
    memset(fiber->sp, 0, 25 * sizeof(uint32_t));
    fiber->sp[16] = (uint32_t)(uintptr_t)fiber;      /* r4 */
    fiber->sp[17] = (uint32_t)(uintptr_t)FiberMain;  /* r5 */
    fiber->sp[24] = (uint32_t)(uintptr_t)NitroPort_FiberStart; /* lr: pc */
    return fiber;
}

void NitroPortPlatform_SwitchFiber(NitroPortFiber *from, NitroPortFiber *to)
{
    NitroPort_FiberSwap(&from->sp, to->sp);
}

void NitroPortPlatform_FreeFiber(NitroPortFiber *fiber)
{
    if (fiber != NULL) {
        free(fiber->stack);
        free(fiber);
    }
}

void NitroPortPlatform_FiberStack(const NitroPortFiber *fiber, uintptr_t *top, uintptr_t *bottom)
{
    *bottom = (uintptr_t)fiber->stack;
    *top = fiber->stack != NULL ? (uintptr_t)fiber->stack + fiber->stackSize : 0;
}

/* Every thread of the process: its id, priority and core, for finding what
 * uses the 3DS's 32 (the network's thread not starting, 2026-12-05) */
void NitroPort_ThreadCensus(const char *why)
{
    u32 ids[64];
    s32 count = 0, i;

    /* (a count past the array is nonsense: Azahar's, with ids of 0, flooded
     * the log, 2026-12-05) */
    if (R_FAILED(svcGetThreadList(&count, ids, 64, CUR_PROCESS_HANDLE)) || count < 0 || count > 64) {
        return;
    }
    {
        Handle limit;
        ResourceLimitType type = RESLIMIT_THREAD;
        s64 used = -1, most = -1;

        if (R_SUCCEEDED(svcGetResourceLimit(&limit, CUR_PROCESS_HANDLE))) {
            svcGetResourceLimitCurrentValues(&used, limit, &type, 1);
            svcGetResourceLimitLimitValues(&most, limit, &type, 1);
            svcCloseHandle(limit);
        }
        NitroPort_Log("[threads] %s: %ld threads alive; the limit counts %d of %d", why, (long)count, (int)used,
                      (int)most);
    }
    for (i = 0; i < count; i++) {
        Handle h;
        s32 prio = -1, core = -9;

        if (R_FAILED(svcOpenThread(&h, CUR_PROCESS_HANDLE, ids[i]))) {
            continue;
        }
        svcGetThreadPriority(&prio, h);
        svcGetThreadIdealProcessor(&core, h);
        svcCloseHandle(h);
        NitroPort_Log("[threads]   id %lu prio 0x%02lx core %ld", (unsigned long)ids[i], (unsigned long)prio, (long)core);
    }
}

/* The program can watch every new thread (to install its crash handler). */
__attribute__((weak)) void NitroPort_PlatformThreadStarted(void)
{
}

typedef struct {
    void (*entry)(void *);
    void *arg;               /* (the port's machine-thread slot) */
    uint32_t stackSize;
} StartInfo;

/* (port_thread.c: records the machine thread's stack bounds for the stall
 * detector's stack walk.) */
void NitroPort_NoteMachineStackBounds(void *slot, uintptr_t top, uintptr_t bottom);

static void ThreadMain(void *p)
{
    StartInfo info = *(StartInfo *)p;
    uintptr_t here = (uintptr_t)&p;
    uintptr_t top = (here + 0x1000u) & ~(uintptr_t)0xFFFu;
    uintptr_t bottom = top - info.stackSize;

    free(p);
    NitroPort_CrashHandlerHere();
    NitroPort_PlatformThreadStarted();
    NitroPort_NoteMachineStackBounds(info.arg, top, bottom);
    info.entry(info.arg);
    threadExit(0);
}

int NitroPortPlatform_StartThread(void (*entry)(void *), void *arg, uint32_t stackSize)
{
    StartInfo *info = malloc(sizeof(*info));
    s32 priority = 0x30;
    Thread thread;

    if (info == NULL) {
        return 0;
    }
    info->entry = entry;
    info->arg = arg;

    /* The game's stacks were sized for the DS (the card thread has 1 KB);
     * the port's own code and GCC's code need more. */
    if (stackSize < 64 * 1024) {
        stackSize = 64 * 1024;
    }
    info->stackSize = stackSize;
    svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
    thread = threadCreate(ThreadMain, info, stackSize, priority, -2, true);
    if (thread == NULL) {
        /* (the process's threads at their limit, or no memory for the
         * stack: threads the game ended, woken only to end, go a moment
         * later; waited for, up to a second. The title's load stopped the
         * game there, 2026-12-03) */
        int tries;

        for (tries = 1; thread == NULL && tries <= 500; tries++) {
            svcSleepThread(2000000LL);
            thread = threadCreate(ThreadMain, info, stackSize, priority, -2, true);
        }
        NitroPort_Log("[nitro] a thread started after %d tries%s", tries, thread == NULL ? ": not at all" : "");
        if (thread == NULL) {
            /* (the process's thread limit, against how many it has) */
            Handle limit;
            ResourceLimitType type = RESLIMIT_THREAD;
            s64 now = -1, most = -1;

            if (R_SUCCEEDED(svcGetResourceLimit(&limit, CUR_PROCESS_HANDLE))) {
                svcGetResourceLimitCurrentValues(&now, limit, &type, 1);
                svcGetResourceLimitLimitValues(&most, limit, &type, 1);
                svcCloseHandle(limit);
            }
            NitroPort_Log("[nitro] the process's threads: %d of at most %d", (int)now, (int)most);
        }
    }
    if (thread == NULL) {
        free(info);
        return 0;
    }
    return 1;
}

void NitroPortPlatform_ExitThread(void)
{
    threadExit(0);
}

uint64_t NitroPortPlatform_Nanoseconds(void)
{
    u64 ticks = svcGetSystemTick();

    /* Split so the multiplication can't overflow. */
    return (ticks / SYSCLOCK_ARM11) * 1000000000ULL +
           (ticks % SYSCLOCK_ARM11) * 1000000000ULL / SYSCLOCK_ARM11;
}

uint64_t NitroPortPlatform_Ticks(void)
{
    return svcGetSystemTick();
}

double NitroPortPlatform_TicksToMs(uint64_t ticks)
{
    return (double)ticks * (1000.0 / SYSCLOCK_ARM11);
}

void NitroPortPlatform_MacTail(unsigned char tail[3])
{
    u64 hash = 0;

    if (R_SUCCEEDED(cfguInit())) {
        /* (salted with the game's code: the hash, not the console's ID) */
        if (R_FAILED(CFGU_GenHashConsoleUnique(0x49524542, &hash))) {
            hash = 0;
        }
        cfguExit();
    }
    if (hash == 0) {
        tail[0] = 0x00;
        tail[1] = 0x00;
        tail[2] = 0x01;
        return;
    }
    tail[0] = (unsigned char)(hash >> 40);
    tail[1] = (unsigned char)(hash >> 48);
    tail[2] = (unsigned char)(hash >> 56);
}

void NitroPortPlatform_Sleep(uint32_t microseconds)
{
    /* (svcSleepThread(0) would only let threads of the same priority run) */
    svcSleepThread((s64)(microseconds ? microseconds : 1) * 1000);
}
