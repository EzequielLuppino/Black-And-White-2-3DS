#!/bin/sh
# Builds gx3d_replay (see gx3d_replay.c) into port/build/host/gx3d_replay.
# PROFILE=1 builds it for gprof. GX3D_CFLAGS=... adds compiler flags; the
# vertex census: GX3D_CFLAGS=-DGX3D_CENSUS GX3D_EXTRA_SRCS=port/tools/gx3d_replay/census.c
set -e
PORT=$(cd "$(dirname "$0")/../.." && pwd)
ROOT=$(cd "$PORT/.." && pwd)
OUT=$PORT/build/host/gx3d_replay
mkdir -p "$OUT"
EXTRA=
[ "${PROFILE:-0}" = 1 ] && EXTRA="-pg"
gcc -std=gnu99 -fgnu89-inline -fno-strict-aliasing -fno-short-enums -fshort-wchar -fsigned-char -fwrapv \
    -fno-aggressive-loop-optimizations -fno-delete-null-pointer-checks -O2 -g $EXTRA ${GX3D_CFLAGS} -w \
    -DSDK_ARM9 -DSDK_TS -DSDK_4M -DSDK_CODE_ARM -DSDK_FINALROM -DNNS_FINALROM -DSDK_PORT_3DS -DBLACK2 \
    -I"$ROOT/lib/nitro/include" -I"$ROOT/lib/twl/include" -I"$ROOT/lib/nnsys/include" \
    -I"$PORT/nitro/include" -I"$PORT/pak/include" -I"$PORT/build/host/gen" -idirafter "$ROOT/include" \
    -I"$PORT/nitro/src" \
    "$PORT/tools/gx3d_replay/gx3d_replay.c" "$PORT/tools/gx3d_replay/stubs.c" \
    "$PORT/nitro/src/port_gx3d.c" "$PORT/nitro/src/port_gx3d_vertex.c" "$PORT/nitro/src/port_gx3d_mailbox.c" "$PORT/nitro/src/port_gx3d_edge.c" \
    ${GX3D_EXTRA_SRCS} \
    -lm -o "$OUT/gx3d_replay"
echo "$OUT/gx3d_replay"
