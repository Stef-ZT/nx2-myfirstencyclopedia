import capstone, sys, collections, re
img=open('out/acer.bin','rb').read()
lo,hi=int(sys.argv[1],0),int(sys.argv[2],0)
md=capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
pc=0; end=0xa3000; hits=collections.defaultdict(list)
while pc<end:
    got=False
    for i in md.disasm(img[pc:min(end,pc+4096)],pc):
        got=True; pc=i.address+i.size
        for m in re.finditer(r'0x([0-9a-f]+)',i.op_str):
            v=int(m.group(1),16)
            if lo<=v<hi: hits[v].append('%x:%s %s'%(i.address,i.mnemonic,i.op_str))
    if not got: pc+=1
for v in sorted(hits): print(hex(v),len(hits[v]),hits[v][:4])
