// The LTD autoload half of TwlSDK's syscall_twl.o: BIOS SHA-1 calls and HMAC-SHA-1 built from them.
#include "nitro/mi.h"
#include "twl/syscall.h"

typedef struct {
    SVCSHA1Context sha1;
    u8 key[64];
    u32 keyLength;
} SVCHMACSHA1Context;

static void SVCi_CalcSHA1Core(void *digest, const void *input, u32 len);
static void SVCi_HMACSHA1InitCore(SVCHMACSHA1Context *context, const void *key, u32 keyLength);
static void SVCi_HMACSHA1UpdateCore(SVCHMACSHA1Context *context, const void *input, u32 len);
static void SVCi_HMACSHA1GetHashCore(SVCHMACSHA1Context *context, void *digest);

// clang-format off
// TwlSDK's section for the DSi-only code that the LTD autoload's .ltdmain holds
#pragma define_section LTDMAIN ".ltdmain" ".ltdmain.bss" ".ltdmain" abs32 RWX
// clang-format on
#pragma section LTDMAIN begin

#if defined(SDK_PORT_3DS)
// The port has no DSi BIOS: the SHA-1 calls are the standard algorithm over the context's layout, which is the BIOS's
// (RFC 3174's: the five words of the state, the 64-bit bit count, the 64-byte block, the block's byte count and the
// block function)
static void SVCi_SHA1BlockCore(SVCSHA1Context *context, const u8 *block, int num) {
    u32 w[80];
    u32 a = context->h0;
    u32 b = context->h1;
    u32 c = context->h2;
    u32 d = context->h3;
    u32 e = context->h4;
    int i;

    (void)num;
    for (i = 0; i < 16; i++) {
        w[i] = ((u32)block[i * 4] << 24) | ((u32)block[i * 4 + 1] << 16) | ((u32)block[i * 4 + 2] << 8) |
               block[i * 4 + 3];
    }
    for (i = 16; i < 80; i++) {
        u32 word = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];

        w[i] = (word << 1) | (word >> 31);
    }
    for (i = 0; i < 80; i++) {
        u32 f;
        u32 k;
        u32 temp;

        if (i < 20) {
            f = (b & c) | (~b & d);
            k = 0x5a827999;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ed9eba1;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8f1bbcdc;
        } else {
            f = b ^ c ^ d;
            k = 0xca62c1d6;
        }
        temp = ((a << 5) | (a >> 27)) + f + e + k + w[i];
        e = d;
        d = c;
        c = (b << 30) | (b >> 2);
        b = a;
        a = temp;
    }
    context->h0 += a;
    context->h1 += b;
    context->h2 += c;
    context->h3 += d;
    context->h4 += e;
}

// The BIOS's SHA-1 init: the state's four words, an empty bit count and block, and the block function
void SVCi_SHA1InitCore(SVCSHA1Context *context) {
    context->h0 = 0x67452301;
    context->h1 = 0xefcdab89;
    context->h2 = 0x98badcfe;
    context->h3 = 0x10325476;
    context->h4 = 0xc3d2e1f0;
    context->Nl = 0;
    context->Nh = 0;
    context->num = 0;
    context->sha_block = SVCi_SHA1BlockCore;
}

// The BIOS's SHA-1 update: adds the bytes to the bit count and the block, compressing each full block
void SVCi_SHA1UpdateCore(SVCSHA1Context *context, const void *input, u32 len) {
    const u8 *bytes = input;
    u32 num = (u32)context->num;
    u32 low = context->Nl + (len << 3);

    if (low < context->Nl) {
        context->Nh++;
    }
    context->Nh += len >> 29;
    context->Nl = low;
    while (len > 0) {
        u32 take = 64 - num;

        if (take > len) {
            take = len;
        }
        MI_CpuCopy8(bytes, (u8 *)context->data + num, take);
        num += take;
        bytes += take;
        len -= take;
        if (num == 64) {
            context->sha_block(context, (const u8 *)context->data, 64);
            num = 0;
        }
    }
    context->num = (int)num;
}

// The BIOS's SHA-1 get-hash: pads the block with the one bit and the bit count, then writes the state big-endian
void SVCi_SHA1GetHashCore(SVCSHA1Context *context, void *digest) {
    u8 *out = digest;
    u32 num = (u32)context->num;
    u32 low = context->Nl;
    u32 high = context->Nh;
    u32 state[5];
    int i;

    ((u8 *)context->data)[num++] = 0x80;
    if (num > 56) {
        while (num < 64) {
            ((u8 *)context->data)[num++] = 0;
        }
        context->sha_block(context, (const u8 *)context->data, 64);
        num = 0;
    }
    while (num < 56) {
        ((u8 *)context->data)[num++] = 0;
    }
    ((u8 *)context->data)[56] = (u8)(high >> 24);
    ((u8 *)context->data)[57] = (u8)(high >> 16);
    ((u8 *)context->data)[58] = (u8)(high >> 8);
    ((u8 *)context->data)[59] = (u8)high;
    ((u8 *)context->data)[60] = (u8)(low >> 24);
    ((u8 *)context->data)[61] = (u8)(low >> 16);
    ((u8 *)context->data)[62] = (u8)(low >> 8);
    ((u8 *)context->data)[63] = (u8)low;
    context->sha_block(context, (const u8 *)context->data, 64);
    state[0] = context->h0;
    state[1] = context->h1;
    state[2] = context->h2;
    state[3] = context->h3;
    state[4] = context->h4;
    for (i = 0; i < 20; i++) {
        out[i] = (u8)(state[i / 4] >> (24 - (i % 4) * 8));
    }
}

// The BIOS's one-shot SHA-1: init, update and get-hash
static void SVCi_CalcSHA1Core(void *digest, const void *input, u32 len) {
    SVCSHA1Context context;

    SVCi_SHA1InitCore(&context);
    SVCi_SHA1UpdateCore(&context, input, len);
    SVCi_SHA1GetHashCore(&context, digest);
}
#else
// clang-format off
// This BIOS entry point needs the SHA-1 init SVC instruction.
asm void SVCi_SHA1InitCore(SVCSHA1Context *context) {
    mov r3, #0x60
    add r3, r0
    mov r2, #0
    str r2, [r3]
    swi 0x24
    bx lr
}

// This BIOS entry point needs the SHA-1 update SVC instruction.
asm void SVCi_SHA1UpdateCore(SVCSHA1Context *context, const void *input, u32 len) {
    swi 0x25
    bx lr
}

// This BIOS entry point needs the SHA-1 final SVC instruction and its argument order.
asm void SVCi_SHA1GetHashCore(SVCSHA1Context *context, void *digest) {
    mov ip, r1
    mov r1, r0
    mov r0, ip
    swi 0x26
    bx lr
}

// This BIOS entry point needs the one-shot SHA-1 SVC instruction.
static asm void SVCi_CalcSHA1Core(void *digest, const void *input, u32 len) {
    swi 0x27
    bx lr
}
// clang-format on
#endif

#pragma thumb off

static void SVCi_HMACSHA1InitCore(SVCHMACSHA1Context *context, const void *key, u32 keyLength) {
    u8 pad[64];
    int i;

    if (context == NULL || (keyLength != 0 && key == NULL)) {
        return;
    }

    if (keyLength > sizeof(context->key)) {
        SVCi_CalcSHA1Core(context->key, key, keyLength);
        context->keyLength = 20;
    } else {
        MI_CpuCopy8(key, context->key, keyLength);
        context->keyLength = keyLength;
    }

    for (i = 0; i < context->keyLength; i++) {
        pad[i] = context->key[i] ^ 0x36;
    }
    for (; i < 64; i++) {
        pad[i] = 0x36;
    }

    SVCi_SHA1InitCore(&context->sha1);
    SVCi_SHA1UpdateCore(&context->sha1, pad, sizeof(pad));
}

static void SVCi_HMACSHA1UpdateCore(SVCHMACSHA1Context *context, const void *input, u32 len) {
    if (context != NULL && len != 0 && input != NULL) {
        SVCi_SHA1UpdateCore(&context->sha1, input, len);
    }
}

static void SVCi_HMACSHA1GetHashCore(SVCHMACSHA1Context *context, void *digest) {
    u8 pad[64];
    u8 innerHash[20];
    int i;

    if (context == NULL || digest == NULL) {
        return;
    }

    SVCi_SHA1GetHashCore(&context->sha1, innerHash);
    for (i = 0; i < context->keyLength; i++) {
        pad[i] = context->key[i] ^ 0x5c;
    }
    for (; i < 64; i++) {
        pad[i] = 0x5c;
    }

    SVCi_SHA1InitCore(&context->sha1);
    SVCi_SHA1UpdateCore(&context->sha1, pad, sizeof(pad));
    SVCi_SHA1UpdateCore(&context->sha1, innerHash, sizeof(innerHash));
    SVCi_SHA1GetHashCore(&context->sha1, digest);
}

void SVCi_CalcHMACSHA1Core(void *digest, const void *input, u32 len, const void *key, u32 keyLength) {
    SVCHMACSHA1Context context;

    if (digest == NULL) {
        return;
    }
    if (len != 0 && input == NULL) {
        return;
    }
    if (keyLength != 0 && key == NULL) {
        return;
    }

    SVCi_HMACSHA1InitCore(&context, key, keyLength);
    SVCi_HMACSHA1UpdateCore(&context, input, len);
    SVCi_HMACSHA1GetHashCore(&context, digest);
}

#pragma section LTDMAIN end
