# list instructions containing self-modified bytes: smc_sites.py acer.bin smc.txt
import sys, capstone as C
img = open(sys.argv[1], 'rb').read()
pat = set()
for l in open(sys.argv[2]):
    n, a = l.split(); a = int(a, 16)
    for k in range(int(n) // 8): pat.add(a + k)
md = C.Cs(C.CS_ARCH_X86, C.CS_MODE_32); md.detail = True
# decode linearly through the code regions with patches
for lo, hi in ((0x5b800, 0x5bc00), (0x73c00, 0x74200)):
    for ins in md.disasm(img[lo:hi], lo):
        hit = [b for b in range(ins.address, ins.address + ins.size) if b in pat]
        if hit:
            e = ins
            print('%06x %-22s %-40s hit=%s imm@%d/%d disp@%d/%d' % (ins.address, ins.bytes.hex(), ins.mnemonic + ' ' + ins.op_str,
                  ','.join('+%d' % (b - ins.address) for b in hit), e.imm_offset, e.imm_size, e.disp_offset, e.disp_size))
