import sys,re,glob
# usage: xref.py 0xT [n]   -> callers of F_T in generated code (function names)
t=sys.argv[1].lower().replace('0x','')
for fn in sorted(glob.glob('out/gen/lk_gen_[0-9]*.c')):
    cur=None
    for line in open(fn):
        if line.startswith('void F_'): cur=line[5:line.index('(')]
        elif ('F_%s();'%t) in line or ('lk_call(0x%su)'%t) in line: print(cur)
