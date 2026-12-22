#!/bin/sh
# zc's numbers: opening live with an hour of history, following live, and each kind of key.
# usage: make bench [ZQ=recording.zq]   (at least an hour long; default: the biggest one zqd made)
cd "$(dirname "$0")/.." || exit 1
ZQ=${1:-$(ls -S "${XDG_DATA_HOME:-$HOME/.local/share}"/zerochart/*.zq 2>/dev/null | head -1)}
[ -f "$ZQ" ] || { echo "no recording: make bench ZQ=file.zq"; exit 1; }
PORT=26170
B=bench/zcbench

./tests/zqplay -p $PORT -H 3600 "$ZQ" >/dev/null 2>&1 &
PLAY=$!
trap 'kill $PLAY 2>/dev/null' EXIT
sleep 0.5

echo "$ZQ, $(nproc) threads, $(uname -sr)"
for i in 1 2 3 4 5; do $B -w 5 -n 0 -- ./zc -p $PORT; done
for k in '^v' '<>' '-+' '][' 'cC'; do $B -n 30 -k "$k" -- ./zc -a 1000000 "$ZQ"; done
