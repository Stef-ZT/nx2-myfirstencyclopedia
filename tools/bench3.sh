#!/bin/sh
# tools/bench3.sh <bin> <bin> ...: best of 3 alternating deterministic runs (60 s of fake game time, click at 40 s)
cd "$(dirname "$0")/.."
for b in "$@"; do echo 999999 > out/best_$(echo $b | tr / _); done
for i in 1 2 3; do for b in "$@"; do
  w=$(CLICK=40000 tools/bench.sh $b 60000 | sed -n 's/^wall \([0-9]*\) ms/\1/p'); f=out/best_$(echo $b | tr / _)
  [ "$w" -lt "$(cat $f)" ] && echo $w > $f
done; done
for b in "$@"; do echo "$b: best $(cat out/best_$(echo $b | tr / _)) ms"; done
