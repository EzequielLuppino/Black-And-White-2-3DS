#!/bin/bash
# Test on the console without anyone at it, through the game's network
# console (a PORT_DEBUG=1 PORT_NET=1 build; game/app/debug/debug_net.c).
#
#   console.sh status                 the game's answer (its frame count)
#   console.sh log [OUT]              the log (default: log.txt here)
#   console.sh push [3DSX]            a new build (default: the one just built)
#   console.sh env FILE               a new env.txt
#   console.sh restart                the game run again (a pushed build with it)
#   console.sh wait [SECS]            until the game answers (default: 120 s)
#   console.sh run TAG SECS [ENV]     push the build (and ENV), restart, wait,
#                                     let it run SECS seconds, save the log to
#                                     build/hwlogs/TAG.txt
#
# CONSOLE (the 3DS's IP address, required) and CONSOLE_PORT (8080) say where it is.
# Only once the game is up on the console with a PORT_NET build does this
# work; the first such build goes on by hand (ftpd).
set -u
HOST=${CONSOLE:?set CONSOLE to the IP address of the 3DS}
PORT=${CONSOLE_PORT:-8080}
URL="http://$HOST:$PORT"
HERE=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$HERE/build/3ds/game/Black-And-White-2-3DS.3dsx"
CURL=(curl -sS --fail --connect-timeout 5 --retry 12 --retry-delay 5 --retry-connrefused --retry-all-errors)

status() { curl -sS --fail --connect-timeout 3 --max-time 10 "$URL/"; }

wait_up() {
    local secs=${1:-120} t=0
    while [ "$t" -lt "$secs" ]; do
        if status >/dev/null 2>&1; then
            status | head -1
            return 0
        fi
        sleep 3
        t=$((t + 3))
    done
    echo "the console didn't answer in $secs s" >&2
    return 1
}

case "${1:-}" in
status) status ;;
log) "${CURL[@]}" -o "${2:-log.txt}" "$URL/log" && echo "log: ${2:-log.txt} ($(wc -l <"${2:-log.txt}") lines)" ;;
push)
    f=${2:-$BUILD}
    "${CURL[@]}" -T "$f" "$URL/app.3dsx" && echo "pushed $f ($(stat -c %s "$f") bytes)"
    ;;
env) "${CURL[@]}" -T "$2" "$URL/env.txt" ;;
restart) "${CURL[@]}" "$URL/restart" ;;
wait) wait_up "${2:-120}" ;;
run)
    tag=$2 secs=$3 envf=${4:-}
    out="$HERE/build/hwlogs/$tag.txt"
    mkdir -p "$HERE/build/hwlogs"
    "$0" push || exit 1
    if [ -n "$envf" ]; then "$0" env "$envf" || exit 1; fi
    "$0" restart || exit 1
    # (the old game takes a few seconds to close: wait for it to go away)
    sleep 8
    wait_up 180 || exit 1
    sleep "$secs"
    "$0" log "$out" || exit 1
    grep -m1 'build' "$out"
    ;;
*)
    sed -n '2,20p' "$0"
    exit 2
    ;;
esac
