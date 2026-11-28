import re,struct,json
img=open('out/acer.bin','rb').read()
out=[]
for m in re.finditer(rb'\xbb(....)\x2e\xff\x1d(\x60|\x5a|\x72)\x30\x0a\x00',img,re.S):
    ebx=struct.unpack('<I',m.group(1))[0]
    a=m.start()
    # find function start: scan back for 55 57 56 (push ebp/edi/esi) within 0x30
    s=img.rfind(b'\x55\x57\x56',a-0x40,a)
    # ret after
    r=img.find(b'\xc2',m.end(),m.end()+16); rr=img.find(b'\xc3',m.end(),m.end()+16)
    retn=None
    if r!=-1 and (rr==-1 or r<rr): retn=struct.unpack('<H',img[r+1:r+3])[0]
    else: retn=0
    out.append(dict(site=a,start=s,hi=ebx>>16,lo=ebx&0xffff,gate=m.group(2)[0],ret=retn))
print(len(out)); json.dump(out,open('out/covers.json','w'))
import collections
print(sorted(collections.Counter(o['lo'] for o in out).items()))
print(min(o['hi'] for o in out),max(o['hi'] for o in out), len(set(o['hi'] for o in out)))
