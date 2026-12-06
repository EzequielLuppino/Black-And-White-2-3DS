/* A PC stand-in for the parts of libctru that net_3ds.c uses: for port/tools/net_host_test only. */
#pragma once
#include <pthread.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int32_t s32; typedef int64_t s64; typedef s32 Result; typedef u32 Handle;
#define R_FAILED(r) ((r) < 0)
#define CUR_THREAD_HANDLE 0xFFFF8000
typedef pthread_mutex_t LightLock;
static inline void LightLock_Init(LightLock *l) { pthread_mutex_init(l, 0); }
static inline void LightLock_Lock(LightLock *l) { pthread_mutex_lock(l); }
static inline void LightLock_Unlock(LightLock *l) { pthread_mutex_unlock(l); }
static inline int LightLock_TryLock(LightLock *l) { return pthread_mutex_trylock(l); }
typedef struct { pthread_mutex_t m; pthread_cond_t c; int s; } LightEvent;
#define RESET_ONESHOT 0
static inline void LightEvent_Init(LightEvent *e, int t) { (void)t; pthread_mutex_init(&e->m, 0); pthread_cond_init(&e->c, 0); e->s = 0; }
static inline void LightEvent_Signal(LightEvent *e) { pthread_mutex_lock(&e->m); e->s = 1; pthread_cond_signal(&e->c); pthread_mutex_unlock(&e->m); }
static inline int LightEvent_WaitTimeout(LightEvent *e, s64 ns) {
    struct timespec ts; int r = 0; clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ns / 1000000000; ts.tv_nsec += ns % 1000000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    pthread_mutex_lock(&e->m); while (!e->s && r == 0) r = pthread_cond_timedwait(&e->c, &e->m, &ts); e->s = 0; pthread_mutex_unlock(&e->m); return r != 0;
}
static inline u64 osGetTime(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (u64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; }
static inline u64 svcGetSystemTick(void) { return osGetTime() * 268111; }
typedef pthread_t *Thread;
static inline Thread threadCreate(void (*f)(void *), void *a, size_t st, int pr, int core, int det) {
    static pthread_t t; (void)st; (void)pr; (void)core; (void)det; pthread_create(&t, 0, (void *(*)(void *))f, a); return &t; }
static inline int threadJoin(Thread t, u64 ns) { (void)ns; return t ? pthread_join(*t, NULL) : 0; }
#define R_SUCCEEDED(r) ((r) >= 0)
#define CUR_PROCESS_HANDLE 0xFFFF8001
typedef int ResourceLimitType;
#define RESLIMIT_THREAD 2
static inline Result svcGetResourceLimit(Handle *h, Handle p) { (void)h; (void)p; return -1; }
static inline Result svcGetResourceLimitCurrentValues(s64 *v, Handle h, ResourceLimitType *t, int n) { (void)v; (void)h; (void)t; (void)n; return -1; }
static inline Result svcGetResourceLimitLimitValues(s64 *v, Handle h, ResourceLimitType *t, int n) { (void)v; (void)h; (void)t; (void)n; return -1; }
static inline Result svcCloseHandle(Handle h) { (void)h; return 0; }
static inline Result svcGetThreadPriority(s32 *p, Handle h) { (void)h; *p = 0x30; return 0; }
static inline Result socInit(u32 *c, u32 s) { (void)c; (void)s; return 0; }
static inline void aptSetSleepAllowed(int a) { (void)a; }
#define closesocket close
