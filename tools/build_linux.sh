#!/bin/sh
# re-lift and rebuild the Linux test binary
cd "$(dirname "$0")/.."
tools/run.sh tools/lift.py out/acer.bin out/acer.json out/covers_named.json out/gen tools/extra_entries.txt 2>&1 | tail -1 | cut -c1-60
tools/cc.sh 'make -f Makefile.linux -j10 >out/build.log 2>&1; r=$?; grep -E "error" out/build.log | head -20; exit $r'
