/*
 * gx3d_replay: the geometry engine (port_gx3d.c) on the PC, fed a recording
 * of a game's input to it (PORT_GX3D_RECORD or the "gxrec N" debug command:
 * gxrec.bin on the SD card), for profiling the engine and checking that a
 * change to it leaves its output alone.
 *
 *   gx3d_replay gxrec.bin [loops] [--dump out.txt]
 *
 * Each published scene is built into the PICA renderer's vertex batches
 * (NitroPort_Gx3dBuildBatchesDepths, the 3DS program's "GPU build"), as the
 * 3DS program does, but not drawn. The run prints the time per scene; with
 * --dump, a checksum of every scene's triangles and batch vertices, one line
 * a scene, so two builds of the engine can be compared scene by scene.
 * Build it with port/tools/gx3d_replay/build.sh (gprof with PROFILE=1).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <nitro_port_gx3d.h>
#include <nitro_port_gx3d_vertex.h>

extern unsigned char NitroPort_IoReg[];

static NitroGx3dGpuVertex sVertices[NITRO_GX3D_PICA_MAX_VERTICES];
static NitroGx3dBatch sBatches[1024];
static float sDepths[NITRO_GX3D_PICA_MAX_VERTICES];
#ifndef GX3D_REPLAY_BARE
static FILE *sDump;
#endif
static unsigned long sScenes, sTriangles, sBatchVertices;
/* (the GPU path's, GX3D_GPUV=1: docs/gpu-vertex-plan.md) */
static unsigned long sGpuDraws, sGpuVerts, sGpuIndices, sGpuLost;
#ifdef GX3D_GPUV_CHECK
/* (GX3D_GPUV_CHECK builds: the GPU path's float matrices against the CPU
 * path's transform, the largest difference in clip units, and relative to
 * the vertex's w) */
static double sGpuvMaxAbs, sGpuvMaxRel;
static unsigned long sGpuvChecked;
void Gx3dGpuvCheck(const float *exact, const float *gpu)
{
    int i;
    double w = exact[3] < 0 ? -exact[3] : exact[3];

    for (i = 0; i < 4; i++) {
        double d = (double)exact[i] - (double)gpu[i];

        if (d < 0) {
            d = -d;
        }
        if (d > sGpuvMaxAbs) {
            sGpuvMaxAbs = d;
        }
        if (w > 64.0 && d / w > sGpuvMaxRel) {
            sGpuvMaxRel = d / w;
        }
    }
    sGpuvChecked++;
}
#endif

static uint32_t fnv(uint32_t h, const void *data, size_t n)
{
    const unsigned char *p = data;

    while (n--) {
        h = (h ^ *p++) * 16777619u;
    }
    return h;
}

/* The 3DS program's hook (port_gx3d_image.c there): the scene's batches. */
void NitroPort_Gx3dScenePublished(void)
{
    uint32_t serial = 0;
    const NitroGx3dScene *scene = NitroPort_Gx3dAcquireScene(&serial);
    size_t nb = 0, count;
    unsigned lost = 0;

    if (scene == NULL) {
        return;
    }
    count = NitroPort_Gx3dBuildBatchesDepths(scene, sVertices, NITRO_GX3D_PICA_MAX_VERTICES, sBatches,
                                             sizeof(sBatches) / sizeof(sBatches[0]), &nb, &lost, sDepths);
    if (scene->gpu_dcount && scene->gpu_verts) {
        /* (the GPU path's vertices, as the 3DS program's drawing thread
         * works them out each scene: the profile's share of them) */
        static NitroGx3dGpuVertex gv[NITRO_GX3D_GPU_VERTS];
        static float gd[NITRO_GX3D_GPU_VERTS];
        float lo = 3.0e38f, hi = -3.0e38f;
        unsigned d;

        for (d = 0; d < scene->gpu_dcount; d++) {
            const NitroGx3dGpuDraw *g = &scene->gpu_draws[d];

            NitroPort_Gx3dGpuPathVertices(scene, g, gv + g->vfirst, gd + g->vfirst, &lo, &hi);
        }
    }
    /* GX3D_EDGEINFO=1: each scene's DISP3DCNT and edge-marking registers
     * (which of the DS's outline features a recording uses) */
    if (getenv("GX3D_EDGEINFO") != NULL) {
        NitroGx3dEdgeSetup e;
        unsigned opaque = 0, translucent = 0, ids = 0;
        uint64_t seen = 0;
        size_t t;

        NitroPort_Gx3dEdgeSetupFrom(&e, scene->disp3dcnt, scene->regs3d);
        for (t = 0; t < scene->count; t++) {
            uint32_t attr = scene->triangles[t].polygon_attr;
            if (NitroPort_Gx3dTriangleTranslucent(&scene->triangles[t])) {
                translucent++;
            } else {
                opaque++;
                seen |= 1ull << ((attr >> 24) & 63);
            }
        }
        for (t = 0; t < 64; t++) {
            ids += (unsigned)((seen >> t) & 1);
        }
        printf("edge %u aa %u clearId %u clearAlpha %u clearDepth %06x colors %04x %04x %04x %04x %04x %04x %04x %04x; "
               "opaque %u translucent %u, opaque IDs %u (mask %016llx)\n",
               e.enabled, e.antialias, e.clearId, e.clearAlpha, (unsigned)e.clearDepth, e.colors[0], e.colors[1],
               e.colors[2], e.colors[3], e.colors[4], e.colors[5], e.colors[6], e.colors[7], opaque, translucent, ids,
               (unsigned long long)seen);
    }
    if (getenv("GX3D_COLORDUMP") != NULL) {
        /* (each vertex's clip coordinates and colour, CPU path's triangles
         * and the GPU path's vertices: one line each, for comparing two
         * runs) */
        static FILE *cd;
        size_t t;
        unsigned k;

        if (cd == NULL) {
            cd = fopen(getenv("GX3D_COLORDUMP"), "w");
        }
        for (t = 0; t < scene->count; t++) {
            for (k = 0; k < 3; k++) {
                const NitroGx3dVertex *v = &scene->triangles[t].v[k];
                fprintf(cd, "%lu %d %d %d %d %04x\n", sScenes, v->clip[0], v->clip[1], v->clip[2], v->clip[3], v->color);
            }
        }
        for (t = 0; t < scene->gpu_vcount; t++) {
            const NitroGx3dGpuSrc *v = &scene->gpu_verts[t];
            fprintf(cd, "%lu %d %d %d %d %04x\n", sScenes, v->clip[0], v->clip[1], v->clip[2], v->clip[3], v->color);
        }
    }
    sScenes++;
    sTriangles += scene->count;
    sBatchVertices += count;
    sGpuDraws += scene->gpu_dcount;
    sGpuVerts += scene->gpu_vcount;
    sGpuIndices += scene->gpu_icount;
    sGpuLost += scene->gpu_lost;
#ifndef GX3D_REPLAY_BARE
    if (sDump != NULL) {
        uint32_t h = 2166136261u;
        unsigned t, k;

        /* field by field (the structures' padding is left out) */
        for (t = 0; t < scene->count; t++) {
            const NitroGx3dTriangle *tri = &scene->triangles[t];

            for (k = 0; k < 3; k++) {
                const NitroGx3dVertex *v = &tri->v[k];

                h = fnv(h, v->clip, sizeof(v->clip));
                h = fnv(h, &v->x, sizeof(v->x));
                h = fnv(h, &v->y, sizeof(v->y));
                h = fnv(h, &v->depth, sizeof(v->depth));
                h = fnv(h, &v->inv_w, sizeof(v->inv_w));
                h = fnv(h, &v->s, sizeof(v->s));
                h = fnv(h, &v->t, sizeof(v->t));
                h = fnv(h, &v->color, sizeof(v->color));
            }
            h = fnv(h, &tri->polygon_attr, sizeof(tri->polygon_attr));
            h = fnv(h, &tri->texture_param, sizeof(tri->texture_param));
            h = fnv(h, &tri->palette_base, sizeof(tri->palette_base));
            h = fnv(h, &tri->sort_key, sizeof(tri->sort_key));
        }
        uint32_t g = fnv(2166136261u, sVertices, count * sizeof(sVertices[0]));

        g = fnv(g, sDepths, count * sizeof(sDepths[0]));
        {
            /* (the GPU path's: its draws, vertices and indices, field by field) */
            uint32_t q = 2166136261u;
            unsigned d;

            for (d = 0; d < scene->gpu_dcount && scene->gpu_draws; d++) {
                const NitroGx3dGpuDraw *gd = &scene->gpu_draws[d];

                q = fnv(q, gd->viewport, sizeof(gd->viewport));
                q = fnv(q, &gd->polygon_attr, sizeof(gd->polygon_attr));
                q = fnv(q, &gd->texture_param, sizeof(gd->texture_param));
                q = fnv(q, &gd->palette_base, sizeof(gd->palette_base));
                q = fnv(q, &gd->vfirst, sizeof(gd->vfirst));
                q = fnv(q, &gd->vcount, sizeof(gd->vcount));
                q = fnv(q, &gd->ifirst, sizeof(gd->ifirst));
                q = fnv(q, &gd->icount, sizeof(gd->icount));
            }
            for (d = 0; d < scene->gpu_vcount && scene->gpu_verts; d++) {
                const NitroGx3dGpuSrc *gv = &scene->gpu_verts[d];

                q = fnv(q, gv->clip, sizeof(gv->clip));
                q = fnv(q, &gv->s, sizeof(gv->s));
                q = fnv(q, &gv->t, sizeof(gv->t));
                q = fnv(q, &gv->color, sizeof(gv->color));
            }
            if (scene->gpu_indices)
                q = fnv(q, scene->gpu_indices, scene->gpu_icount * sizeof(scene->gpu_indices[0]));
            if (getenv("GX3D_SAMEDRAWS") != NULL && scene->gpu_verts) {
                /* (GX3D_SAMEDRAWS=1: how many of the GPU path's draws, and
                 * their vertices, are the scene before's to the bit, by their
                 * state and vertices) */
                static uint32_t prevH[NITRO_GX3D_GPU_DRAWS], prevN;
                static uint32_t curH[NITRO_GX3D_GPU_DRAWS];
                static unsigned long sameD, allD, sameV, allV;
                unsigned dd, k2;

                for (dd = 0; dd < scene->gpu_dcount; dd++) {
                    const NitroGx3dGpuDraw *gd = &scene->gpu_draws[dd];
                    uint32_t hh = fnv(2166136261u, &gd->polygon_attr, 12);

                    hh = fnv(hh, gd->viewport, sizeof(gd->viewport));
                    hh = fnv(hh, &scene->gpu_verts[gd->vfirst], gd->vcount * sizeof(NitroGx3dGpuSrc));
                    curH[dd] = hh;
                    allD++;
                    allV += gd->vcount;
                    for (k2 = 0; k2 < prevN; k2++)
                        if (prevH[k2] == hh) {
                            sameD++;
                            sameV += gd->vcount;
                            break;
                        }
                }
                memcpy(prevH, curH, scene->gpu_dcount * sizeof(curH[0]));
                prevN = scene->gpu_dcount;
                fprintf(sDump, "samedraws %lu of %lu, vertices %lu of %lu\n", sameD, allD, sameV, allV);
            }
            if (getenv("GX3D_DUMPV") != NULL && (unsigned long)atoi(getenv("GX3D_DUMPV")) == sScenes) {
                /* (GX3D_DUMPV=n: scene n's GPU vertices and indices, a line each) */
                for (d = 0; d < scene->gpu_vcount; d++) {
                    const NitroGx3dGpuSrc *gv = &scene->gpu_verts[d];

                    fprintf(sDump, "v %u %d %d %d %d s %d t %d c %04x\n", d, gv->clip[0], gv->clip[1], gv->clip[2],
                            gv->clip[3], gv->s, gv->t, gv->color);
                }
                for (d = 0; d < scene->gpu_icount; d++)
                    fprintf(sDump, "i %u %u\n", d, scene->gpu_indices[d]);
            }
            fprintf(sDump, "scene %lu tris %u %08lx batches %u verts %u %08lx gpu %u %u %u %08lx\n", sScenes,
                    (unsigned)scene->count, (unsigned long)h, (unsigned)nb, (unsigned)count, (unsigned long)g,
                    (unsigned)scene->gpu_dcount, (unsigned)scene->gpu_vcount, (unsigned)scene->gpu_icount,
                    (unsigned long)q);
        }
    }
#endif
    NitroPort_Gx3dReleaseScene(scene);
}

/* The threaded engine (NitroPort_Gx3dStartThread) in one thread: the
 * worker's loop run inline whenever the ring is full and after each
 * record, so a profile shows the game thread's side (decode, shadow, ring)
 * and the worker's (NitroPort_Gx3dThreadMain) apart. */
static const volatile int sStopped = 0;

static void drain_inline(void *context)
{
    (void)context;
    NitroPort_Gx3dThreadMain(&sStopped);
}

static void nothing(void *context)
{
    (void)context;
}

static int sStageBReplay;

static void start_threaded(void)
{
    NitroGx3dThreadOps ops;

    memset(&ops, 0, sizeof(ops));
    ops.wait_worker = nothing;
    ops.wake_worker = nothing;
    ops.wait_producer = drain_inline;
    ops.wake_producer = nothing;
    ops.keep_every_scene = 1;   /* (every scene, as recorded: the dump compares them all) */
    NitroPort_Gx3dStartThread(&ops);
    if (sStageBReplay) {
        NitroPort_Gx3dStartStageB(NULL, NULL);
    }
}

/* The recording's records, fed to the engine's entry points (loops times). */
static unsigned long sBoxChecks, sBoxMismatches;   /* (record 8: the console's box results) */
static void replay(const uint32_t *rec, size_t words, int loops, int threaded)
{
    int loop;
    size_t i;

    memcpy(NitroPort_IoReg + 0x320, &rec[1], 0xA0);
    memcpy(NitroPort_IoReg + 0x60, &rec[1 + 0xA0 / 4], 4);
    NitroPort_Gx3dReset();
    if (threaded) {
        start_threaded();
    }
    for (loop = 0; loop < loops; loop++) {
        i = 2 + 0xA0 / 4;
        while (i + 2 <= words) {
            uint32_t type = rec[i], count = rec[i + 1];
            const uint32_t *w = &rec[i + 2];

            if (i + 2 + count > words) {
                break;
            }
            switch (type) {
            case 1:
#ifdef GX3D_REPLAY_MERGE1
                /* (a word alone followed by more FIFO words, as
                 * NNS_G3dGeBufferOP_N sends a command and then its
                 * parameters: one call, as the port's gecom.c can make it;
                 * the FIFO is a stream, the same commands) */
                if (count == 1 && i + 3 + count <= words && rec[i + 3] == 1u) {
                    static uint32_t merged[1 + 4096];
                    uint32_t n2 = rec[i + 4];

                    if (n2 <= 4096u && i + 3 + 2 + n2 <= words) {
                        merged[0] = w[0];
                        memcpy(&merged[1], &rec[i + 5], n2 * 4u);
                        NitroPort_GxFifoWords(merged, 1u + n2);
                        i += 2 + count;
                        count = n2;   /* (the next record taken too) */
                        break;
                    }
                }
#endif
                NitroPort_GxFifoWords(w, count);
                break;
            case 3:
                NitroPort_GxDirectWrite((int)w[0], w[1]);
                break;
            case 4:
                NitroPort_Gx3dClearStackError();
                break;
            case 5:
                NitroPort_Gx3dSyncResults();
                break;
            case 6:
                NitroPort_Gx3dRefreshStatus();
                break;
            case 7:
                break;   /* (a reset mid-recording: not replayed) */
            case 8: {
                /* A box test's result as the game read it on the console:
                 * checked against the replay's own (the engine's state as
                 * these commands leave it) */
                extern int NitroPort_Gx3dBoxResult(void);
                int mine = NitroPort_Gx3dBoxResult();

                sBoxChecks++;
                if (mine != (int)w[0]) {
                    sBoxMismatches++;
                    if (sBoxMismatches <= 20) {
                        fprintf(stderr, "[boxcheck] record %lu: the console read %s, the replay works out %s\n",
                                (unsigned long)i, w[0] ? "visible" : "hidden", mine ? "visible" : "hidden");
                    }
                }
                break;
            }
            }
            i += 2 + count;
            if (threaded) {
                NitroPort_Gx3dFlush();
                drain_inline(NULL);
            }
        }
    }
    if (threaded) {
        NitroPort_Gx3dStopThread();   /* (everything handed on done, the second stage's too) */
    }
}

#ifdef GX3D_REPLAY_BARE
/* The bare ARM build (arm_profile.py runs it in an emulator, counting each
 * function's instructions): the recording is already in memory. Returns
 * the scenes built. */
unsigned long replay_entry(const uint32_t *rec, size_t words, int loops, int threaded)
{
#ifdef GX3D_REPLAY_GPUV
    NitroPort_Gx3dGpuVertices = 1;
#endif
#ifdef GX3D_REPLAY_LOOKALL
    {
        /* (every list looked at: skip_hidden_worth's guess left out) */
        extern int NitroPort_Gx3dHiddenAlwaysLook;
        NitroPort_Gx3dHiddenAlwaysLook = 1;
    }
#endif
    sStageBReplay = threaded > 1;
    replay(rec, words, loops, threaded);
    return sScenes;
}
#else
int main(int argc, char **argv)
{
    FILE *f;
    uint32_t *rec;
    long size;
    size_t words;
    int loops = 1, a, threaded = 0;
    struct timespec t0, t1;
    double ms;

    if (argc < 2) {
        fprintf(stderr, "usage: %s gxrec.bin [loops] [--dump out.txt]\n", argv[0]);
        return 2;
    }
    /* GX3D_TRACE=N: the first N vertices traced ([gxtr] lines: each one's
     * source, clip position and the position matrix's diagonal). */
    /* GX3D_VERBOSE=1: the engine's log on stderr (stubs.c keeps it quiet) */
    if (getenv("GX3D_VERBOSE") != NULL) {
        extern int NitroPort_ReplayVerbose;

        NitroPort_ReplayVerbose = 1;
    }
    if (getenv("GX3D_TRACE") != NULL) {
        extern void NitroPort_Gx3dTrace(unsigned n);

        NitroPort_Gx3dTrace((unsigned)atoi(getenv("GX3D_TRACE")));
    }
    /* GX3D_GPUV=1: the GPU path on (an Old 3DS's, NitroPort_Gx3dGpuVertices) */
    if (getenv("GX3D_GPUV") != NULL && atoi(getenv("GX3D_GPUV")) != 0) {
        NitroPort_Gx3dGpuVertices = 1;
    }
    for (a = 2; a < argc; a++) {
        if (strcmp(argv[a], "--dump") == 0 && a + 1 < argc) {
            sDump = fopen(argv[++a], "w");
        } else if (strcmp(argv[a], "--no-clip-cache") == 0) {
            extern int NitroPort_Gx3dNoClipCache;
            NitroPort_Gx3dNoClipCache = 1;
        } else if (strcmp(argv[a], "--look-all") == 0) {
            extern int NitroPort_Gx3dHiddenAlwaysLook;
            NitroPort_Gx3dHiddenAlwaysLook = 1;
        } else if (strcmp(argv[a], "--stage-b") == 0) {
            sStageBReplay = 1;
        } else if (strcmp(argv[a], "--threaded") == 0) {
            threaded = 1;
        } else {
            loops = atoi(argv[a]);
        }
    }
    f = fopen(argv[1], "rb");
    if (f == NULL) {
        perror(argv[1]);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    rec = malloc((size_t)size);
    if (rec == NULL || fread(rec, 1, (size_t)size, f) != (size_t)size) {
        fprintf(stderr, "can't read %s\n", argv[1]);
        return 1;
    }
    fclose(f);
    words = (size_t)size / 4;
    if (words < 2 + 0xA0 / 4 || rec[0] != 0x58524758u) {
        fprintf(stderr, "%s: not a recording\n", argv[1]);
        return 1;
    }
    clock_gettime(CLOCK_MONOTONIC, &t0);
    replay(rec, words, loops, threaded);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    ms = (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    printf("%lu scenes, %.1f triangles and %.1f batch vertices a scene, %.3f ms a scene\n", sScenes,
           sScenes ? (double)sTriangles / sScenes : 0.0, sScenes ? (double)sBatchVertices / sScenes : 0.0,
           sScenes ? ms / sScenes : 0.0);
    {
        uint32_t skipped = 0;

        NitroPort_Gx3dThreadWork(NULL, NULL, NULL, &skipped);
        printf("vertices in hidden lists, not worked out: %.1f a scene\n", sScenes ? (double)skipped / sScenes : 0.0);
    }
#ifdef GX3D_LISTCENSUS
    {
        extern unsigned long NitroPort_LcScenes, NitroPort_LcGroups, NitroPort_LcLooked, NitroPort_LcHidden,
            NitroPort_LcVertsHidden, NitroPort_LcVertsShown, NitroPort_LcSameAnywhere, NitroPort_LcSameVertsAnywhere,
            NitroPort_LcSamePlace, NitroPort_LcNotFound, NitroPort_LcScanWords;
        double sc = NitroPort_LcScenes ? (double)NitroPort_LcScenes : 1.0;

        printf("[lists] a scene: %.0f draw groups, %.0f looked at (%.0f not worked out); hidden %.0f groups, %.0f vertices; "
               "in view %.0f vertices; scanned %.0f command words\n",
               NitroPort_LcGroups / sc, NitroPort_LcLooked / sc, NitroPort_LcNotFound / sc, NitroPort_LcHidden / sc,
               NitroPort_LcVertsHidden / sc, NitroPort_LcVertsShown / sc, NitroPort_LcScanWords / sc);
        printf("[lists] the same as a group of the scene before: %.1f%% of groups (%.1f%% of their vertices); "
               "in the same place: %.1f%%\n",
               NitroPort_LcLooked ? 100.0 * NitroPort_LcSameAnywhere / NitroPort_LcLooked : 0.0,
               (NitroPort_LcVertsHidden + NitroPort_LcVertsShown)
                   ? 100.0 * NitroPort_LcSameVertsAnywhere / (NitroPort_LcVertsHidden + NitroPort_LcVertsShown) : 0.0,
               NitroPort_LcLooked ? 100.0 * NitroPort_LcSamePlace / NitroPort_LcLooked : 0.0);
    }
#endif
    if (sGpuDraws != 0 || getenv("GX3D_GPUV") != NULL) {
        extern uint32_t NitroPort_Gx3dGpuStats[4];

        printf("GPU path: %.1f draws, %.1f vertices, %.1f indices a scene (%lu polygons lost); runs %u on it, %u not; "
               "vertices %u on it\n",
               sScenes ? (double)sGpuDraws / sScenes : 0.0, sScenes ? (double)sGpuVerts / sScenes : 0.0,
               sScenes ? (double)sGpuIndices / sScenes : 0.0, sGpuLost, (unsigned)NitroPort_Gx3dGpuStats[0],
               (unsigned)NitroPort_Gx3dGpuStats[1], (unsigned)NitroPort_Gx3dGpuStats[2]);
        {
            extern uint32_t NitroPort_Gx3dGpuFlips;
            printf("GPU path: runs whose state went the other way the time before: %u\n",
                   (unsigned)NitroPort_Gx3dGpuFlips);
        }
#ifdef GX3D_GPUV_CHECK
        printf("GPU path check: %lu vertices, the float matrix off by %.3f clip units at most (%.2e of w)\n",
               sGpuvChecked, sGpuvMaxAbs, sGpuvMaxRel);
#endif
    }
    if (sBoxChecks != 0) {
        printf("box tests the console read: %lu, %lu of them different from the replay's\n", sBoxChecks, sBoxMismatches);
    }
    if (sDump != NULL) {
        fclose(sDump);
    }
    return 0;
}
#endif
