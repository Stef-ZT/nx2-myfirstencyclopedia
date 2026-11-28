# Baseline JPEG decode -> area-average resize -> baseline JPEG encode, in pure Python (no image libraries here).
# usage: jpeg.py in.jpg out.jpg size [quality]
import sys, math, struct

ZZ = [0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
      35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63]
C = [[(math.sqrt(0.5) if u == 0 else 1.0) * math.cos((2 * x + 1) * u * math.pi / 16) / 2 for x in range(8)] for u in range(8)]

def idct(blk):
    tmp = [0.0] * 64
    for y in range(8):
        for x in range(8):
            tmp[y * 8 + x] = sum(C[u][x] * blk[y * 8 + u] for u in range(8))
    out = [0.0] * 64
    for x in range(8):
        for y in range(8):
            out[y * 8 + x] = sum(C[v][y] * tmp[v * 8 + x] for v in range(8))
    return out

def fdct(px):
    tmp = [0.0] * 64
    for y in range(8):
        for u in range(8):
            tmp[y * 8 + u] = sum(C[u][x] * px[y * 8 + x] for x in range(8))
    out = [0.0] * 64
    for u in range(8):
        for v in range(8):
            out[v * 8 + u] = sum(C[v][y] * tmp[y * 8 + u] for y in range(8))
    return out

class Bits:
    def __init__(self, d, p): self.d, self.p, self.acc, self.n = d, p, 0, 0
    def bit(self):
        if self.n == 0:
            b = self.d[self.p]; self.p += 1
            if b == 0xff:
                nx = self.d[self.p]
                if nx == 0: self.p += 1
                elif 0xd0 <= nx <= 0xd7: b = 0  # marker inside: pad
            self.acc, self.n = b, 8
        self.n -= 1
        return (self.acc >> self.n) & 1
    def bits(self, k):
        v = 0
        for _ in range(k): v = (v << 1) | self.bit()
        return v
    def restart(self):
        self.n = 0
        while not (self.d[self.p] == 0xff and 0xd0 <= self.d[self.p + 1] <= 0xd7): self.p += 1
        self.p += 2

def huff_table(counts, syms):
    t = {}; code = 0; k = 0
    for l in range(1, 17):
        for _ in range(counts[l - 1]):
            t[(l, code)] = syms[k]; k += 1; code += 1
        code <<= 1
    return t

def decode(path):
    d = open(path, 'rb').read()
    p = 2; qt = {}; ht = {}; comps = []; dri = 0
    while p < len(d):
        assert d[p] == 0xff
        m = d[p + 1]; p += 2
        if m in (0xd8, 0x01) or 0xd0 <= m <= 0xd7: continue
        l = struct.unpack_from('>H', d, p)[0]; seg = d[p + 2:p + l]
        if m == 0xdb:
            o = 0
            while o < len(seg):
                pq, tq = seg[o] >> 4, seg[o] & 15; o += 1
                if pq: q = list(struct.unpack_from('>64H', seg, o)); o += 128
                else: q = list(seg[o:o + 64]); o += 64
                qt[tq] = q
        elif m == 0xc4:
            o = 0
            while o < len(seg):
                tc, th = seg[o] >> 4, seg[o] & 15
                counts = seg[o + 1:o + 17]; n = sum(counts)
                ht[(tc, th)] = huff_table(counts, seg[o + 17:o + 17 + n]); o += 17 + n
        elif m in (0xc0, 0xc1):
            h, w, nc = struct.unpack_from('>HHB', seg, 1)
            for i in range(nc):
                cid, hv, tq = seg[6 + 3 * i:9 + 3 * i]
                comps.append({'id': cid, 'h': hv >> 4, 'v': hv & 15, 'q': tq})
        elif m == 0xc2: raise SystemExit('progressive JPEG not supported')
        elif m == 0xdd: dri = struct.unpack_from('>H', seg, 0)[0]
        elif m == 0xda:
            ns = seg[0]
            for i in range(ns):
                cid, tt = seg[1 + 2 * i], seg[2 + 2 * i]
                for c in comps:
                    if c['id'] == cid: c['dc'], c['ac'] = tt >> 4, tt & 15
            p += l
            break
        p += l
    hmax = max(c['h'] for c in comps); vmax = max(c['v'] for c in comps)
    mcux, mcuy = (w + 8 * hmax - 1) // (8 * hmax), (h + 8 * vmax - 1) // (8 * vmax)
    for c in comps:
        c['bw'] = mcux * c['h'] * 8; c['bh'] = mcuy * c['v'] * 8
        c['pix'] = bytearray(c['bw'] * c['bh']); c['pred'] = 0
    bs = Bits(d, p)
    def dec(t):
        code = 0
        for l in range(1, 17):
            code = (code << 1) | bs.bit()
            if (l, code) in t: return t[(l, code)]
        raise SystemExit('bad huffman code')
    def ext(v, s): return v - (1 << s) + 1 if s and v < (1 << (s - 1)) else v
    n = 0
    for my in range(mcuy):
        for mx in range(mcux):
            if dri and n and n % dri == 0:
                bs.restart()
                for c in comps: c['pred'] = 0
            n += 1
            for c in comps:
                q = qt[c['q']]
                for by in range(c['v']):
                    for bx in range(c['h']):
                        blk = [0] * 64
                        s = dec(ht[(0, c['dc'])]); c['pred'] += ext(bs.bits(s), s); blk[0] = c['pred'] * q[0]
                        k = 1
                        while k < 64:
                            rs = dec(ht[(1, c['ac'])]); r, s = rs >> 4, rs & 15
                            if s == 0:
                                if r == 15: k += 16; continue
                                break
                            k += r
                            blk[ZZ[k]] = ext(bs.bits(s), s) * q[k]; k += 1
                        o = idct(blk)
                        x0 = (mx * c['h'] + bx) * 8; y0 = (my * c['v'] + by) * 8
                        for yy in range(8):
                            row = (y0 + yy) * c['bw'] + x0
                            for xx in range(8):
                                c['pix'][row + xx] = max(0, min(255, int(round(o[yy * 8 + xx] + 128))))
    rgb = bytearray(w * h * 3)
    for y in range(h):
        for x in range(w):
            vals = []
            for c in comps:
                sx = x * c['h'] // hmax; sy = y * c['v'] // vmax
                vals.append(c['pix'][sy * c['bw'] + sx])
            if len(vals) == 1: r = g = b = vals[0]
            else:
                Y, cb, cr = vals[0], vals[1] - 128, vals[2] - 128
                r, g, b = Y + 1.402 * cr, Y - 0.344136 * cb - 0.714136 * cr, Y + 1.772 * cb
            o = (y * w + x) * 3
            rgb[o] = max(0, min(255, int(round(r)))); rgb[o + 1] = max(0, min(255, int(round(g)))); rgb[o + 2] = max(0, min(255, int(round(b))))
    return w, h, rgb

def resize(w, h, rgb, nw, nh):
    out = bytearray(nw * nh * 3)
    for y in range(nh):
        y0, y1 = y * h / nh, (y + 1) * h / nh
        for x in range(nw):
            x0, x1 = x * w / nw, (x + 1) * w / nw
            acc = [0.0, 0.0, 0.0]; area = 0.0
            for sy in range(int(y0), min(h, int(math.ceil(y1)))):
                wy = min(y1, sy + 1) - max(y0, sy)
                for sx in range(int(x0), min(w, int(math.ceil(x1)))):
                    wx = min(x1, sx + 1) - max(x0, sx); a = wx * wy; o = (sy * w + sx) * 3
                    acc[0] += rgb[o] * a; acc[1] += rgb[o + 1] * a; acc[2] += rgb[o + 2] * a; area += a
            o = (y * nw + x) * 3
            for k in range(3): out[o + k] = max(0, min(255, int(round(acc[k] / area))))
    return out

# standard tables (ITU T.81 K.1 - K.6)
QL = [16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
      18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99]
QC = [17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99] + [99] * 32
DC_L = ([0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0], list(range(12)))
DC_C = ([0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0], list(range(12)))
def _rows(*rs): return [r * 16 + c for r in rs for c in range(1, 11)]
AC_L = ([0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d], bytes(
    [0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91,
     0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a]
    + list(range(0x25, 0x2b)) + list(range(0x34, 0x3b)) + _rows(4, 5, 6, 7)[2:3] * 0 + [v for r in (4, 5, 6, 7) for v in range(r * 16 + 3, r * 16 + 11)]
    + list(range(0x83, 0x8b)) + [v for r in (9, 10, 11, 12, 13) for v in range(r * 16 + 2, r * 16 + 11)] + list(range(0xe1, 0xeb)) + list(range(0xf1, 0xfb))))
AC_C = ([0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77], bytes(
    [0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14,
     0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17,
     0x18, 0x19, 0x1a] + list(range(0x26, 0x2b)) + list(range(0x35, 0x3b)) + [v for r in (4, 5, 6, 7) for v in range(r * 16 + 3, r * 16 + 11)]
    + [v for r in (8, 9, 10, 11, 12, 13, 14, 15) for v in range(r * 16 + 2, r * 16 + 11)]))
_all = set(_rows(*range(16))) | {0x00, 0xf0}
assert len(AC_L[1]) == 162 and set(AC_L[1]) == _all, (len(AC_L[1]), sorted(_all - set(AC_L[1])))
assert len(AC_C[1]) == 162 and set(AC_C[1]) == _all, (len(AC_C[1]), sorted(_all - set(AC_C[1])))

def codes(spec):
    counts, syms = spec; t = {}; code = 0; k = 0
    for l in range(1, 17):
        for _ in range(counts[l - 1]): t[syms[k]] = (code, l); k += 1; code += 1
        code <<= 1
    return t

def encode(w, h, rgb, path, quality=90):
    sc = 5000 / quality if quality < 50 else 200 - 2 * quality
    ql = [max(1, min(255, (q * sc + 50) // 100)) for q in QL]; qc = [max(1, min(255, (q * sc + 50) // 100)) for q in QC]
    out = bytearray(b'\xff\xd8')
    def seg(m, b): out.extend(bytes([0xff, m]) + struct.pack('>H', len(b) + 2) + b)
    seg(0xe0, b'JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00')
    seg(0xdb, bytes([0]) + bytes(int(ql[ZZ[i]]) for i in range(64)) + bytes([1]) + bytes(int(qc[ZZ[i]]) for i in range(64)))
    seg(0xc0, struct.pack('>BHHB', 8, h, w, 3) + bytes([1, 0x11, 0, 2, 0x11, 1, 3, 0x11, 1]))
    for cls_id, spec in ((0x00, DC_L), (0x10, AC_L), (0x01, DC_C), (0x11, AC_C)):
        seg(0xc4, bytes([cls_id]) + bytes(spec[0]) + bytes(spec[1]))
    seg(0xda, bytes([3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0]))
    tabs = [(codes(DC_L), codes(AC_L), ql), (codes(DC_C), codes(AC_C), qc), (codes(DC_C), codes(AC_C), qc)]
    acc = [0, 0]
    def put(v, n):
        acc[0] = (acc[0] << n) | (v & ((1 << n) - 1)); acc[1] += n
        while acc[1] >= 8:
            b = (acc[0] >> (acc[1] - 8)) & 0xff; out.append(b)
            if b == 0xff: out.append(0)
            acc[1] -= 8
    def magn(v):
        s = 0; a = abs(v)
        while a: s += 1; a >>= 1
        return s, (v if v >= 0 else v + (1 << s) - 1)
    pred = [0, 0, 0]
    Yc = [[0.0] * 64 for _ in range(3)]
    for by in range(0, h, 8):
        for bx in range(0, w, 8):
            for i in range(64):
                x = min(w - 1, bx + i % 8); y = min(h - 1, by + i // 8); o = (y * w + x) * 3
                r, g, b = rgb[o], rgb[o + 1], rgb[o + 2]
                Yc[0][i] = 0.299 * r + 0.587 * g + 0.114 * b - 128
                Yc[1][i] = -0.168736 * r - 0.331264 * g + 0.5 * b
                Yc[2][i] = 0.5 * r - 0.418688 * g - 0.081312 * b
            for c in range(3):
                dct_, act, q = tabs[c]
                co = fdct(Yc[c])
                zz = [int(round(co[ZZ[k]] / q[ZZ[k]])) for k in range(64)]
                diff = zz[0] - pred[c]; pred[c] = zz[0]
                s, v = magn(diff); put(*dct_[s]); put(v, s) if s else None
                run = 0
                for k in range(1, 64):
                    if zz[k] == 0: run += 1; continue
                    while run > 15: put(*act[0xf0]); run -= 16
                    s, v = magn(zz[k]); put(*act[(run << 4) | s]); put(v, s); run = 0
                if run: put(*act[0x00])
    if acc[1]: put(0x7f, 7 - (acc[1] - 1) % 8 if acc[1] % 8 else 0)
    if acc[1] % 8: put((1 << (8 - acc[1] % 8)) - 1, 8 - acc[1] % 8)
    out.extend(b'\xff\xd9')
    open(path, 'wb').write(out)

if __name__ == '__main__':
    src, dst, size = sys.argv[1], sys.argv[2], int(sys.argv[3])
    q = int(sys.argv[4]) if len(sys.argv) > 4 else 90
    w, h, rgb = decode(src)
    print('decoded', w, h, file=sys.stderr)
    s = min(w, h); ox, oy = (w - s) // 2, (h - s) // 2
    if (w, h) != (s, s):
        crop = bytearray(s * s * 3)
        for y in range(s): crop[y * s * 3:(y + 1) * s * 3] = rgb[((y + oy) * w + ox) * 3:((y + oy) * w + ox + s) * 3]
        rgb, w, h = crop, s, s
    small = resize(w, h, rgb, size, size)
    encode(size, size, small, dst, q)
    open(dst + '.ppm', 'wb').write(b'P6\n%d %d\n255\n' % (size, size) + bytes(small))
