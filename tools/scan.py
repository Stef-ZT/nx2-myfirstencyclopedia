import capstone, sys, collections
img=open('out/acer.bin','rb').read()
md=capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
cnt=collections.Counter(); ex={}
pc=0; end=0xa3000
while pc<end:
    got=False
    for i in md.disasm(img[pc:min(end,pc+4096)],pc):
        got=True; pc=i.address+i.size
        m=i.mnemonic
        if m in('lcall','ljmp','int','retf','iretd','int3','in','out','lgs','lfs','lss','lds') :
            k=m+' '+i.op_str; cnt[k]+=1; ex.setdefault(k,[]).append(i.address)
    if not got: pc+=1
for k,v in cnt.most_common(80): print(v,k,[hex(a) for a in ex[k][:6]])
