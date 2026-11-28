#!/bin/sh
# tools/dumpcmp.sh <n> <base>: dump guest state at the n-th API call in the generated and the interpreter build, compare
cd "$(dirname "$0")/.."
for v in gen int; do
  B=out/linux/lexikids; [ $v = int ] && B=out/linux-interp/lexikids
  tools/cc.sh "LK_BASE=$2 LK_DUMPAT=$1 LK_DUMPFILE=/work/port/out/dump_$v.bin LK_MAXMS=20000 timeout 60 $B out/acer.bin" >/dev/null 2>&1
done
python3 tools/dumpdiff.py out/dump_gen.bin out/dump_int.bin
