import sys, struct
a, b = open(sys.argv[1], 'rb').read(), open(sys.argv[2], 'rb').read()
RS = len(a) - 0x400000 - 4
names = 'eax ecx edx ebx esp ebp esi edi ret cf zf sf of'.split()
ra, rb = struct.unpack_from('<13I', a), struct.unpack_from('<13I', b)
print('cover', hex(struct.unpack_from('<I', a, RS)[0]), hex(struct.unpack_from('<I', b, RS)[0]))
print('regs differ:', [(n, hex(x), hex(y)) for n, x, y in zip(names, ra, rb) if x != y])
ma, mb = a[RS + 4:], b[RS + 4:]
diffs = [i for i in range(len(ma)) if ma[i] != mb[i]]
print('memory bytes differ:', len(diffs))
runs = []
for i in diffs:
    if runs and i - runs[-1][1] <= 8: runs[-1][1] = i
    else: runs.append([i, i])
for s, e in runs[:40]:
    print('%06x-%06x gen %s int %s' % (s, e, ma[s:e + 1][:16].hex(), mb[s:e + 1][:16].hex()))
