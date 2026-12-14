#!/bin/sh
# The bare ARM build of render2d_rec (a console 2D recording played back), for
# ../gx3d_replay/arm_profile.py --entry rec_entry:
# the 3DS program's compiler and flags, the 2D renderer, and MSL's memcpy.
set -e
PORT=$(cd "$(dirname "$0")/../.." && pwd)
ROOT=$(cd "$PORT/.." && pwd)
OUT=$PORT/build/host/gx3d_replay
DKA=${DEVKITARM:-/opt/devkitpro/devkitARM}
mkdir -p "$OUT"
python3 "$PORT/tools/render2d_replay/gen_split32.py" "$PORT/nitro/include/nitro_port_render2d.h" "$OUT/rec_split32.h"
"$DKA/bin/arm-none-eabi-gcc" -march=armv6k -mtune=mpcore -mfpu=vfp -mfloat-abi=hard -mtp=soft -marm \
    -std=gnu99 -fgnu89-inline -fno-strict-aliasing -fno-short-enums -fshort-wchar -fsigned-char -fwrapv \
    -fno-aggressive-loop-optimizations -fno-delete-null-pointer-checks -O2 -g -w \
    -fno-builtin -fno-tree-loop-distribute-patterns \
    -DSDK_ARM9 -DSDK_TS -DSDK_4M -DSDK_CODE_ARM -DSDK_FINALROM -DNNS_FINALROM -DSDK_PORT_3DS -DBLACK2 -D__3DS__ \
    -DRENDER2D_REPLAY_BARE \
    -I"$ROOT/lib/nitro/include" -I"$ROOT/lib/twl/include" -I"$ROOT/lib/nnsys/include" \
    -I"$PORT/nitro/include" -I"$PORT/pak/include" -I"$PORT/build/3ds/gen" -idirafter "$ROOT/include" \
    -I"$PORT/nitro/src" \
    -ffunction-sections -c "$ROOT/lib/msl/src/msl_mem.c" -o "$OUT/msl_mem.o"
"$DKA/bin/arm-none-eabi-gcc" -march=armv6k -mtune=mpcore -mfpu=vfp -mfloat-abi=hard -mtp=soft -marm \
    -std=gnu99 -fgnu89-inline -fno-strict-aliasing -fno-short-enums -fshort-wchar -fsigned-char -fwrapv \
    -fno-aggressive-loop-optimizations -fno-delete-null-pointer-checks -O2 -g -w \
    -fno-builtin -fno-tree-loop-distribute-patterns \
    -DSDK_ARM9 -DSDK_TS -DSDK_4M -DSDK_CODE_ARM -DSDK_FINALROM -DNNS_FINALROM -DSDK_PORT_3DS -DBLACK2 -D__3DS__ \
    -ffunction-sections -c "$ROOT/lib/msl/src/mem_funcs.c" -o "$OUT/mem_funcs.o"
# (the port's own C: with the builtins, as common.mk's PORT_OWN_CFLAGS)
"$DKA/bin/arm-none-eabi-gcc" -march=armv6k -mtune=mpcore -mfpu=vfp -mfloat-abi=hard -mtp=soft -marm \
    -std=gnu99 -fgnu89-inline -fno-strict-aliasing -fno-short-enums -fshort-wchar -fsigned-char -fwrapv \
    -fno-aggressive-loop-optimizations -fno-delete-null-pointer-checks -O2 -g -w \
    -fno-builtin -fno-tree-loop-distribute-patterns -fbuiltin \
    -DSDK_ARM9 -DSDK_TS -DSDK_4M -DSDK_CODE_ARM -DSDK_FINALROM -DNNS_FINALROM -DSDK_PORT_3DS -DBLACK2 -D__3DS__ \
    -DRENDER2D_REPLAY_BARE -DRENDER2D_REC \
    -I"$ROOT/lib/nitro/include" -I"$ROOT/lib/twl/include" -I"$ROOT/lib/nnsys/include" \
    -I"$PORT/nitro/include" -I"$PORT/pak/include" -I"$PORT/build/3ds/gen" -idirafter "$ROOT/include" \
    -I"$PORT/nitro/src" -I"$OUT" \
    -nostartfiles -Wl,-e,rec_entry -Wl,-Ttext=0x100000 -Wl,--gc-sections -ffunction-sections \
    "$PORT/tools/render2d_replay/render2d_rec.c" "$PORT/tools/render2d_replay/stubs.c" \
    "$OUT/msl_mem.o" "$OUT/mem_funcs.o" \
    -lm -lgcc -o "$OUT/render2d_rec_arm.elf"
echo "$OUT/render2d_rec_arm.elf"
