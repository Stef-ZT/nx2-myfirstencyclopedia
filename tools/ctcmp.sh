#!/bin/sh
# tools/ctcmp.sh <base> <first> <count>: call traces of the generated and the interpreter build, first difference
cd "$(dirname "$0")/.."
for v in gen int; do
  B=out/linux/lexikids; [ $v = int ] && B=out/linux-interp/lexikids
  tools/cc.sh "LK_BASE=$1 LK_FAKETIME=1 LK_CTRACE=$2,$3 LK_MAXMS=${MS:-20000} timeout 120 $B out/acer.bin" 2>&1 | grep "^c " > out/ct_$v.txt
done
python3 - <<'PY'
a=open('out/ct_gen.txt').read().split('\n'); b=open('out/ct_int.txt').read().split('\n')
print('lines', len(a), len(b))
for i,(x,y) in enumerate(zip(a,b)):
    if x!=y:
        print('first difference at line',i)
        for k in range(max(0,i-3),min(i+2,len(a),len(b))): print(' gen',a[k][:160]); print(' int',b[k][:160])
        break
else: print('no difference in', min(len(a),len(b)))
PY
