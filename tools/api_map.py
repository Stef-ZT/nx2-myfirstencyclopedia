import json,re,collections
specs={'USER':'user.exe16','GDI':'gdi.exe16','KERNEL':'krnl386.exe16','SOUND':'sound.drv16','KEYBOARD':'keyboard.drv16'}
names={}
for m,f in specs.items():
    for line in open('ref/wine/%s.spec'%f):
        mm=re.match(r'^(\d+)\s+(\w+)\s+(?:-\S+\s+)*(\w+)\s*(\(([^)]*)\))?',line)
        if mm: names[(m,int(mm.group(1)))]=(mm.group(3),mm.group(5) or '', mm.group(2))
rel={}
for line in open('out/acer_ne_relocs.txt'):
    p=line.split()
    if p[0]=='seg2' and p[5]=='IMPORD':
        mod,o=p[6].split('.'); rel[int(p[2],16)]=(mod,int(o))
    elif p[0]=='seg2': rel.setdefault(int(p[2],16),('INT',' '.join(p[6:])))
cov=json.load(open('out/covers.json'))
res=[]
for c in cov:
    k=rel.get(c['hi']+0x144)
    nm=names.get(k,('?','','')) if k and k[0]!='INT' else ('INT:'+str(k),'','')
    c['mod']=k[0] if k else None; c['ord']=k[1] if k else None; c['name']=nm[0]; c['args']=nm[1]; c['conv']=nm[2]
    res.append(c)
json.dump(res,open('out/covers_named.json','w'),indent=0)
for c in sorted(res,key=lambda c:c['name']): print('%06x hi=%04x lo=%3d ret=%2d gate=%x %s.%s %s(%s)'%(c['start'],c['hi'],c['lo'],c['ret'],c['gate'],c['mod'],c['ord'],c['name'],c['args']))
