import struct,sys
d=open(sys.argv[1],'rb').read()
ne=struct.unpack('<H',d[0x3c:0x3e])[0]; h=d[ne:ne+64]
segcnt,modcnt=struct.unpack('<HH',h[0x1c:0x20])
segtab,rsrctab,resnam,modref,impnam=struct.unpack('<HHHHH',h[0x22:0x2c]); align=struct.unpack('<H',h[0x32:0x34])[0]
mods=[]
for i in range(modcnt):
    o=struct.unpack('<H',d[ne+modref+i*2:ne+modref+i*2+2])[0]; l=d[ne+impnam+o]; mods.append(d[ne+impnam+o+1:ne+impnam+o+1+l].decode())
for s in range(segcnt):
    off,sz,fl,minal=struct.unpack('<HHHH',d[ne+segtab+s*8:ne+segtab+s*8+8]); off<<=align
    if not fl&0x100: continue
    r=off+(sz or 0x10000); n=struct.unpack('<H',d[r:r+2])[0]
    for k in range(n):
        st,ft,so,a,b=struct.unpack('<BBHHH',d[r+2+k*8:r+10+k*8])
        if ft&3==1: print('seg%d off %04x stype %d IMPORD %s.%d'%(s+1,so,st,mods[a-1],b))
        elif ft&3==2:
            l=d[ne+impnam+b]; print('seg%d off %04x stype %d IMPNAME %s.%s'%(s+1,so,st,mods[a-1],d[ne+impnam+b+1:ne+impnam+b+1+l].decode()))
        else: print('seg%d off %04x stype %d INT seg %d off %x ft %d'%(s+1,so,st,a,b,ft))
