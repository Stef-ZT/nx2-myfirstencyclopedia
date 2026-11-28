# sheet.py out.png cols scale in1.ppm in2.ppm ...   (contact sheet, no dependencies)
import sys,zlib,struct
outp,cols,sc=sys.argv[1],int(sys.argv[2]),int(sys.argv[3])
def rd(p):
    d=open(p,'rb').read(); parts=d.split(b'\n',3); w,h=map(int,parts[1].split()); return w,h,parts[3]
fr=[rd(p) for p in sys.argv[4:]]
W,H=640//sc,480//sc; rows=(len(fr)+cols-1)//cols
out=bytearray(W*cols*H*rows*3)
for k,(w,h,px) in enumerate(fr):
    ox=(k%cols)*W; oy=(k//cols)*H
    for y in range(H):
        row=px[(y*sc)*w*3:(y*sc+1)*w*3]
        d=((oy+y)*W*cols+ox)*3
        for x in range(W): out[d+x*3:d+x*3+3]=row[x*sc*3:x*sc*3+3]
raw=b''.join(b'\0'+bytes(out[y*W*cols*3:(y+1)*W*cols*3]) for y in range(H*rows))
ch=lambda t,d: struct.pack('>I',len(d))+t+d+struct.pack('>I',zlib.crc32(t+d)&0xffffffff)
open(outp,'wb').write(b'\x89PNG\r\n\x1a\n'+ch(b'IHDR',struct.pack('>IIBBBBB',W*cols,H*rows,8,2,0,0,0))+ch(b'IDAT',zlib.compress(raw))+ch(b'IEND',b''))
