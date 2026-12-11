#!/bin/sh
# The bare ARM build of gx3d_replay, for arm_profile.py: the 3DS program's
# compiler and flags, the engine, and the port's own memcpy (MSL's).
set -e
PORT=$(cd "$(dirname "$0")/../.." && pwd)
ROOT=$(cd "$PORT/.." && pwd)
OUT=$PORT/build/host/gx3d_replay
DKA=${DEVKITARM:-/opt/devkitpro/devkitARM}
mkdir -p "$OUT"
"$DKA/bin/arm-none-eabi-gcc" -march=armv6k -mtune=mpcore -mfpu=vfp -mfloat-abi=hard -mtp=soft -marm \
    -std=gnu99 -fgnu89-inline -fno-strict-aliasing -fno-short-enums -fshort-wchar -fsigned-char -fwrapv \
    -fno-aggressive-loop-optimizations -fno-delete-null-pointer-checks -O2 -g -w \
    -fno-builtin -fno-tree-loop-distribute-patterns \
    -DSDK_ARM9 -DSDK_TS -DSDK_4M -DSDK_CODE_ARM -DSDK_FINALROM -DNNS_FINALROM -DSDK_PORT_3DS -DBLACK2 -D__3DS__ \
    -DGX3D_REPLAY_BARE ${GX3D_CFLAGS} \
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
    -DGX3D_REPLAY_BARE ${GX3D_CFLAGS} \
    -I"$ROOT/lib/nitro/include" -I"$ROOT/lib/twl/include" -I"$ROOT/lib/nnsys/include" \
    -I"$PORT/nitro/include" -I"$PORT/pak/include" -I"$PORT/build/3ds/gen" -idirafter "$ROOT/include" \
    -I"$PORT/nitro/src" \
    -nostartfiles -Wl,-e,replay_entry -Wl,-Ttext=0x100000 -Wl,--gc-sections -ffunction-sections \
    "$PORT/tools/gx3d_replay/gx3d_replay.c" "$PORT/tools/gx3d_replay/stubs_bare.c" \
    "$PORT/nitro/src/port_gx3d.c" "$PORT/nitro/src/port_gx3d_vertex.c" "$PORT/nitro/src/port_gx3d_mailbox.c" "$PORT/nitro/src/port_gx3d_edge.c" \
    "$OUT/msl_mem.o" "$OUT/mem_funcs.o" \
    -lm -lgcc -o "$OUT/gx3d_replay_arm.elf"
echo "$OUT/gx3d_replay_arm.elf"
