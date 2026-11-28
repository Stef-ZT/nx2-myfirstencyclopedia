# disassemble the segments of a Win16 NE program with relocations resolved (Wine spec names)
import struct, re, sys, capstone
exe, outdir, specdir = sys.argv[1], sys.argv[2], sys.argv[3]
names = {}
for m, f in {'KERNEL': 'krnl386.exe16.spec', 'USER': 'user.exe16.spec', 'GDI': 'gdi.exe16.spec', 'MMSYSTEM': 'mmsystem.dll16.spec'}.items():
    for line in open(specdir + '/' + f):
        mm = re.match(r'\s*(\d+)\s+(\S+)\s+(?:-\S+\s+)*(\w+)', line)
        if mm: names[(m, int(mm.group(1)))] = mm.group(3)
d = open(exe, 'rb').read()
ne = struct.unpack_from('<H', d, 0x3c)[0]; h = d[ne:ne + 64]
segcnt, modcnt = struct.unpack_from('<HH', h, 0x1c)
segtab, rsrctab, resnam, modref, impnam = struct.unpack_from('<HHHHH', h, 0x22); align = struct.unpack_from('<H', h, 0x32)[0]
mods = []
for i in range(modcnt):
    o = struct.unpack_from('<H', d, ne + modref + i * 2)[0]; l = d[ne + impnam + o]; mods.append(d[ne + impnam + o + 1:ne + impnam + o + 1 + l].decode())
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_16)
for s in range(segcnt):
    off, sz, fl, minal = struct.unpack_from('<HHHH', d, ne + segtab + s * 8); off <<= align
    code = bytearray(d[off:off + sz]); ann = {}
    if fl & 0x100:
        r = off + sz; n = struct.unpack_from('<H', d, r)[0]
        for k in range(n):
            st, ft, so, a, b = struct.unpack_from('<BBHHH', d, r + 2 + k * 8)
            t = ft & 3
            if t == 0: desc = 'seg%d:%04x' % (a, b) if a != 0xff else 'entry%d' % b
            elif t == 1: desc = '%s.%s' % (mods[a - 1], names.get((mods[a - 1], b), b))
            elif t == 2: desc = 'name'
            else: desc = 'osfix%d' % a
            o = so
            while True:
                ann[o] = '%s[%d]' % (desc, st)
                if ft & 4 or o >= len(code): break
                nx = struct.unpack_from('<H', code, o)[0]
                if nx == 0xffff or nx == o: break
                o = nx
    if fl & 1:
        open('%s/seg%d.data' % (outdir, s + 1), 'wb').write(code); continue
    with open('%s/seg%d.asm' % (outdir, s + 1), 'w') as f:
        pos = 0
        while pos < len(code):
            got = False
            for i in md.disasm(bytes(code[pos:]), pos):
                a = ''
                for o in range(i.address, i.address + i.size):
                    if o in ann: a += ' ; ' + ann[o]
                f.write('%04x: %-16s %s %s%s\n' % (i.address, i.bytes.hex(), i.mnemonic, i.op_str, a))
                pos = i.address + i.size; got = True
            if pos < len(code):
                f.write('%04x: db %02x\n' % (pos, code[pos])); pos += 1
