#!/bin/sh
# render2d_replay for the PC (see render2d_replay.c): its scroll test.
set -e
PORT=$(cd "$(dirname "$0")/../.." && pwd)
ROOT=$(cd "$PORT/.." && pwd)
OUT=$PORT/build/host/gx3d_replay
mkdir -p "$OUT"
gcc -std=gnu99 -fgnu89-inline -fno-strict-aliasing -fno-short-enums -fshort-wchar -fsigned-char -fwrapv \
    -fno-aggressive-loop-optimizations -fno-delete-null-pointer-checks -O2 -g -w \
    -DSDK_ARM9 -DSDK_TS -DSDK_4M -DSDK_CODE_ARM -DSDK_FINALROM -DNNS_FINALROM -DSDK_PORT_3DS -DBLACK2 \
    -I"$ROOT/lib/nitro/include" -I"$ROOT/lib/twl/include" -I"$ROOT/lib/nnsys/include" \
    -I"$PORT/nitro/include" -I"$PORT/pak/include" -I"$PORT/build/host/gen" -idirafter "$ROOT/include" \
    -I"$PORT/nitro/src" \
    "$PORT/tools/render2d_replay/render2d_replay.c" "$PORT/tools/render2d_replay/stubs_host.c" \
    "$PORT/nitro/src/port_render2d.c" -o "$OUT/render2d_replay"
echo "$OUT/render2d_replay"
