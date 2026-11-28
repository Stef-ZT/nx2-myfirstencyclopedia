import sys, capstone
img = open(sys.argv[1], 'rb').read(); start=int(sys.argv[2],0); n=int(sys.argv[3])
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_16)
for k,i in enumerate(md.disasm(img[start:], start)):
    print('%04x: %-20s %s %s' % (i.address, i.bytes.hex(), i.mnemonic, i.op_str))
    if k>=n: break
