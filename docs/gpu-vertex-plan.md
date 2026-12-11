# The field's vertices on the GPU (Old 3DS)

Started 2026-12-11. The aim: the Old 3DS's field at a steady 30 scenes a
second, by having the PICA200's vertex shader transform the field's map
geometry instead of the CPU repeating the DS's geometry engine for it.

## Why

As an Old 3DS (268 MHz, core 0 shared by the game, the geometry thread and
the 3D's drawing thread) only 5-15 of the game's 30 scenes a second reached
the screen on 2026-12-11 ([gpuflow] "to the GPU" deltas; a New 3DS draws
30 of 30). Measured, per scene:

- the geometry (gx3d_replay's ARM build in arm_profile.py, `--threaded
  --stage-b`, on recordings made on the console as an Old 3DS, kept in
  `~/pokebw2-backups/recordings/o3ds-2026-12-11/`): Route 19 2.8 M
  instructions, a snowy town 4.47 M, a battle 3.49 M. About 230 a vertex;
  the transform's rows already compile close to the ARM11's best.
- the 3D's preparing on its own CPU time (`PORT_GPU_PROFILE=1`): ~8 ms.

The town transforms ~5,700 vertices (8,300 submitted, the rest in lists
wholly out of view) to draw ~507 triangles. The CPU can't get that much
cheaper; the GPU transforms vertices for nothing.

## What the census says (gx3d_replay built with GX3D_CENSUS)

`GX3D_CFLAGS=-DGX3D_CENSUS GX3D_EXTRA_SRCS=port/tools/gx3d_replay/census.c sh port/tools/gx3d_replay/build.sh`

| per scene | Route 19 | snowy town | battle |
|---|---|---|---|
| vertices | 3,951 | 8,333 | 1,875 |
| in lit polygons | 100% | 100% | 88% |
| translucent | 14% | 10% | 36% |
| opaque, modulate, texcoords given or by the texture matrix | 86% | 90% | 64% |
| clip matrix changes | 21 | 34 | 758 |
| matrix or state changes (GPU draws) | 77 | 145 | 762 |
| vertices in runs of 1-4 (billboards) | 1.7% | 1.1% | 62.6% |
| vertices in runs of 17+ | 94.1% | 94.6% | 36.4% |

So:

- The field's map is long runs under one matrix: ~100-150 draws a scene.
- Everything is lit, but a vertex's colour depends on its normal and the
  lights, not its position: the CPU keeps the lighting (cached, ~2.5% of
  the geometry) and hands the GPU the colour. The GPU takes the position:
  the transform, the clipping, the screen position, and the triangle
  staging and vertex build that follow it on the CPU now.
- Battles are skinned (a matrix every 2.5 vertices): not this design.
  They stay on the CPU path.
- Billboards (the people, the item balls: PIXEL PERFECT's sprites) are
  runs of 4: they stay on the CPU path, as do translucent polygons (the
  DS sorts them by screen Y), shadows (mode 3), toon/highlight, and
  texture coordinates from normals or vertices.

## The design

A run (consecutive vertices with one clip matrix and one polygon state) is
looked ahead at its first vertex (as `skip_hidden_vertices` scans a list:
`StreamCursor`, `scan_op`); a long, opaque, plain one goes on the GPU path:

- per vertex, into the scene's GPU vertex buffer: the DS's object-space
  coordinates (s16 x3, 4.12), the colour (the CPU's lighting or COLOR, as
  the CPU path's `sColor24` gives it, toon not allowed), the texture
  coordinates as resolved (`s.resolvedTexcoord`, already through the
  texture matrix for mode 1) times one over the texture's size;
- per polygon, its triangles as indices (triangles, quads as two, strips
  unrolled), the DS's vertex and polygon RAM limits counted;
- per draw, one float 4x4 matrix: the port's output position is linear in
  the DS's clip coordinates (`put_vertex_toon`: x and y from the screen
  position, which is affine in x/w and y/w through the viewport; z from
  the DS depth, affine in z/w, or w itself for a W-buffer scene, then
  `normalize_depth`'s affine), so it all folds into one matrix applied to
  `s.xf` (the clip matrix with the wider view's scale): out = F * XF * v;
  and its PICA state: the batch's texture, palette, attributes, and the
  cull side (the DS's front/back bits, its winding through the y flip);
- the run's polygons are counted for the DS's limits but not staged:
  `stage_triangle`, `to_screen_into`, the second stage and the GPU build
  never see them.

The depth: `normalize_depth` spreads the scene's depths over 0..1 for the
fog table, from the built vertices' range; the GPU path's vertices aren't
transformed on the CPU, so their range isn't known. First version: no
normalization when a scene has a GPU path (A = 0, K = 1), the fog table
made for that.

What the GPU path gives up, on the Old 3DS only: the DS's whole-pixel
vertex positions (sub-pixel on the GPU: smoother), the edges moved out
(`expand_fixed`; the PICA's rasterization is watertight for a mesh's
shared edges), and the DS's exact depth (float on the GPU). The CPU path
stays exact, and is the New 3DS's.

## Milestones

1. **On the PC (gx3d_replay).** The GPU path in port_gx3d.c behind a
   switch (`NitroPort_Gx3dGpuVertices`, off): the scene gets its GPU
   draws (vertices, indices, matrix, state). The replay draws both paths
   with the CPU simulation of the GPU (`NitroPort_Gx3dSimulateGpuSized`,
   the GPU draws transformed and clipped there in floats, as the shader
   will) and compares the pictures on the recordings; arm_profile.py
   says what it saved.
2. **On the console.** port_gx3d_pica.c: the vertex format and a shader
   (or the existing one, with a matrix uniform per draw), the draws
   after the opaque batches; the stereo shift and the wider view as
   now. As an Old 3DS only, `PORT_GPU_VERTICES=0` to compare.
3. **The rest.** Fog with the GPU path, edge marking's polygon IDs,
   the remaster's sun shadows, box tests (unchanged: the game thread's
   shadow), the in-between scenes (off as an Old 3DS).

## Status

- 2026-12-11: measured; census tool; this plan.
- 2026-12-11, what was built (44ba44c, ea7d89d), not the design above:
  the GPU transforming object coordinates was measured first and saved
  ~4%: the CPU path's cheap rejection (outcodes, facing) had kept most
  polygons from the expensive steps, and the GPU path then lit and staged
  every one. Built instead: the CPU still transforms every vertex and
  rejects as before; a visible polygon of a long plain opaque run goes to
  the GPU path with its clip coordinates, each vertex once, the 3D's
  thread giving it the CPU path's own screen position and depth (the same
  functions: no depth fight with the CPU path's decals), the PICA
  clipping and drawing it from an index buffer. ~2/3 of a field scene's
  triangles; battles barely (skinned).
- On the console the GPU path alone changed nothing measurable: the 3D's
  drawing thread, lowest on core 0, got ~8% of it and drew 23% of the
  field's scenes. With it above the game's thread (ea7d89d) 98% are
  drawn, the game at 45-49 frames a second on a route, 21-29 in a battle,
  every scene drawn there too. The GPU path's savings now come out of the
  game's frames.
- Bugs found on the console: the fragment state's cache held the frame
  before's (the GPU path's draws took whatever the presents left: whole
  objects lighter and darker by scene); the fog cap's scan of the DS's
  rows and the texture pre-pass now take the GPU path's draws too.
- Next (the profiler, 2026-12-11): in a battle and a snowy town ~46-66%
  of the game's thread is the port's own frame code, mostly engine A's 2D
  (a partial redraw's setup as long as its lines); then the 3D commands'
  handling (~15-25%).
