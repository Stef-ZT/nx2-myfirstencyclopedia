#!/usr/bin/env python3
"""Extract the 32-bit flat image bound into a Watcom Win386 NE executable (REX 'MQ' format)."""
import struct, sys, json
src, out = sys.argv[1], sys.argv[2]
d = open(src, 'rb').read()
mq = d.find(b'MQ', 0x9000)
h = d[mq:mq+0x20]
lastpg, pages, nrel, hdrpara, mindata, maxdata = struct.unpack('<HHHHHH', h[2:14])
esp, csum, eip, reloff = struct.unpack('<IHIH', h[14:26])
size = (pages-1)*512 + (lastpg if lastpg else 512)
hdr = hdrpara*16
img = d[mq+hdr: mq+size]
rels = [struct.unpack('<I', d[mq+reloff+i*4: mq+reloff+i*4+4])[0] for i in range(nrel)]
info = dict(mq=mq, size=size, hdr=hdr, imglen=len(img), nrel=nrel, mindata=mindata, maxdata=maxdata,
            esp=esp, eip=eip, rel_hi=sorted(set(r >> 31 for r in rels)), rel_max=max(r & 0x7fffffff for r in rels))
print(json.dumps(info, indent=1))
open(out + '.bin', 'wb').write(img)
json.dump(dict(info=info, relocs=rels), open(out + '.json', 'w'))
