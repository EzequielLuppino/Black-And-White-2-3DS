/*
 * The GPU's transfers checked before they're queued: the GPU writes to
 * physical memory, the system's and other programs' included, so one sent
 * to a wrong place or with a wrong size crashed the console at random
 * (a system module's memory corrupted; the C-Gear, 2026-12-05). Each
 * transfer's destination must lie in this program's linear heap or in
 * VRAM; one that doesn't is reported (who asked, where, how much) and left
 * out. Included after <3ds.h> by the files that queue transfers.
 */
#ifndef PORT_GSP_GUARD_H
#define PORT_GSP_GUARD_H

#include <3ds.h>

void NitroPort_Log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

extern u32 __ctru_linear_heap, __ctru_linear_heap_size;

static inline int PortGsp_DestOk(const void *p, u32 bytes, const char *what, int line)
{
    u32 a = (u32)p, e = a + bytes;
    u32 lin = __ctru_linear_heap, linEnd = __ctru_linear_heap + __ctru_linear_heap_size;

    if (bytes != 0 && e > a && ((a >= lin && e <= linEnd) || (a >= OS_VRAM_VADDR && e <= OS_VRAM_VADDR + OS_VRAM_SIZE))) {
        return 1;
    }
    {
        static int sReported;

        if (sReported++ < 32) {
            NitroPort_Log("[gsp] %s at line %d left out: %08lx+%lx is outside the linear heap %08lx-%08lx and VRAM", what, line,
                          (unsigned long)a, (unsigned long)bytes, (unsigned long)lin, (unsigned long)linEnd);
        }
    }
    return 0;
}

static inline u32 PortGsp_TransferBytes(u32 outdim, u32 flags)
{
    static const u8 kBpp[8] = { 4, 3, 2, 2, 2, 4, 4, 4 };

    return (outdim & 0xffffu) * (outdim >> 16) * kBpp[(flags >> 12) & 7u];
}

static inline Result PortGsp_DisplayTransfer(u32 *in, u32 indim, u32 *out, u32 outdim, u32 flags, int line)
{
    if (!PortGsp_DestOk(out, PortGsp_TransferBytes(outdim, flags), "a display transfer", line)) {
        return -1;
    }
    return GX_DisplayTransfer(in, indim, out, outdim, flags);
}

static inline Result PortGsp_TextureCopy(u32 *in, u32 indim, u32 *out, u32 outdim, u32 size, u32 flags, int line)
{
    if (!PortGsp_DestOk(out, size, "a texture copy", line)) {
        return -1;
    }
    return GX_TextureCopy(in, indim, out, outdim, size, flags);
}

static inline Result PortGsp_MemoryFill(u32 *a0, u32 v0, u32 *e0, u16 c0, u32 *a1, u32 v1, u32 *e1, u16 c1, int line)
{
    if (a0 != NULL && !PortGsp_DestOk(a0, (u32)((u8 *)e0 - (u8 *)a0), "a memory fill", line)) {
        return -1;
    }
    if (a1 != NULL && !PortGsp_DestOk(a1, (u32)((u8 *)e1 - (u8 *)a1), "a memory fill", line)) {
        a1 = NULL;
        v1 = 0;
        e1 = NULL;
        c1 = 0;
    }
    return GX_MemoryFill(a0, v0, e0, c0, a1, v1, e1, c1);
}

#define GX_DisplayTransfer(in, indim, out, outdim, flags) PortGsp_DisplayTransfer(in, indim, out, outdim, flags, __LINE__)
#define GX_TextureCopy(in, indim, out, outdim, size, flags) PortGsp_TextureCopy(in, indim, out, outdim, size, flags, __LINE__)
#define GX_MemoryFill(a0, v0, e0, c0, a1, v1, e1, c1) PortGsp_MemoryFill(a0, v0, e0, c0, a1, v1, e1, c1, __LINE__)

#endif
