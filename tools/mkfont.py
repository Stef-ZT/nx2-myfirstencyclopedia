# Rasterize TrueType fonts (DejaVu Sans / Serif) into 1-bit bitmap fonts for the Win16 GDI layer: src/lk_fonts.inc.
# A minimal TrueType reader (cmap 4, loca/glyf incl. composite glyphs, hmtx) and a supersampling scanline rasterizer.
import struct, sys, math

class TTF:
    def __init__(self, path):
        self.d = open(path, 'rb').read()
        n = struct.unpack_from('>H', self.d, 4)[0]
        self.t = {}
        for i in range(n):
            tag, cs, off, ln = struct.unpack_from('>4sIII', self.d, 12 + 16 * i)
            self.t[tag.decode()] = (off, ln)
        h = self.t['head'][0]
        self.upem = struct.unpack_from('>H', self.d, h + 18)[0]
        self.locfmt = struct.unpack_from('>h', self.d, h + 50)[0]
        hh = self.t['hhea'][0]
        self.asc, self.desc = struct.unpack_from('>hh', self.d, hh + 4)
        self.nhm = struct.unpack_from('>H', self.d, hh + 34)[0]
        self.nglyphs = struct.unpack_from('>H', self.d, self.t['maxp'][0] + 4)[0]
        self.cmap = self._cmap()
    def _cmap(self):
        c = self.t['cmap'][0]
        n = struct.unpack_from('>H', self.d, c + 2)[0]
        m = {}
        for i in range(n):
            pid, eid, off = struct.unpack_from('>HHI', self.d, c + 4 + 8 * i)
            o = c + off
            if struct.unpack_from('>H', self.d, o)[0] == 4 and pid == 3 and eid == 1:
                segx2 = struct.unpack_from('>H', self.d, o + 6)[0]; sc = segx2 // 2
                ends = struct.unpack_from('>%dH' % sc, self.d, o + 14)
                starts = struct.unpack_from('>%dH' % sc, self.d, o + 16 + segx2)
                deltas = struct.unpack_from('>%dh' % sc, self.d, o + 16 + 2 * segx2)
                roff_pos = o + 16 + 3 * segx2
                roffs = struct.unpack_from('>%dH' % sc, self.d, roff_pos)
                for s in range(sc):
                    for ch in range(starts[s], ends[s] + 1):
                        if ch == 0xffff: continue
                        if roffs[s] == 0: g = (ch + deltas[s]) & 0xffff
                        else:
                            a = roff_pos + 2 * s + roffs[s] + 2 * (ch - starts[s])
                            g = struct.unpack_from('>H', self.d, a)[0]
                            if g: g = (g + deltas[s]) & 0xffff
                        m[ch] = g
        return m
    def advance(self, g):
        hm = self.t['hmtx'][0]
        if g >= self.nhm: g = self.nhm - 1
        return struct.unpack_from('>H', self.d, hm + 4 * g)[0]
    def _loc(self, g):
        l = self.t['loca'][0]
        if self.locfmt == 0: return 2 * struct.unpack_from('>H', self.d, l + 2 * g)[0], 2 * struct.unpack_from('>H', self.d, l + 2 * g + 2)[0]
        return struct.unpack_from('>II', self.d, l + 4 * g)
    def contours(self, g, depth=0):
        a, b = self._loc(g)
        if a == b: return []
        o = self.t['glyf'][0] + a
        nc = struct.unpack_from('>h', self.d, o)[0]
        if nc < 0:  # composite
            res = []; p = o + 10
            while True:
                flags, gi = struct.unpack_from('>HH', self.d, p); p += 4
                if flags & 1: dx, dy = struct.unpack_from('>hh', self.d, p); p += 4
                else: dx, dy = struct.unpack_from('>bb', self.d, p); p += 2
                xx, xy, yx, yy = 1, 0, 0, 1
                if flags & 8: xx = yy = struct.unpack_from('>h', self.d, p)[0] / 16384; p += 2
                elif flags & 0x40: xx, yy = [v / 16384 for v in struct.unpack_from('>hh', self.d, p)]; p += 4
                elif flags & 0x80: xx, xy, yx, yy = [v / 16384 for v in struct.unpack_from('>hhhh', self.d, p)]; p += 8
                for c in self.contours(gi, depth + 1):
                    res.append([(x * xx + y * yx + dx, x * xy + y * yy + dy, on) for x, y, on in c])
                if not flags & 0x20: break
            return res
        ends = struct.unpack_from('>%dH' % nc, self.d, o + 10)
        npts = ends[-1] + 1
        p = o + 10 + 2 * nc
        il = struct.unpack_from('>H', self.d, p)[0]; p += 2 + il
        flags = []
        while len(flags) < npts:
            f = self.d[p]; p += 1; flags.append(f)
            if f & 8:
                r = self.d[p]; p += 1; flags += [f] * r
        xs = []; v = 0
        for f in flags:
            if f & 2: dv = self.d[p]; p += 1; v += dv if f & 16 else -dv
            elif not f & 16: v += struct.unpack_from('>h', self.d, p)[0]; p += 2
            xs.append(v)
        ys = []; v = 0
        for f in flags:
            if f & 4: dv = self.d[p]; p += 1; v += dv if f & 32 else -dv
            elif not f & 32: v += struct.unpack_from('>h', self.d, p)[0]; p += 2
            ys.append(v)
        res = []; s = 0
        for e in ends:
            res.append([(xs[i], ys[i], flags[i] & 1) for i in range(s, e + 1)]); s = e + 1
        return res

def flatten(contour, steps=6):
    # quadratic B-spline contour -> polygon
    pts = contour
    n = len(pts)
    if n == 0: return []
    # start at an on-curve point (or the midpoint of two off-curve points)
    start = next((i for i in range(n) if pts[i][2]), None)
    if start is None:
        p0 = ((pts[0][0] + pts[1][0]) / 2, (pts[0][1] + pts[1][1]) / 2, 1); pts = [p0] + pts[1:] + [pts[0]]; start = 0; n = len(pts)
    seq = pts[start:] + pts[:start]
    out = [(seq[0][0], seq[0][1])]
    cur = (seq[0][0], seq[0][1]); ctrl = None
    for i in range(1, n + 1):
        x, y, on = seq[i % n]
        if on:
            if ctrl is None: out.append((x, y))
            else:
                for k in range(1, steps + 1):
                    t = k / steps
                    out.append(((1 - t) ** 2 * cur[0] + 2 * (1 - t) * t * ctrl[0] + t * t * x, (1 - t) ** 2 * cur[1] + 2 * (1 - t) * t * ctrl[1] + t * t * y))
                ctrl = None
            cur = (x, y)
        else:
            if ctrl is not None:
                mx, my = (ctrl[0] + x) / 2, (ctrl[1] + y) / 2
                for k in range(1, steps + 1):
                    t = k / steps
                    out.append(((1 - t) ** 2 * cur[0] + 2 * (1 - t) * t * ctrl[0] + t * t * mx, (1 - t) ** 2 * cur[1] + 2 * (1 - t) * t * ctrl[1] + t * t * my))
                cur = (mx, my)
            ctrl = (x, y)
    return out

def raster(polys, w, h, ss=4):
    # nonzero winding coverage on an ss x ss grid per pixel; polys in pixel coords (y down)
    cov = [[0] * w for _ in range(h)]
    edges = []
    for poly in polys:
        for i in range(len(poly)):
            x0, y0 = poly[i]; x1, y1 = poly[(i + 1) % len(poly)]
            if y0 != y1: edges.append((x0, y0, x1, y1))
    for sy in range(h * ss):
        yc = (sy + 0.5) / ss
        xs = []
        for x0, y0, x1, y1 in edges:
            if (y0 <= yc < y1) or (y1 <= yc < y0):
                xs.append((x0 + (yc - y0) * (x1 - x0) / (y1 - y0), 1 if y1 > y0 else -1))
        xs.sort()
        wnd = 0
        row = cov[sy // ss]
        for k in range(len(xs) - 1):
            wnd += xs[k][1]
            if wnd:
                a, b = xs[k][0], xs[k + 1][0]
                for sx in range(max(0, int(math.ceil(a * ss - 0.5))), min(w * ss, int(math.ceil(b * ss - 0.5)))):
                    row[sx // ss] += 1
    return cov

def build(f, px, name):
    sc = px / f.upem
    asc = int(math.ceil(f.asc * sc)); desc = int(math.ceil(-f.desc * sc)); hgt = asc + desc
    glyphs = []
    for code in range(32, 256):
        try: ch = bytes([code]).decode('cp1252')
        except UnicodeDecodeError: ch = '?'
        g = f.cmap.get(ord(ch), f.cmap.get(ord('?'), 0))
        adv = int(round(f.advance(g) * sc))
        polys = [[(x * sc, asc - y * sc) for x, y in flatten(c)] for c in f.contours(g)]
        if polys:
            minx = min(p[0] for poly in polys for p in poly); maxx = max(p[0] for poly in polys for p in poly)
            x0 = int(math.floor(minx)); bw = max(1, int(math.ceil(maxx)) - x0)
            polys = [[(x - x0, y) for x, y in poly] for poly in polys]
            cov = raster(polys, bw, hgt)
            bits = [[1 if c * 2 >= 16 else 0 for c in row] for row in cov]
        else:
            x0, bw, bits = 0, 0, []
        glyphs.append((adv, x0, bw, bits))
    data = []; offs = []; meta = []
    for adv, x0, bw, bits in glyphs:
        offs.append(len(data))
        bpr = (bw + 7) // 8
        for row in bits:
            for b in range(bpr):
                v = 0
                for k in range(8):
                    x = b * 8 + k
                    if x < bw and row[x]: v |= 0x80 >> k
                data.append(v)
        meta.append((adv, x0, bw))
    out = []
    out.append('static const uint8_t %s_bits[] = {%s};' % (name, ','.join(str(v) for v in data) or '0'))
    out.append('static const lkglyph %s_g[224] = {%s};' % (name, ','.join('{%d,%d,%d,%d}' % (a, x, w, o) for (a, x, w), o in zip(meta, offs))))
    return out, (px, asc, hgt, name)

if __name__ == '__main__':
    fonts = [('sans', '/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf'), ('serif', '/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf')]
    sizes = [10, 12, 14, 17, 20, 24, 30, 36, 44, 54]
    lines = ['/* generated by tools/mkfont.py from DejaVu Sans / Serif (Bitstream Vera / DejaVu license): 1-bit bitmap fonts,',
             ' * Windows-1252 codes 32..255. Glyph: advance, x offset, bitmap width, offset of rows (cell height, (w+7)/8 bytes). */',
             'typedef struct { int8_t adv, xoff; uint8_t w; uint32_t off; } lkglyph;',
             'typedef struct { int px, ascent, height, serif; const lkglyph *g; const uint8_t *bits; } lkfont;']
    table = []
    for fam, path in fonts:
        f = TTF(path)
        for px in sizes:
            nm = 'f_%s%d' % (fam, px)
            o, (p, a, h, n) = build(f, px, nm)
            lines += o
            table.append('{%d,%d,%d,%d,%s_g,%s_bits}' % (p, a, h, 1 if fam == 'serif' else 0, n, n))
            print(nm, 'ascent', a, 'height', h, file=sys.stderr)
    lines.append('static const lkfont g_fonts[] = {%s};' % ',\n  '.join(table))
    open(sys.argv[1], 'w').write('\n'.join(lines) + '\n')
