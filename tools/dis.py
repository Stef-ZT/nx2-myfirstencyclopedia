#!/usr/bin/env python3
import sys, capstone
img = open(sys.argv[1], 'rb').read()
start = int(sys.argv[2], 0); n = int(sys.argv[3]) if len(sys.argv) > 3 else 40
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
c = 0
for i in md.disasm(img[start:start+n*16], start):
    print('%06x: %-24s %s %s' % (i.address, i.bytes.hex(), i.mnemonic, i.op_str)); c += 1
    if c >= n: break
