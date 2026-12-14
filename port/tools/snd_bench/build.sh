#!/bin/sh
# snd_bench on the PC (checksums and times) and bare for arm_profile.py.
set -e
PORT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=$PORT/build/host/snd_bench
DKA=${DEVKITARM:-/opt/devkitpro/devkitARM}
mkdir -p "$OUT"
FLAGS="-std=gnu99 -fno-strict-aliasing -fno-short-enums -fsigned-char -fwrapv -fno-aggressive-loop-optimizations -fno-delete-null-pointer-checks -O2 -g -w"
gcc $FLAGS -I"$PORT/nitro/include" "$PORT/tools/snd_bench/snd_bench.c" "$PORT/nitro/src/port_sound_chip.c" -o "$OUT/snd_bench"
"$DKA/bin/arm-none-eabi-gcc" -march=armv6k -mtune=mpcore -mfpu=vfp -mfloat-abi=hard -mtp=soft -marm $FLAGS \
    -DSND_BENCH_BARE -I"$PORT/nitro/include" -nostartfiles -Wl,-e,snd_entry -Wl,-Ttext=0x100000 \
    "$PORT/tools/snd_bench/snd_bench.c" "$PORT/nitro/src/port_sound_chip.c" -lgcc -lc -o "$OUT/snd_bench_arm.elf"
echo "$OUT/snd_bench $OUT/snd_bench_arm.elf"
