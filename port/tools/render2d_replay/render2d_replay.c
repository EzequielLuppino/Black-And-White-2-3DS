/*
 * render2d_replay: the 2D renderer (port_render2d.c) run on a debug snapshot
 * (the "snapshot" debug command's snapshot.bin), for an instruction profile
 * under arm_profile.py (port/tools/gx3d_replay; entry render2d_entry) and to
 * check a change to the renderer against its pictures (the host build's
 * --dump). Build with build_arm.sh / build.sh beside this file.
 *
 *   render2d_replay snapshot.bin [engine] [loops] [--dump out.bin]
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <nitro_port_render2d.h>

extern unsigned char NitroPort_IoReg[], NitroPort_BgVram[], NitroPort_DbBgVram[], NitroPort_ObjVram[],
    NitroPort_DbObjVram[], NitroPort_LcdcVram[], NitroPort_Pltt[], NitroPort_Oam[];

static uint16_t sUnder[NITRO_RENDER2D_MAX_H * 512], sOver[NITRO_RENDER2D_MAX_H * 512];
static uint8_t sOverAlpha[NITRO_RENDER2D_MAX_H * 512];
static NitroRender2DSplit sSplit;

/* The snapshot's sections (debug_snap.c) into the port's arrays. */
static int load(const uint8_t *snap)
{
    static unsigned char *const to[9] = {
        NULL, NitroPort_IoReg, NitroPort_BgVram, NitroPort_DbBgVram, NitroPort_ObjVram,
        NitroPort_DbObjVram, NitroPort_LcdcVram, NitroPort_Pltt, NitroPort_Oam,
    };
    const uint32_t *table = (const uint32_t *)(snap + 16);
    int k;

    if (memcmp(snap, "P2SNAP01", 8) != 0) {
        return 0;
    }
    for (k = 1; k < 9; k++) {
        memcpy(to[k], snap + table[k * 2], table[k * 2 + 1]);
    }
    return 1;
}

/* Draws the engine's picture loops times; returns its checksum. */
static uint32_t render(int engine, int loops)
{
    uint32_t h = 2166136261u;
    int i;

    for (i = 0; i < loops; i++) {
        memset(&sSplit, 0, sizeof(sSplit));
        sSplit.over = sOver;
        sSplit.overAlpha = sOverAlpha;
        NitroPort_Render2DSplit(engine, sUnder, &sSplit);
    }
    for (i = 0; i < 256 * 192; i++) {
        h = (h ^ sUnder[i]) * 16777619u;
        h = (h ^ sOver[i]) * 16777619u;
    }
    return h;
}

#ifdef RENDER2D_REPLAY_BARE
unsigned long render2d_entry(const uint8_t *snap, int engine, int loops)
{
    if (!load(snap)) {
        return 0;
    }
    return render(engine, loops);
}

/* The change check's paths (arm_profile.py --entry render2d_check_entry,
 * --per loops): the picture drawn once through the check, then loops
 * times with mode 0 nothing changed, 1 the BGs scrolled by a pixel, 10 + n
 * BG n alone scrolled (the logo screen's ice), 2 everything drawn again (a
 * full picture). */
__attribute__((used)) unsigned long render2d_check_entry(const uint8_t *snap, int engine, int loops, int mode)
{
    unsigned char *io = NitroPort_IoReg + (engine ? 0x1000 : 0);
    unsigned long drawn = 0;
    int i, bg;

    if (!load(snap)) {
        return 0;
    }
    memset(&sSplit, 0, sizeof(sSplit));
    sSplit.over = sOver;
    sSplit.overAlpha = sOverAlpha;
    (void)NitroPort_Render2DSplitIfChanged(engine, sUnder, &sSplit);
    (void)NitroPort_Render2DSplitIfChanged(engine, sUnder, &sSplit);
    for (i = 0; i < loops; i++) {
        if (mode == 1) {
            for (bg = 0; bg < 4; bg++) {
                io[0x10 + bg * 4] = (unsigned char)(io[0x10 + bg * 4] + 1);
            }
        } else if (mode >= 10 && mode < 14) {
            /* (one BG scrolled: mode 10 + its number) */
            io[0x10 + (mode - 10) * 4] = (unsigned char)(io[0x10 + (mode - 10) * 4] + 1);
        }
        sSplit.over = sOver;
        sSplit.overAlpha = sOverAlpha;
        if (mode == 2) {
            memset(&sSplit, 0, sizeof(sSplit));
            sSplit.over = sOver;
            sSplit.overAlpha = sOverAlpha;
            NitroPort_Render2DSplit(engine, sUnder, &sSplit);
            drawn++;
        } else {
            drawn += (unsigned long)NitroPort_Render2DSplitIfChanged(engine, sUnder, &sSplit);
        }
    }
    return drawn;
}
#else
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv)
{
    FILE *f;
    uint8_t *snap;
    long size;
    int engine = 1, loops = 1;

    if (argc < 2) {
        fprintf(stderr, "usage: %s snapshot.bin [engine] [loops]\n", argv[0]);
        return 2;
    }
    if (argc > 2) {
        engine = atoi(argv[2]);
    }
    if (argc > 3) {
        loops = atoi(argv[3]);
    }
    f = fopen(argv[1], "rb");
    if (f == NULL) {
        perror(argv[1]);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    snap = malloc((size_t)size);
    if (snap == NULL || fread(snap, 1, (size_t)size, f) != (size_t)size || !load(snap)) {
        fprintf(stderr, "can't read %s\n", argv[1]);
        return 1;
    }
    if (loops < 0) {
        /* (the scroll test: a picture drawn through the change check, BG
         * scroll registers moved by -loops, drawn again (only the lines
         * that can change), against the same state drawn whole) */
        static uint16_t under2[NITRO_RENDER2D_MAX_H * 512], over2[NITRO_RENDER2D_MAX_H * 512];
        static uint8_t alpha2[NITRO_RENDER2D_MAX_H * 512];
        unsigned char *io = NitroPort_IoReg + (engine ? 0x1000 : 0);
        int bg, bad = 0, i, step;

        memset(&sSplit, 0, sizeof(sSplit));
        sSplit.over = sOver;
        sSplit.overAlpha = sOverAlpha;
        printf("first: %d\n", NitroPort_Render2DSplitIfChanged(engine, sUnder, &sSplit));
        for (step = 0; step < 6; step++) {
            for (bg = 0; bg < 4; bg++) {
                if (step % 2 == 0 || bg == 2) {
                    io[0x10 + bg * 4] = (unsigned char)(io[0x10 + bg * 4] - loops);
                }
                if (step == 4) {
                    io[0x12 + bg * 4] = (unsigned char)(io[0x12 + bg * 4] + 1);
                }
            }
            {
                /* (and the sprites: one hidden or shown again, one moved
                 * down, an affine parameter changed) */
                unsigned char *oam = NitroPort_Oam + (engine ? 0x400 : 0);
                int k;

                if (step == 1 || step == 3) {
                    for (k = 0; k < 128; k++) {
                        if (!(oam[k * 8 + 1] & 1) && (step == 3 || !(oam[k * 8 + 1] & 2))) {
                            oam[k * 8 + 1] ^= 2;   /* (attribute 0's bit 9: hidden) */
                            printf("  sprite %d %s\n", k, (oam[k * 8 + 1] & 2) ? "hidden" : "shown");
                            break;
                        }
                    }
                }
                if (step == 2) {
                    oam[5 * 8] = (unsigned char)(oam[5 * 8] + 3);
                }
                if (step == 5) {
                    oam[6] = (unsigned char)(oam[6] + 16);
                }
            }
            sSplit.over = sOver;
            sSplit.overAlpha = sOverAlpha;
            printf("step %d: drawn %d\n", step, NitroPort_Render2DSplitIfChanged(engine, sUnder, &sSplit));
            {
                NitroRender2DSplit whole;

                memset(&whole, 0, sizeof(whole));
                whole.over = over2;
                whole.overAlpha = alpha2;
                NitroPort_Render2DSplit(engine, under2, &whole);
            }
            for (i = 0; i < 256 * 192; i++) {
                if (sUnder[i] != under2[i] || sOver[i] != over2[i]) {
                    bad++;
                }
            }
            printf("  differing pixels %d\n", bad);
        }
        return bad != 0;
    }
    printf("engine %d: %08lx\n", engine, (unsigned long)render(engine, loops));
    return 0;
}
#endif
