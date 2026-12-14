#!/bin/sh
# render2d_rec for the PC (see render2d_rec.c): a console's 2D recording
# played back, checked and timed.
set -e
PORT=$(cd "$(dirname "$0")/../.." && pwd)
ROOT=$(cd "$PORT/.." && pwd)
OUT=$PORT/build/host/gx3d_replay
mkdir -p "$OUT"
python3 "$PORT/tools/render2d_replay/gen_split32.py" "$PORT/nitro/include/nitro_port_render2d.h" "$OUT/rec_split32.h"
gcc -std=gnu99 -fgnu89-inline -fno-strict-aliasing -fno-short-enums -fshort-wchar -fsigned-char -fwrapv \
    -fno-aggressive-loop-optimizations -fno-delete-null-pointer-checks -O2 -g -w \
    -DSDK_ARM9 -DSDK_TS -DSDK_4M -DSDK_CODE_ARM -DSDK_FINALROM -DNNS_FINALROM -DSDK_PORT_3DS -DBLACK2 -DRENDER2D_REC \
    -I"$ROOT/lib/nitro/include" -I"$ROOT/lib/twl/include" -I"$ROOT/lib/nnsys/include" \
    -I"$PORT/nitro/include" -I"$PORT/pak/include" -I"$PORT/build/host/gen" -idirafter "$ROOT/include" \
    -I"$PORT/nitro/src" -I"$OUT" \
    "$PORT/tools/render2d_replay/render2d_rec.c" "$PORT/tools/render2d_replay/stubs_host.c" \
    -o "$OUT/render2d_rec"
echo "$OUT/render2d_rec"
