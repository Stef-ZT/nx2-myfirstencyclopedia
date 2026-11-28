# smfinfo.py files... : format, tracks, division, length (s), first track/text names, programs used
import sys,struct
def var(d,i):
    v=0
    while True:
        b=d[i]; i+=1; v=(v<<7)|(b&0x7f)
        if not b&0x80: return v,i
for fn in sys.argv[1:]:
    d=open(fn,'rb').read()
    fmt,ntrk,div=struct.unpack('>HHH',d[8:14]); p=14; evs=[]; names=[]; progs=set()
    for t in range(ntrk):
        ln=struct.unpack('>I',d[p+4:p+8])[0]; q=p+8; end=q+ln; tick=0; run=0
        while q<end:
            dt,q=var(d,q); tick+=dt; st=d[q]
            if st&0x80: q+=1
            else: st=run
            if st==0xff:
                ty=d[q]; q+=1; ml,q=var(d,q)
                if ty==0x51: evs.append((tick,struct.unpack('>I',b'\0'+d[q:q+3])[0]))
                if ty in (3,1) and len(names)<3: names.append(d[q:q+ml].decode('latin1'))
                q+=ml
                if ty==0x2f: break
            elif st in (0xf0,0xf7):
                ml,q=var(d,q); q+=ml
            else:
                run=st; n=1 if st&0xe0==0xc0 else 2
                if st&0xf0==0xc0: progs.add(d[q] if st&15!=9 else -1)
                q+=n
        evs.append((tick,None)); p+=8+ln
    evs.sort(key=lambda e:(e[0], e[1] is None)); us=0; last=0; tempo=500000
    for tk,tp in evs:
        us+=(tk-last)*tempo/div; last=tk
        if tp: tempo=tp
    print('%-22s f%d trk%2d div%4d %6.1fs %s progs %s'%(fn.split('/')[-1],fmt,ntrk,div,us/1e6,names[:2],sorted(progs)))
