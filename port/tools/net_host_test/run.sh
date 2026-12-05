#!/bin/sh
# The virtual access point's network (port/nitro/src/platform/net_3ds.c) on the PC: DHCP, a DNS query to Kaeru WFC's
# server, and a TCP connection with an HTTP request to the Nintendo WFC connection test, as the game's conntest does.
# Needs a C compiler and the internet. Exit 0 when the test server's answer arrives whole.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${TMPDIR:-/tmp}/net_host_test
cc -O1 -g -I"$HERE/inc" "$HERE/client.c" "$HERE/../../nitro/src/platform/net_3ds.c" -o "$OUT" -lpthread
exec "$OUT"
