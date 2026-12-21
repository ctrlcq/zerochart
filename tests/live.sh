#!/bin/sh
# The whole chain against real Binance: zqd, four clients for a while, then every check.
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

"$zqd" -o "$out" -p 2618 -H 60 -t $((secs + 25)) $flags 2>"$out/zqd.log" &
relay=$!
sleep 4
./tests/zqtail -p 2618 -t "$secs" -w "$out/received.zq" -q >"$out/a.log" 2>&1 &
a=$!
./tests/zqtail -p 2618 -t "$secs" -q >"$out/b.log" 2>&1 &
b=$!
sleep 5                         # one that joins late, mid-stream
./tests/zqtail -p 2618 -t "$((secs - 5))" -q >"$out/c.log" 2>&1 &
c=$!
sleep $((secs / 2))             # one that wants the last 10 seconds too
./tests/zqtail -p 2618 -t "$((secs - 5 - secs / 2))" -H 10 -w "$out/history.zq" -q >"$out/d.log" 2>&1 &
d=$!

fail=0
wait $a || fail=1
wait $b || fail=1
wait $c || fail=1
wait $d || fail=1
kill -INT $relay
wait $relay || fail=1

for f in a b c d; do echo "-- client $f"; cat "$out/$f.log"; done
echo "-- zqd"; cat "$out/zqd.log"
rec=$(ls "$out"/BTCUSDT-*.zq | head -n 1)       # all of these at once
./tests/zqcheck "$out/received.zq" >"$out/1.log" 2>&1 & p1=$!
./tests/zqcheck "$out/history.zq" >"$out/2.log" 2>&1 & p2=$!
./tests/zqcheck "$rec" >"$out/3.log" 2>&1 & p3=$!
./tests/heatcheck "$rec" 60 >"$out/4.log" 2>&1 & p4=$!
for p in $p1 $p2 $p3 $p4; do wait $p || fail=1; done
echo "-- what client a received"; tail -n 3 "$out/1.log"
echo "-- what client d received"; tail -n 3 "$out/2.log"
echo "-- what zqd recorded"; tail -n 3 "$out/3.log"
echo "-- zc going back and forth through it"; cat "$out/4.log"
[ $fail = 0 ] && echo "live: ok" || echo "live: FAIL"
exit $fail
