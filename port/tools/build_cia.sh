#!/bin/sh
# Builds port/build/3ds/game/Black-And-White-2-3DS.cia, an installable title, from the 3DS build's ELF
# (make -C port TARGET=3ds first). Needs makerom (3DSGuy's Project_CTR) and bannertool (carstene1ns's), on the
# PATH or named by MAKEROM and BANNERTOOL, and Python 3 for the banner's (silent) sound. The title uses the same
# sdmc:/3ds/Black-And-White-2-3DS/ folder as the .3dsx: its save, settings and data.
#
#   sh port/tools/build_cia.sh            the flat banner (port/game/cia/banner.png, the project's art)
#   sh port/tools/build_cia.sh ROM.nds    the animated 3D banner, its Kyurem from your ROM
#                                         (port/tools/banner3d): that .cia is yours alone, never share it
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=$ROOT/port/build/3ds/game
CIA=$ROOT/port/game/cia
MAKEROM=${MAKEROM:-makerom}
BANNERTOOL=${BANNERTOOL:-bannertool}
ICON=${APP_ICON:-$DEVKITPRO/libctru/default_icon.png}

[ -f "$OUT/Black-And-White-2-3DS.elf" ] || { echo "no $OUT/Black-And-White-2-3DS.elf: build the port first" >&2; exit 1; }
[ -f "$ICON" ] || { echo "no icon $ICON: set DEVKITPRO or APP_ICON" >&2; exit 1; }
WORK=$OUT/cia-work
mkdir -p "$WORK"
python3 -c "
import wave, sys
w = wave.open(sys.argv[1], 'wb'); w.setnchannels(1); w.setsampwidth(2); w.setframerate(22050)
w.writeframes(bytes(2 * 22050)); w.close()" "$WORK/silent.wav"
ROM=${1:-${BANNER_ROM:-}}
if [ -n "$ROM" ]; then
    python3 "$ROOT/port/tools/banner3d/make_banner.py" --rom "$ROM" -o "$WORK/banner.bnr"
else
    "$BANNERTOOL" makebanner -i "$CIA/banner.png" -a "$WORK/silent.wav" -o "$WORK/banner.bnr"
fi
"$BANNERTOOL" makesmdh -s "Black and White 2 3DS" -l "Pokemon Black 2 and White 2, native on the 3DS" \
    -p "Black and White 2 3DS" -i "$ICON" -o "$WORK/icon.icn"
"$MAKEROM" -f cia -o "$OUT/Black-And-White-2-3DS.cia" -target t -elf "$OUT/Black-And-White-2-3DS.elf" \
    -rsf "$CIA/pokebw2.rsf" -banner "$WORK/banner.bnr" -icon "$WORK/icon.icn"
echo "built $OUT/Black-And-White-2-3DS.cia"
