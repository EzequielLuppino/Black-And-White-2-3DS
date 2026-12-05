/*
 * The DS BIOS ("SVC" system calls), in C.
 *
 * On the DS these are routines in the console's boot ROM, reached with the
 * SWI instruction (pokeplatinum gets the entry points from libsyscall). The
 * 3DS has no DS BIOS in native mode, so here they are as plain functions,
 * following GBATEK's description of each call.
 */

#include <nitro.h>
#include <nitro_port.h>

void SVC_WaitByLoop(u32 count)
{
    /* A timing delay for DS hardware; nothing on the 3DS needs it. */
    (void)count;
}

/* CpuSet: bits 0-20 of the control word are the number of units, bit 24 =
 * fill with the first source unit instead of copying, bit 26 = 32-bit units
 * (else 16-bit). */
void SVC_CpuSet(const void *srcp, void *destp, u32 dmaCntData)
{
    u32 count = dmaCntData & 0x1FFFFF;
    BOOL fill = (dmaCntData & (1u << 24)) != 0;
    u32 i;

    if (dmaCntData & (1u << 26)) {
        const u32 *s = srcp;
        u32 *d = destp;
        for (i = 0; i < count; i++) {
            d[i] = fill ? s[0] : s[i];
        }
    } else {
        const u16 *s = srcp;
        u16 *d = destp;
        for (i = 0; i < count; i++) {
            d[i] = fill ? s[0] : s[i];
        }
    }
}

/* CpuFastSet: always 32-bit units, in blocks of 8 words (the count is rounded
 * up to a multiple of 8, as the BIOS does). */
void SVC_CpuSetFast(const void *srcp, void *destp, u32 dmaCntData)
{
    u32 count = ((dmaCntData & 0x1FFFFF) + 7) & ~7u;
    BOOL fill = (dmaCntData & (1u << 24)) != 0;
    const u32 *s = srcp;
    u32 *d = destp;
    u32 i;

    for (i = 0; i < count; i++) {
        d[i] = fill ? s[0] : s[i];
    }
}

/* UnpackBits: SourceNum units of SrcBit bits become DestBit bits each, with
 * DestOffset added to the values that are not zero (or to all of them when
 * OffsetZero is clear). Both strings are read and written a 32-bit word at a
 * time, least significant bit first. The game doesn't call this call; it is
 * here so the interface is complete. */
void SVC_UnpackBits(const void *srcp, void *destp, const MIUnpackBitsParam *paramp)
{
    const u32 *src = srcp;
    u32 *dest = destp;
    u32 srcPos = 0;
    u32 destPos = 0;
    u32 unit;

    for (unit = 0; unit < paramp->srcNum; unit++) {
        u32 value = 0;
        u32 bit;

        /* Read SrcBit bits, least significant bit first, from the source
         * words; the first unit starts at bit 0 of the first word. */
        for (bit = 0; bit < paramp->srcBitNum; bit++) {
            u32 at = srcPos + bit;
            if (src[at >> 5] & (1u << (at & 31))) {
                value |= 1u << bit;
            }
        }
        srcPos += paramp->srcBitNum;

        if (value != 0 || !paramp->destOffset0_on) {
            value += paramp->destOffset;
        }
        /* Write DestBit bits, least significant first, over the destination
         * words, which start zeroed. */
        for (bit = 0; bit < paramp->destBitNum; bit++) {
            u32 at = destPos + bit;
            if (value & (1u << bit)) {
                dest[at >> 5] |= 1u << (at & 31);
            }
        }
        destPos += paramp->destBitNum;
    }
}

void SVC_UncompressLZ8(const void *srcp, void *destp)
{
    MI_UncompressLZ8(srcp, destp);
}

/* RLUnComp: the header byte 0x30, then the decompressed size in three bytes,
 * least significant first, then blocks: a control byte whose top bit is set
 * for a run of (low 7 bits + 3) copies of the byte after it, and clear for
 * (low 7 bits + 1) bytes taken as they are. The size says where it ends. */
void SVC_UncompressRL8(const void *srcp, void *destp)
{
    const u8 *src = srcp;
    u8 *dest = destp;
    u32 size;

    if ((*src & 0xF0) != 0x30) {
        return;
    }
    src++;
    size = (u32)src[0] | ((u32)src[1] << 8) | ((u32)src[2] << 16);
    src += 3;

    while (size > 0) {
        u8 control = *src++;
        u32 count = control & 0x7F;

        if (control & 0x80) {
            u8 value = *src++;
            count += 3;
            if (count > size) {
                count = size;
            }
            while (count--) {
                *dest++ = value;
            }
        } else {
            count += 1;
            if (count > size) {
                count = size;
            }
            while (count--) {
                *dest++ = *src++;
            }
        }
        size -= count;
    }
}

s32 SVC_UncompressLZ16FromDevice(const void *srcp, void *destp, const void *paramp,
                                 const MIReadStreamCallbacks *callbacks)
{
    (void)srcp; (void)destp; (void)paramp; (void)callbacks;
    NITRO_PORT_UNIMPLEMENTED();
    return -1;
}

s32 SVC_UncompressRL16FromDevice(const void *srcp, void *destp, const void *paramp,
                                 const MIReadStreamCallbacks *callbacks)
{
    (void)srcp; (void)destp; (void)paramp; (void)callbacks;
    NITRO_PORT_UNIMPLEMENTED();
    return -1;
}

s32 SVC_UncompressHuffmanFromDevice(const void *srcp, void *destp, u8 *tableBufp,
                                    const MIReadStreamCallbacks *callbacks)
{
    (void)srcp; (void)destp; (void)tableBufp; (void)callbacks;
    NITRO_PORT_UNIMPLEMENTED();
    return -1;
}

/* CRC-16 with the reflected polynomial 0xA001 (the same CRC the DS uses for
 * cartridge headers), starting from `start`, over `size` bytes. */
u16 SVC_GetCRC16(u32 start, const void *datap, u32 size)
{
    const u8 *p = datap;
    u32 crc = start & 0xFFFF;
    u32 i;
    int bit;

    for (i = 0; i < size; i++) {
        crc ^= p[i];
        for (bit = 0; bit < 8; bit++) {
            crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : (crc >> 1);
        }
    }
    return (u16)crc;
}

BOOL SVC_IsMmemExpanded(void)
{
    return FALSE; /* retail DS: 4 MB */
}

s32 SVC_Div(s32 number, s32 denom)
{
    return denom ? number / denom : 0;
}

s32 SVC_DivRem(s32 number, s32 denom)
{
    return denom ? number % denom : number;
}

u16 SVC_Sqrt(u32 src)
{
    u32 result = 0;
    u32 bit = 1u << 30;

    while (bit > src) {
        bit >>= 2;
    }
    while (bit) {
        if (src >= result + bit) {
            src -= result + bit;
            result = (result >> 1) + bit;
        } else {
            result >>= 1;
        }
        bit >>= 2;
    }
    return (u16)result;
}

void SVC_Halt(void)
{
    OS_Halt();
}

void SVC_Sleep(void)
{
    NITRO_PORT_UNIMPLEMENTED();
}

void SVC_SetSoundBias(s32 stepLoops)
{
    (void)stepLoops; /* speaker bias: handled by the 3DS sound hardware */
}

void SVC_ResetSoundBias(s32 stepLoops)
{
    (void)stepLoops;
}
