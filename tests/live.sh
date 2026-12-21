#!/bin/sh
# The whole chain against real Binance: zqd, three clients for a while, then every check.
# usage: tests/live.sh [seconds] [zqd binary] [more zqd flags]
set -u
cd "$(dirname "$0")/.."
make -s tests/zqtail tests/zqcheck tests/heatcheck || exit 1
secs=${1:-45}
zqd=${2:-./zqd}
flags=${3:-}
out=tests/out/live
rm -rf "$out"
mkdir -p "$out"

"$zqd" -o "$out" -p 2618 -t $((secs + 25)) $flags 2>"$out/zqd.log" &
relay=$!
sleep 4
./tests/zqtail -p 2618 -t "$secs" -w "$out/received.zq" -q >"$out/a.log" 2>&1 &
a=$!
./tests/zqtail -p 2618 -t "$secs" -q >"$out/b.log" 2>&1 &
b=$!
sleep 5                         # one that joins late, mid-stream
./tests/zqtail -p 2618 -t "$((secs - 5))" -q >"$out/c.log" 2>&1 &
c=$!

fail=0
wait $a || fail=1
wait $b || fail=1
wait $c || fail=1
kill -INT $relay
wait $relay || fail=1

for f in a b c; do echo "-- client $f"; cat "$out/$f.log"; done
echo "-- zqd"; cat "$out/zqd.log"
echo "-- what client a received"
./tests/zqcheck "$out/received.zq" | tail -n 3 || fail=1
echo "-- what zqd recorded"
./tests/zqcheck "$out"/BTCUSDT-*.zq | tail -n 3 || fail=1
echo "-- zc going back and forth through it"
./tests/heatcheck "$out"/BTCUSDT-*.zq 60 || fail=1
[ $fail = 0 ] && echo "live: ok" || echo "live: FAIL"
exit $fail
