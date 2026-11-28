#!/bin/sh
# tools/bench.sh <binary> [fake ms]: deterministic run (fake clock, sleeps free) -> wall seconds = pure computation
cd "$(dirname "$0")/.."
tools/cc.sh "LK_BASE=/work/port/out/base_en LK_FAKETIME=1 LK_MAXMS=${2:-40000} LK_SCRIPT='${CLICK:-25000}:click 320 175' sh -c 'S=\$(date +%s%N); timeout 300 $1 out/acer.bin >/dev/null 2>/tmp/e; E=\$(date +%s%N); grep host_exit /tmp/e | sed \"s/.*after//\"; echo wall \$(( (E - S) / 1000000 )) ms'"
