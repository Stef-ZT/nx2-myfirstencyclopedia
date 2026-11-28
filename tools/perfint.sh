#!/bin/sh
# tools/perfint.sh [cpus]: 60 s English run (title -> tree) with the interpreter build; prints busy time and frame counts
cd "$(dirname "$0")/.."
DOCKER_CPUS=$1 DOCKER_QUOTA=$2 tools/cc.sh "LK_BASE=/work/port/out/base_en LK_MAXMS=60000 LK_APISTATS=1 LK_WAVELOG=1 LK_SCRIPT='25000:click 320 175' timeout 150 ${BIN:-out/linux-interp/lexikids} out/acer.bin" > out/perf.log 2>&1
echo "$(grep -o "audio gaps.*" out/perf.log) | $(grep host_exit out/perf.log | sed 's/.*after//') | $(grep -E 'apistat .* (SetDIBitsToDevice|waveOutWrite)$' out/perf.log | awk '{printf "%s=%s ", $3, $2}')"
