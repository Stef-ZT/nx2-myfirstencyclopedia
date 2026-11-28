# ISO 9660 reader for .iso (2048-byte sectors) and raw .bin (2352-byte MODE1/MODE2 sectors).
# usage: iso9660.py <image> list | extract <outdir>
import sys, os, struct

class Disc:
    def __init__(self, path):
        self.f = open(path, 'rb')
        size = os.path.getsize(path)
        self.ss, self.off = 2048, 0
        for ss, off in ((2048, 0), (2352, 16), (2352, 24)):  # iso, MODE1 raw, MODE2/XA raw
            self.ss, self.off = ss, off
            if size >= 17 * ss and self.sector(16)[1:6] == b'CD001':
                break
        else:
            raise SystemExit('no ISO 9660 volume descriptor found')
        pvd = self.sector(16)
        self.label = pvd[40:72].decode('ascii', 'replace').strip()
        self.root = pvd[156:156 + 34]
        # Joliet (UCS-2 names) if present
        self.joliet = None
        for s in range(17, 32):
            d = self.sector(s)
            if d[0] == 255: break
            if d[0] == 2 and d[1:6] == b'CD001' and d[88:91] in (b'%/@', b'%/C', b'%/E'):
                self.joliet = d[156:156 + 34]
    def sector(self, n):
        self.f.seek(n * self.ss + self.off)
        return self.f.read(2048)
    def read(self, lba, size):
        out = bytearray()
        n = lba
        while len(out) < size:
            out += self.sector(n); n += 1
        return bytes(out[:size])
    def walk(self, rec=None, path='', joliet=False):
        if rec is None:
            rec, joliet = (self.joliet, True) if self.joliet else (self.root, False)
        lba, size = struct.unpack_from('<I', rec, 2)[0], struct.unpack_from('<I', rec, 10)[0]
        data = self.read(lba, size)
        p = 0
        while p < len(data):
            l = data[p]
            if l == 0:
                p = (p // 2048 + 1) * 2048; continue
            r = data[p:p + l]; p += l
            nl = r[32]; raw = r[33:33 + nl]
            if raw in (b'\0', b'\1'): continue
            name = raw.decode('utf-16-be') if joliet else raw.decode('latin-1')
            name = name.split(';')[0]
            if name.endswith('.') and not joliet: name = name[:-1]
            flb, fsz = struct.unpack_from('<I', r, 2)[0], struct.unpack_from('<I', r, 10)[0]
            y, mo, d, h, mi, s = r[18:24]
            date = '%04d-%02d-%02d %02d:%02d' % (1900 + y, mo, d, h, mi)
            full = path + '/' + name
            if r[25] & 2:
                yield full, None, 0, date
                yield from self.walk(r, full, joliet)
            else:
                yield full, flb, fsz, date

if __name__ == '__main__':
    d = Disc(sys.argv[1])
    print('label', d.label, 'sector', d.ss, 'joliet', bool(d.joliet), file=sys.stderr)
    if sys.argv[2] == 'list':
        for full, lba, size, date in d.walk():
            print('%-40s %10s %s' % (full, 'DIR' if lba is None else size, date))
    elif sys.argv[2] == 'extract':
        out = sys.argv[3]
        for full, lba, size, date in d.walk():
            dst = os.path.join(out, full.lstrip('/'))
            if lba is None: os.makedirs(dst, exist_ok=True); continue
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with open(dst, 'wb') as o:
                left, n = size, lba
                while left > 0:
                    chunk = min(left, 2048 * 512)
                    o.write(d.read(n, chunk)); n += chunk // 2048; left -= chunk
