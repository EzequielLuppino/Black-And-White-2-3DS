/*
 * The DS's sound channels played by the 3DS's DSP (an Old 3DS).
 *
 * The CPU mixer (port_sound_chip.c) was 6.5-12 ms a frame of core 1 as an
 * Old 3DS, nearly all of it ADPCM channels (2026-12-14). Here each of the
 * DS's 16 channels is an ndsp voice of its own (ndsp channels 1-16), with
 * its rate from the channel's timer and its left/right mix from its volume,
 * shift, pan and the master volume, as the CPU mixer works them out:
 *
 *   - sampled sounds from a cache of their samples in linear memory (the
 *     DSP reads only that): PCM8 and PCM16 copied, ADPCM decoded once as
 *     the DS decodes it (its loop part repeats the same samples, as the DS
 *     restores the decoder at the loop start). Checked against the game's
 *     bytes at every key-on: a cry's buffer, reused, is copied again;
 *   - a looping sound queued as two buffers, the part before the loop and
 *     the loop, looping;
 *   - the PSG's squares and noise from tables of their waves;
 *   - a one-shot sound's end switches its channel off in the registers, as
 *     the DS does, for the driver to see.
 *
 * Streams (a looping channel the game drives itself, rewriting its ring:
 * NNS_SndStrm, the title's music) and anything the DSP can't take stay on
 * the CPU mixer, mixed tick by tick into ndsp channel 0 as before.
 *
 * The driver's clock is the DSP's frames (ndspSetCallback): a DS sound tick
 * (2728 x 64 bus cycles) is exactly 170.5 of the DSP's samples (16756991 /
 * 512 a second), so the voices' changes reach the DSP when the ticks that
 * made them were due, and channel 0's stream keeps step with them.
 *
 * Not the DS's sound bit for bit: the DSP's own resampling and volume
 * steps, and its changes applied at its 160-sample frames. Judged by ear.
 */
#include <3ds.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#include <nitro_port_sound_chip.h>

#include "port_sound_dsp.h"

void NitroPort_Log(const char *format, ...);
/* (port_snd.c's, as nitro_port.h declares them: that header wants the SDK's) */
size_t NitroPort_SoundStep(int16_t *stereo, size_t capacity, int *ticked,
                           void (*sync)(struct NitroSoundChip *, void *), void *arg);
uint32_t NitroPort_SoundLockedChannels(void);

#define FIRST_ID 1   /* (the ndsp channel of the DS's channel 0) */
#define SOUND_CLOCK 16756991.0f
/* (the DSP's frame: 160 of its samples; a sound tick: 170.5 of them; both
 * counted in halves) */
#define FRAME_HALVES 320u
#define TICK_HALVES 341u

static uint32_t reg32(unsigned offset)
{
    const volatile uint8_t *r = NitroPort_SoundRegisters + offset;

    return (uint32_t)r[0] | ((uint32_t)r[1] << 8) | ((uint32_t)r[2] << 16) | ((uint32_t)r[3] << 24);
}
static uint16_t reg16(unsigned offset)
{
    const volatile uint8_t *r = NitroPort_SoundRegisters + offset;

    return (uint16_t)(r[0] | (r[1] << 8));
}

/* ------------------------------------------------------------ the samples */

#define CACHE_SLOTS 256
#define CACHE_BUDGET (2560u * 1024u)   /* (linear memory: ~5.6 MB of it free in the game, 2026-12-16) */
/* (and never below this much linear memory left for the 3D: a launch with
 * less memory, 22.9 MB of it linear, had 12 KB left, the 3D's thread twice
 * as slow and the title at 15 frames a second, 2026-12-16) */
#define LINEAR_RESERVE (2048u * 1024u)
typedef struct Sample {
    uint32_t source, nBytes;   /* (the key: the game's address and bytes) */
    uint32_t format;
    void *data;                /* linear: PCM8 bytes, or PCM16 */
    uint32_t nSamples;
    uint8_t *raw;              /* ADPCM: the game's bytes, to check against */
    uint32_t cost;             /* (bytes counted against the budget) */
    uint32_t lastUse;
    uint32_t releasedAt;       /* (the DSP frame its last voice stopped at) */
    int users;
    int stale;                 /* (the game's bytes changed: kept until its voices stop) */
} Sample;
static Sample sCache[CACHE_SLOTS];
static uint32_t sCacheBytes, sCacheClock;

static volatile uint32_t sDspFrames;
static LightEvent sFrameEvent;

/* (the [snddsp] line) */
static uint32_t sLowLinear;
static uint32_t sHits, sFills, sRefills, sFails, sStarts, sCpuStarts, sEnds, sClamped, sCheckedKb, sDropped;
static uint64_t sSyncTicks;
static uint32_t sSyncs;

static const uint16_t kStep[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31,
    34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371,
    408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166,
    1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024,
    3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845,
    8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818,
    18500, 20350, 22385, 24623, 27086, 29794, 32767
};
static const int8_t kIndexDelta[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };

/* (as port_sound_chip.c's adpcm_step, sample by sample) */
static void decode_adpcm(const uint8_t *bytes, uint32_t nSamples, int16_t *out)
{
    int32_t predictor = (int16_t)(bytes[0] | (bytes[1] << 8));
    int32_t index = bytes[2] <= 88 ? bytes[2] : 88;
    uint32_t j;

    out[0] = (int16_t)predictor;
    for (j = 1; j < nSamples; j++) {
        uint8_t byte = bytes[4u + (j - 1u) / 2u];
        unsigned nibble = ((j - 1u) & 1u) ? byte >> 4 : byte & 15u;
        int32_t step = kStep[index];
        int32_t change = step >> 3;

        if (nibble & 1u) change += step >> 2;
        if (nibble & 2u) change += step >> 1;
        if (nibble & 4u) change += step;
        predictor += (nibble & 8u) ? -change : change;
        predictor = predictor < -32768 ? -32768 : predictor > 32767 ? 32767 : predictor;
        index += kIndexDelta[nibble & 7u];
        index = index < 0 ? 0 : index > 88 ? 88 : index;
        out[j] = (int16_t)predictor;
    }
}

/* (word by word: the sources are word-aligned, as the DS's SAD is) */
static int same_words(const void *a, const void *b, uint32_t bytes)
{
    const uint32_t *x = a, *y = b;
    uint32_t i, d = 0;

    for (i = 0; i < bytes / 4u; i++) {
        d |= x[i] ^ y[i];
        if ((i & 63u) == 63u && d) {
            return 0;
        }
    }
    return d == 0;
}

static void sample_free(Sample *e)
{
    if (e->data != NULL) {
        linearFree(e->data);
    }
    free(e->raw);
    sCacheBytes -= e->cost;
    memset(e, 0, sizeof(*e));
}

/* (no voice on it for 3 of the DSP's frames: it may still be reading one
 * just stopped) */
static int sample_evictable(const Sample *e)
{
    return e->data != NULL && e->users == 0 && sDspFrames - e->releasedAt >= 3u;
}

/* The least recently used one dropped; 0 if none can be. */
static int evict_one(void)
{
    Sample *lru = NULL;
    unsigned k;

    for (k = 0; k < CACHE_SLOTS; k++) {
        Sample *e = &sCache[k];

        if (sample_evictable(e) && (lru == NULL || e->stale > lru->stale ||
                                    (e->stale == lru->stale && e->lastUse < lru->lastUse))) {
            lru = e;
        }
    }
    if (lru == NULL) {
        return 0;
    }
    sample_free(lru);
    sDropped++;
    return 1;
}

static Sample *sample_fill(uint32_t source, uint32_t nBytes, uint32_t format, uint32_t nSamples)
{
    uint32_t dataBytes = format == 2u ? nSamples * 2u : nBytes;
    uint32_t cost = dataBytes + (format == 2u ? nBytes : 0u);
    Sample *e = NULL;
    unsigned k;

    if (cost > CACHE_BUDGET) {
        return NULL;
    }
    while (sCacheBytes + cost > CACHE_BUDGET) {
        if (!evict_one()) {
            return NULL;
        }
    }
    for (;;) {
        for (k = 0; k < CACHE_SLOTS && e == NULL; k++) {
            if (sCache[k].data == NULL) {
                e = &sCache[k];
            }
        }
        if (e != NULL || !evict_one()) {
            break;
        }
    }
    if (e == NULL) {
        return NULL;
    }
    while (linearSpaceFree() < LINEAR_RESERVE + dataBytes) {
        if (!evict_one()) {
            sLowLinear++;
            return NULL;
        }
    }
    for (;;) {
        e->data = linearAlloc(dataBytes);
        if (e->data != NULL || !evict_one()) {
            break;
        }
    }
    if (e->data == NULL) {
        return NULL;
    }
    if (format == 2u) {
        e->raw = malloc(nBytes);
        if (e->raw == NULL) {
            linearFree(e->data);
            e->data = NULL;
            return NULL;
        }
        memcpy(e->raw, (const void *)source, nBytes);
        decode_adpcm(e->raw, nSamples, e->data);
    } else {
        memcpy(e->data, (const void *)source, nBytes);
    }
    DSP_FlushDataCache(e->data, dataBytes);
    e->source = source;
    e->nBytes = nBytes;
    e->format = format;
    e->nSamples = nSamples;
    e->cost = cost;
    e->lastUse = ++sCacheClock;
    e->users = 0;
    e->stale = 0;
    sCacheBytes += cost;
    sFills++;
    return e;
}

/* The sample as the game's bytes are now: from the cache, or made. */
static Sample *sample_get(uint32_t source, uint32_t nBytes, uint32_t format, uint32_t nSamples)
{
    unsigned k;

    for (k = 0; k < CACHE_SLOTS; k++) {
        Sample *e = &sCache[k];

        if (e->data != NULL && !e->stale && e->source == source && e->nBytes == nBytes && e->format == format) {
            sCheckedKb += nBytes;
            if (same_words((const void *)source, format == 2u ? (const void *)e->raw : e->data, nBytes)) {
                e->lastUse = ++sCacheClock;
                sHits++;
                return e;
            }
            /* (written again: a new one; this one kept while it plays) */
            sRefills++;
            if (e->users == 0 && sDspFrames - e->releasedAt >= 3u) {
                sample_free(e);
            } else {
                e->stale = 1;
            }
            break;
        }
    }
    return sample_fill(source, nBytes, format, nSamples);
}

/* ------------------------------------------------------------- the voices */

#define SQUARE_PERIODS 64   /* (8 samples a period; a longer buffer than one period for the DSP's looping) */
static int16_t *sSquare[8];
static int16_t *sNoise;
#define NOISE_SAMPLES 32767u

typedef struct Voice {
    int on;           /* a sound queued on the DSP */
    int cpu;          /* the sound on the CPU mixer instead */
    int oneShot;
    Sample *sample;   /* (NULL for the PSG) */
    uint32_t sad, pnt, len, kind;   /* what it was started from (kind: the format, repeat and duty bits) */
    uint32_t timer;   /* (0x10000: not set) */
    uint32_t mixKey;  /* (~0: not set) */
    ndspWaveBuf wb[2][2];
    int set, nwb;
} Voice;
static Voice sVoice[NITRO_SOUND_CHANNEL_COUNT];
static int sOn;

static void voice_stop(Voice *v, int id)
{
    ndspChnWaveBufClear(id);
    if (v->sample != NULL) {
        v->sample->users--;
        v->sample->releasedAt = sDspFrames;
        v->sample = NULL;
    }
    v->on = 0;
}

static uint32_t total_samples(unsigned format, uint32_t bytes)
{
    if (format == 0u) return bytes;
    if (format == 1u) return bytes / 2u;
    return bytes >= 4u ? 1u + (bytes - 4u) * 2u : 0u;
}

/* The channel's sound on the DSP; 0 if it goes to the CPU mixer. */
static int voice_start(Voice *v, unsigned ch, uint32_t ctrl, uint32_t locked)
{
    unsigned base = 0x400u + ch * 16u, format = (ctrl >> 29) & 3u, repeat = (ctrl >> 27) & 3u;
    int id = FIRST_ID + (int)ch;
    ndspWaveBuf *w;
    const void *data;
    uint32_t nSamples, loopAt, bps;
    int looping;

    v->sad = reg32(base + 4u);
    v->pnt = reg16(base + 10u);
    v->len = reg32(base + 12u) & 0x3fffffu;
    v->kind = ctrl & 0x7F000000u;
    v->timer = 0x10000u;
    v->mixKey = ~0u;
    if (format == 3u) {
        if (ch < 8u) {
            return 0;   /* (silent on the DS: the CPU mixer's) */
        }
        data = ch >= 14u ? (const void *)sNoise : (const void *)sSquare[(ctrl >> 24) & 7u];
        nSamples = ch >= 14u ? NOISE_SAMPLES : 8u * SQUARE_PERIODS;
        loopAt = 0;
        looping = 1;
        bps = 2;
        v->sample = NULL;
        ndspChnSetFormat(id, NDSP_FORMAT_MONO_PCM16);
    } else {
        uint32_t startByte = v->pnt * 4u, endByte = startByte + v->len * 4u;
        Sample *s;

        nSamples = total_samples(format, endByte);
        loopAt = total_samples(format, startByte);
        if (format == 2u && startByte < 4u) {
            loopAt = 0;
        }
        looping = repeat == 1u && loopAt < nSamples;
        if (v->sad == 0u || nSamples == 0u || (format == 2u && nSamples < 2u)) {
            return 0;
        }
        if (looping && (locked & (1u << ch))) {
            return 0;   /* (a stream: its ring rewritten as it plays) */
        }
        s = sample_get(v->sad, endByte, format, nSamples);
        if (s == NULL) {
            sFails++;
            return 0;
        }
        s->users++;
        v->sample = s;
        data = s->data;
        bps = format == 0u ? 1u : 2u;
        ndspChnSetFormat(id, format == 0u ? NDSP_FORMAT_MONO_PCM8 : NDSP_FORMAT_MONO_PCM16);
    }
    /* (the other set: the one before may still be on the DSP's list) */
    v->set ^= 1;
    w = v->wb[v->set];
    memset(w, 0, sizeof(v->wb[0]));
    if (looping && loopAt > 0u) {
        w[0].data_vaddr = data;
        w[0].nsamples = loopAt;
        w[1].data_vaddr = (const uint8_t *)data + loopAt * bps;
        w[1].nsamples = nSamples - loopAt;
        w[1].looping = true;
        v->nwb = 2;
    } else {
        w[0].data_vaddr = data;
        w[0].nsamples = nSamples;
        w[0].looping = looping;
        v->nwb = 1;
    }
    v->oneShot = !looping;
    ndspChnWaveBufAdd(id, &w[0]);
    if (v->nwb == 2) {
        ndspChnWaveBufAdd(id, &w[1]);
    }
    v->on = 1;
    sStarts++;
    return 1;
}

/* (NitroPort_SoundStep's, after each tick, under the driver's lock) The
 * DSP's voices made to follow the registers. */
static void dsp_sync(NitroSoundChip *chip, void *arg)
{
    u64 t0 = svcGetSystemTick();
    uint32_t keyOns = chip->keyOns, locked = NitroPort_SoundLockedChannels(), cpuMask = 0;
    uint8_t cnt0 = NitroPort_SoundRegisters[0x500], cnt1 = NitroPort_SoundRegisters[0x501];
    uint32_t master = (cnt1 & 0x80u) ? (cnt0 & 127u) : 0u;
    unsigned ch;

    (void)arg;
    chip->keyOns = 0;
    for (ch = 0; ch < NITRO_SOUND_CHANNEL_COUNT; ch++) {
        Voice *v = &sVoice[ch];
        unsigned base = 0x400u + ch * 16u;
        uint32_t ctrl = reg32(base);
        int id = FIRST_ID + (int)ch, restart;

        if (!(ctrl & 0x80000000u)) {
            if (v->on) {
                voice_stop(v, id);
            }
            v->cpu = 0;
            continue;
        }
        restart = (keyOns >> ch) & 1u;
        if (!v->on && !v->cpu) {
            restart = 1;
        }
        if (!restart && (v->on || v->cpu) &&
            ((ctrl & 0x7F000000u) != v->kind || reg32(base + 4u) != v->sad || reg16(base + 10u) != v->pnt ||
             (reg32(base + 12u) & 0x3fffffu) != v->len)) {
            restart = 1;   /* (the sound changed under it) */
        }
        if (restart) {
            if (v->on) {
                voice_stop(v, id);
            }
            v->cpu = 0;
            if (!voice_start(v, ch, ctrl, locked)) {
                /* (the CPU mixer starts it from its beginning) */
                v->cpu = 1;
                chip->voice[ch].running = 0;
                sCpuStarts++;
            }
        }
        if (v->cpu) {
            cpuMask |= 1u << ch;
            continue;
        }
        /* A one-shot sound at its end: the channel off, as the DS does. */
        if (v->oneShot && v->wb[v->set][v->nwb - 1].status == NDSP_WBUF_DONE) {
            volatile uint8_t *top = NitroPort_SoundRegisters + base + 3u;

            *top = (uint8_t)(*top & 0x7Fu);
            voice_stop(v, id);
            sEnds++;
            continue;
        }
        {
            uint32_t timer = reg16(base + 8u);

            if (timer != v->timer) {
                float rate = SOUND_CLOCK / (float)(0x10000u - timer);

                if (rate > 8.0f * NDSP_SAMPLE_RATE) {
                    rate = 8.0f * NDSP_SAMPLE_RATE;
                    sClamped++;
                }
                ndspChnSetRate(id, rate);
                v->timer = timer;
            }
        }
        {
            /* (volume 0-6, shift 8-9, pan 16-22, and the master volume) */
            uint32_t key = (ctrl & 0x007F037Fu) | (master << 24);

            if (key != v->mixKey) {
                static const float kShift[4] = { 1.0f, 0.5f, 0.25f, 0.0625f };
                float mix[12];
                float gain = (float)(ctrl & 127u) / 127.0f * kShift[(ctrl >> 8) & 3u] * (float)master / 127.0f;
                float pan = (float)((ctrl >> 16) & 127u) / 127.0f;

                memset(mix, 0, sizeof(mix));
                mix[0] = gain * (1.0f - pan);
                mix[1] = gain * pan;
                ndspChnSetMix(id, mix);
                v->mixKey = key;
            }
        }
    }
    /* (all but the CPU's: a channel keyed on between two syncs isn't mixed
     * by the CPU before this sees it) */
    chip->dspMask = 0xFFFFu & ~cpuMask;
    sSyncTicks += svcGetSystemTick() - t0;
    sSyncs++;
}

static void frame_callback(void *data)
{
    (void)data;
    __atomic_add_fetch(&sDspFrames, 1u, __ATOMIC_RELEASE);
    LightEvent_Signal(&sFrameEvent);
}

int NitroPortDsp_Init(void)
{
    unsigned d, i;
    uint16_t noise = 0x7fffu;

    for (d = 0; d < 8; d++) {
        sSquare[d] = linearAlloc(8u * SQUARE_PERIODS * 2u);
        if (sSquare[d] == NULL) {
            return 0;
        }
        for (i = 0; i < 8u * SQUARE_PERIODS; i++) {
            sSquare[d][i] = (int16_t)((i & 7u) <= d ? 32767 : -32767);
        }
        DSP_FlushDataCache(sSquare[d], 8u * SQUARE_PERIODS * 2u);
    }
    sNoise = linearAlloc(NOISE_SAMPLES * 2u);
    if (sNoise == NULL) {
        return 0;
    }
    for (i = 0; i < NOISE_SAMPLES; i++) {
        unsigned carry = (noise ^ (noise >> 1u)) & 1u;

        /* (as the CPU mixer: the sample, then the shift) */
        sNoise[i] = (int16_t)((noise & 1u) ? -32767 : 32767);
        noise = (uint16_t)((noise >> 1u) | (carry << 14u));
    }
    DSP_FlushDataCache(sNoise, NOISE_SAMPLES * 2u);
    for (i = 0; i < NITRO_SOUND_CHANNEL_COUNT; i++) {
        float mix[12];

        memset(mix, 0, sizeof(mix));
        ndspChnReset(FIRST_ID + (int)i);
        ndspChnSetInterp(FIRST_ID + (int)i, NDSP_INTERP_LINEAR);
        ndspChnSetMix(FIRST_ID + (int)i, mix);
    }
    LightEvent_Init(&sFrameEvent, RESET_ONESHOT);
    ndspSetCallback(frame_callback, NULL);
    sOn = 1;
    NitroPort_Log("[snddsp] the DS's channels on the DSP's voices %d-%d", FIRST_ID,
                  FIRST_ID + NITRO_SOUND_CHANNEL_COUNT - 1);
    return 1;
}

int NitroPortDsp_On(void)
{
    return sOn;
}

/* (the sound thread, instead of its mixing loop) */
#define RING_FRAMES 4096u
static int16_t sRing[RING_FRAMES * 2];
static uint32_t sRingHead, sRingCount;
static uint32_t sUnderruns, sBehind;

void NitroPortDsp_Run(volatile int *running, ndspWaveBuf *bufs, int nbufs, int frames)
{
    uint32_t lastFrames = __atomic_load_n(&sDspFrames, __ATOMIC_ACQUIRE), halves = 0;
    int16_t step[256 * 2];
    int streaming = 0;

    while (__atomic_load_n(running, __ATOMIC_ACQUIRE)) {
        uint32_t now, ticks = 0;
        int i;

        LightEvent_WaitTimeout(&sFrameEvent, 20000000LL);
        now = __atomic_load_n(&sDspFrames, __ATOMIC_ACQUIRE);
        halves += (now - lastFrames) * FRAME_HALVES;
        lastFrames = now;
        /* (behind by more than 100 ms, starved: the rest let go, so the
         * voices don't get a burst of changes at once) */
        if (halves > 40u * TICK_HALVES) {
            sBehind++;
            halves = 20u * TICK_HALVES;
        }
        while (halves >= TICK_HALVES) {
            int ticked = 0;

            halves -= TICK_HALVES;
            do {
                size_t n = NitroPort_SoundStep(step, 256, &ticked, dsp_sync, NULL);
                size_t k;

                if (n == 0 && !ticked) {
                    break;   /* (the driver not ready) */
                }
                for (k = 0; k < n; k++) {
                    uint32_t at = (sRingHead + sRingCount) % RING_FRAMES;

                    if (sRingCount == RING_FRAMES) {
                        sRingHead = (sRingHead + 1u) % RING_FRAMES;   /* (full: the oldest dropped) */
                        sRingCount--;
                    }
                    sRing[2u * at] = step[2u * k];
                    sRing[2u * at + 1u] = step[2u * k + 1u];
                    sRingCount++;
                }
            } while (!ticked);
            ticks++;
        }
        /* Channel 0: the CPU's channels, a few buffers behind. */
        {
            int queued = 0;

            for (i = 0; i < nbufs; i++) {
                queued += bufs[i].status == NDSP_WBUF_QUEUED || bufs[i].status == NDSP_WBUF_PLAYING;
            }
            if (queued == 0) {
                if (streaming) {
                    sUnderruns++;
                }
                /* (started again with 3 buffers' worth waiting) */
                streaming = sRingCount >= 3u * (uint32_t)frames;
            }
            if (streaming) {
                for (i = 0; i < nbufs && sRingCount >= (uint32_t)frames; i++) {
                    ndspWaveBuf *b = &bufs[i];

                    if (b->status == NDSP_WBUF_FREE || b->status == NDSP_WBUF_DONE) {
                        int16_t *out = (int16_t *)b->data_vaddr;
                        int k;

                        for (k = 0; k < frames; k++) {
                            out[2 * k] = sRing[2u * sRingHead];
                            out[2 * k + 1] = sRing[2u * sRingHead + 1u];
                            sRingHead = (sRingHead + 1u) % RING_FRAMES;
                        }
                        sRingCount -= (uint32_t)frames;
                        DSP_FlushDataCache(out, (u32)frames * 4u);
                        ndspChnWaveBufAdd(0, b);
                    }
                }
            }
        }
        (void)ticks;
    }
}

void NitroPortDsp_LogStats(void)
{
    unsigned ch, on = 0, cpu = 0;

    for (ch = 0; ch < NITRO_SOUND_CHANNEL_COUNT; ch++) {
        on += sVoice[ch].on != 0;
        cpu += sVoice[ch].cpu != 0;
    }
    NitroPort_Log("[snddsp] voices now %u (CPU %u); starts %lu, to the CPU %lu, ends %lu; samples: from the cache %lu, "
                  "made %lu, written again %lu, dropped %lu, couldn't %lu, %lu KB checked, %lu KB in it; sync %lu us "
                  "each (%lu); clamped %lu, behind %lu, stream underruns %lu; linear memory low %lu (%lu KB free)",
                  on, cpu, (unsigned long)sStarts, (unsigned long)sCpuStarts, (unsigned long)sEnds,
                  (unsigned long)sHits, (unsigned long)sFills, (unsigned long)sRefills, (unsigned long)sDropped,
                  (unsigned long)sFails, (unsigned long)(sCheckedKb / 1024u), (unsigned long)(sCacheBytes / 1024u),
                  (unsigned long)(sSyncs ? sSyncTicks / sSyncs / (SYSCLOCK_ARM11 / 1000000u) : 0u),
                  (unsigned long)sSyncs, (unsigned long)sClamped, (unsigned long)sBehind,
                  (unsigned long)sUnderruns, (unsigned long)sLowLinear, (unsigned long)(linearSpaceFree() / 1024u));
    sLowLinear = 0;
    sStarts = sCpuStarts = sEnds = sHits = sFills = sRefills = sDropped = sFails = sCheckedKb = 0;
    sSyncTicks = 0;
    sSyncs = 0;
}
