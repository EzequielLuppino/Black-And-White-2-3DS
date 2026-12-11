/*
 * The geometry's vertex census (gx3d_replay, GX3D_CENSUS=1 build.sh):
 * what a GPU-side vertex transform could take over. port_gx3d.c calls
 * Gx3dCensusVertex for each vertex submitted (before its transform) and
 * Gx3dCensusScene at each SWAP_BUFFERS, only when built with GX3D_CENSUS;
 * the 3DS program never is. At exit, per scene:
 *
 *   - the vertices, and how many of them are in polygons that are lit
 *     (POLYGON_ATTR lights 0-3), translucent (alpha 1-30 or an A3I5/A5I3
 *     texture), invisible (alpha 0: the DS's wireframe), by polygon mode
 *     (modulate, decal, toon/highlight, shadow) and by texture-coordinate
 *     source (none or as given, the texture matrix, normals, vertices);
 *   - "plain": unlit, opaque, modulate or decal, texture coordinates as
 *     given or through the texture matrix: what a vertex shader can do
 *     with one matrix and nothing else;
 *   - the runs: how often the clip matrix changed between two vertices,
 *     and how often the matrix or the polygon state did (a GPU draw each).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

enum {
    C_ALL, C_LIT, C_TRANSLUCENT, C_WIRE, C_MODULATE, C_DECAL, C_TOON, C_SHADOW,
    C_TEX_NONE, C_TEX_MATRIX, C_TEX_NORMAL, C_TEX_VERTEX, C_PLAIN, C_PLAIN_LIT,
    C_MATRIX_RUNS, C_STATE_RUNS, C_RUN4, C_RUN16, C_RUN64, C_RUNBIG, C_COUNT
};
static const char *const kNames[C_COUNT] = {
    "vertices", "lit", "translucent", "wireframe (alpha 0)", "modulate", "decal", "toon/highlight", "shadow",
    "texcoords as given", "texcoords by the texture matrix", "texcoords from normals", "texcoords from vertices",
    "plain (unlit, opaque, modulate/decal, texcoords given or by matrix)",
    "plain but lit (the same, lighting allowed)",
    "clip matrix changes", "matrix or state changes (GPU draws)",
    "vertices in runs of 1-4 (a billboard's quad)", "vertices in runs of 5-16", "vertices in runs of 17-64",
    "vertices in runs of 65 or more",
};
static unsigned long long sCount[C_COUNT];
static unsigned long sScenes, sWBuffer;
static uint32_t sLastAttr, sLastTex, sLastPltt;
static int sStarted;
static unsigned long sRun;   /* (the vertices of the run going on) */

static void RunEnds(void)
{
    if (sRun != 0) {
        sCount[sRun <= 4 ? C_RUN4 : sRun <= 16 ? C_RUN16 : sRun <= 64 ? C_RUN64 : C_RUNBIG] += sRun;
    }
    sRun = 0;
}

static void Report(void)
{
    int k;

    RunEnds();
    if (sScenes == 0) {
        return;
    }
    printf("census: %lu scenes, %lu of them W-buffered\n", sScenes, sWBuffer);
    for (k = 0; k < C_COUNT; k++) {
        printf("  %-68s %9.1f a scene", kNames[k], (double)sCount[k] / sScenes);
        if (k > C_ALL && (k < C_MATRIX_RUNS || k >= C_RUN4) && sCount[C_ALL] != 0) {
            printf("  (%5.1f%%)", 100.0 * (double)sCount[k] / (double)sCount[C_ALL]);
        }
        printf("\n");
    }
}

void Gx3dCensusScene(uint32_t swapParam)
{
    sWBuffer += (swapParam & 2u) != 0;
    if (!sStarted) {
        sStarted = 1;
        atexit(Report);
    }
    RunEnds();
    sScenes++;
}

void Gx3dCensusVertex(int matrixChanged, uint32_t attr, uint32_t texparam, uint32_t plttbase, int lit)
{
    unsigned alpha = (attr >> 16) & 31u, mode = (attr >> 4) & 3u, fmt = (texparam >> 26) & 7u;
    unsigned texgen = (texparam >> 30) & 3u;
    int translucent = (alpha != 0 && alpha != 31) || (fmt == 1u || fmt == 6u);
    int plainish = !translucent && alpha != 0 && (mode == 0u || mode == 1u) && texgen <= 1u;
    /* (the state a GPU draw keeps: the attributes the batches split on,
     * the texture and its palette) */
    uint32_t keyAttr = attr & ((3u << 4) | (1u << 11) | (1u << 14) | (1u << 15) | (31u << 16) | (63u << 24));

    sCount[C_ALL]++;
    sCount[C_LIT] += lit != 0;
    sCount[C_TRANSLUCENT] += translucent;
    sCount[C_WIRE] += alpha == 0;
    sCount[C_MODULATE + mode]++;
    sCount[C_TEX_NONE + texgen]++;
    sCount[C_PLAIN] += plainish && !lit;
    sCount[C_PLAIN_LIT] += plainish;
    sCount[C_MATRIX_RUNS] += matrixChanged != 0;
    if (matrixChanged || keyAttr != sLastAttr || texparam != sLastTex || plttbase != sLastPltt) {
        sCount[C_STATE_RUNS]++;
        RunEnds();
        sLastAttr = keyAttr;
        sLastTex = texparam;
        sLastPltt = plttbase;
    }
    sRun++;
}
