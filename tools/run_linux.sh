#!/bin/sh
# run the Linux test binary: tools/run_linux.sh <maxms> ["script"]   (env: SHOTS=<dir under out/>, LK_BASE, LK_SHOT_MS, EXTRA="VAR=x ...")
cd "$(dirname "$0")/.."
S=${SHOTS:-shots}
mkdir -p out/$S
exec tools/cc.sh "$EXTRA LK_BASE=${LK_BASE:-/work/port/out/base} LK_SHOTS=/work/port/out/$S LK_SHOT_MS=${LK_SHOT_MS:-1000} LK_MAXMS=$1 LK_SCRIPT='$2' timeout 600 ${BIN:-out/linux/lexikids} out/acer.bin"
