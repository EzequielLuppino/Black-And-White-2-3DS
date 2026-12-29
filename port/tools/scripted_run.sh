#!/bin/bash
# scripted_run.sh OUT.log [app=FILE] [env=FILE] [save=FILE] [input=FILE]
#
# One scripted walk on the console, no one at it. The files given are
# uploaded and each checked (size and FNV-1a), the game (re)launched, its
# playback (PORT_PAD_PLAY=1 PORT_PAD_PLAY_ONCE=1) waited on until done, and
# its log fetched to OUT.log. Either end works:
#   - the game running (its debug network console, port 8080, a PORT_NET=1
#     build): uploads through it, then GET /restart;
#   - bw2-host running (port/tools/bw2_host, port 8081; the game's
#     PORT_QUIT_LAUNCH=/3ds/bw2-host.3dsx closes into it): uploads through
#     it, then the game launched from it.
# save= is the walk's start, the same each run (with the game running it's
# put in place at the next start: black2.sav.next). With PORT_PAD_PLAY_QUIT=1
# the game closes once its log is fetched (into bw2-host, ready for the
# next run); KEEP=1 fetches it with /log-keep instead, the game left
# running. HOST=ip (default 192.168.1.11), TIMEOUT=seconds (default 900).
set -u
# (one run at a time: two scripts on the game's console, one's GET /log
# closed the other's game, 2026-12-29)
exec 9>"${TMPDIR:-/tmp}/scripted_run.lock"
flock -n 9 || { echo "another scripted_run.sh is running"; exit 3; }
out=$1; shift
IP=${HOST:-192.168.1.11}
G=http://$IP:8080
K=http://$IP:8081
D=3ds/Black-And-White-2-3DS
TIMEOUT=${TIMEOUT:-900}
game_up() { curl -s --max-time 5 $G/ 2>/dev/null | grep -q '^Black and White 2'; }
host_up() { curl -s --max-time 5 $K/ 2>/dev/null | grep -q '^bw2-host'; }
fnv() { python3 -c 'import os,sys
h=2166136261
for b in open(sys.argv[1],"rb").read(): h=((h^b)*16777619)&0xffffffff
print("%d %08x"%(os.path.getsize(sys.argv[1]),h))' "$1"; }
put() { # local file, upload URL, its sum's URL
  local want got try
  want=$(fnv "$1")
  for try in 1 2 3 4 5; do
    curl -s --max-time 300 -T "$1" "$2" >/dev/null
    got=$(curl -s --max-time 120 "$3")
    [ "$got" = "$want" ] && { echo "put ${2##*/}: $want, checked"; return 0; }
    echo "put ${2##*/}: try $try: wanted '$want', got '$got'"; sleep 3
  done
  return 1
}
# (a game whose walk is done is closing, after the last run's log: wait for
# what it closes into rather than talk to it)
for i in $(seq 30); do
  curl -s --max-time 5 $G/ 2>/dev/null | grep -q '^playback: done' || break
  sleep 2
done
until game_up || host_up; do echo "waiting for the game's network console or bw2-host"; sleep 10; done
if game_up; then via=game; else via=host; fi
echo "through: $via"
for a in "$@"; do
  f=${a#*=}
  case $a in
    app=*)   n=Black-And-White-2-3DS.3dsx; g=app.3dsx;;
    env=*)   n=env.txt; g=env.txt;;
    save=*)  n=black2.sav; g=black2.sav;;
    input=*) n=input-play.bin; g=input-play.bin;;
    *) echo "unknown: $a"; exit 2;;
  esac
  if [ $via = game ]; then
    s=$n; [ $n = black2.sav ] && s=black2.sav.next
    put "$f" $G/$g $G/sum/$s || exit 1
  else
    put "$f" $K/file/$D/$n $K/sum/$D/$n || exit 1
  fi
done
if [ $via = game ]; then
  curl -s --max-time 10 $G/restart
  # (the old one gone, then the new one up)
  for i in $(seq 60); do game_up || break; sleep 1; done
else
  curl -s --max-time 10 $K/launch/$D/Black-And-White-2-3DS.3dsx
fi
for i in $(seq 120); do game_up && break; sleep 2; done
game_up && echo "the game is up" || echo "the game hasn't come up (a crash? check the console)"
t0=$(date +%s)
until st=$(curl -s --max-time 5 $G/) && echo "$st" | grep -q '^playback: done'; do
  if [ $(( $(date +%s) - t0 )) -gt $TIMEOUT ]; then echo "timed out; status: ${st:-no answer}"; break; fi
  sleep 15
done
echo "$st" | grep '^playback'
logpath=log; [ "${KEEP:-0}" = 1 ] && logpath=log-keep
# (taken once it has the playback's end in it: the game may close as the
# answer ends, and curl call that an error; never retried into the next run)
for try in $(seq 20); do
  curl -s --max-time 120 -o "$out" $G/$logpath
  grep -q '^\[debug\] pad playback done' "$out" 2>/dev/null && break
  # (cut short and the game closed after it: the whole log from the card,
  # through bw2-host)
  if ! game_up && host_up; then
    curl -s --max-time 120 -o "$out" $K/file/$D/log.txt
    grep -q '^\[debug\] pad playback done' "$out" 2>/dev/null && { echo "the log taken from the card (bw2-host)"; break; }
  fi
  [ $try = 20 ] && { echo "no whole log fetched"; exit 1; }
  sleep 5
done
echo "log: $out ($(wc -c <"$out") bytes)"
grep '^\[debug\] pad play' "$out"
python3 "$(dirname "$0")/stutter.py" "$out"
