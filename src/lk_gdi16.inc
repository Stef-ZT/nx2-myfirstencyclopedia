/* LexiKIDS port: GDI/USER parts used by the Win16 Paint program (included by lk_win16.c): pens with width, pattern
 * and hatch brushes, ROP2, rectangles, ellipses, polygons, pixels, StretchBlt, flood fill, GetDIBits, icons, cursors
 * from resources, owner-draw buttons, DrawText. */

static inline uint8_t rop2_apply(int rop2, uint8_t d, uint8_t p) {
  switch (rop2) {
    case 1: return 0;
    case 2: return (uint8_t)~(d | p);
    case 3: return d & (uint8_t)~p;
    case 4: return (uint8_t)~p;
    case 5: return p & (uint8_t)~d;
    case 6: return (uint8_t)~d;
    case 7: return d ^ p;
    case 8: return (uint8_t)~(d & p);
    case 9: return d & p;
    case 10: return (uint8_t)~(d ^ p);
    case 11: return d;
    case 12: return d | (uint8_t)~p;
    case 14: return p | (uint8_t)~d;
    case 15: return d | p;
    case 16: return 255;
    default: return p;
  }
}
/* brush color at device pixel (x, y); -1 = hollow */
static int brush_at(gobj *dc, gobj *br, int x, int y) {
  if (!br) return 0;
  if (br->type != OBJ_BRUSH) return color_index(0);
  switch (br->style) {
    case 1: return -1;
    case 2: { /* hatched: lines over the background (transparent in TRANSPARENT mode) */
      int on;
      switch (br->hatch) {
        case 0: on = (y & 7) == 0; break;                     /* HS_HORIZONTAL */
        case 1: on = (x & 7) == 0; break;                     /* HS_VERTICAL */
        case 2: on = ((x + y) & 7) == 0; break;               /* HS_FDIAGONAL */
        case 3: on = ((x - y) & 7) == 0; break;               /* HS_BDIAGONAL */
        case 4: on = (x & 7) == 0 || (y & 7) == 0; break;     /* HS_CROSS */
        default: on = ((x + y) & 7) == 0 || ((x - y) & 7) == 0; break;
      }
      if (on) return color_index(br->color);
      if (dc && dc->bkmode == 1) return -1;
      return color_index(dc ? dc->bkcolor : 0xffffff);
    }
    case 3: {
      uint8_t v = br->pat[(y & 7) * 8 + (x & 7)];
      if (br->patbpp == 1) return color_index(v ? (dc ? dc->bkcolor : 0xffffff) : (dc ? dc->textcolor : 0));
      return v;
    }
  }
  return color_index(br->color);
}
static inline void dput(surf *s, int x, int y, int rop2, uint8_t c) {
  if (x < s->clipx0 || y < s->clipy0 || x >= s->clipx1 || y >= s->clipy1) return;
  uint8_t *q = &s->pix[y * s->pitch + x];
  *q = rop2_apply(rop2, *q, c);
}
/* device-coordinate span [x0, x1) on row y filled with the DC's brush */
static void brush_span(surf *s, gobj *d, gobj *br, int y, int x0, int x1) {
  if (y < s->clipy0 || y >= s->clipy1) return;
  if (x0 < s->clipx0) x0 = s->clipx0;
  if (x1 > s->clipx1) x1 = s->clipx1;
  for (int x = x0; x < x1; x++) {
    int c = brush_at(d, br, x, y);
    if (c >= 0) dput(s, x, y, d->rop2, (uint8_t)c);
  }
}
static void pen_span(surf *s, gobj *d, int y, int x0, int x1, uint8_t c) {
  if (y < s->clipy0 || y >= s->clipy1) return;
  if (x0 < s->clipx0) x0 = s->clipx0;
  if (x1 > s->clipx1) x1 = s->clipx1;
  for (int x = x0; x < x1; x++) dput(s, x, y, d->rop2, c);
}
static gobj *dc_pen(gobj *d, int *pw, uint8_t *pc) {
  gobj *pen = obj(d->pen);
  if (!pen || pen->type != OBJ_PEN || pen->style == 5) return NULL;
  *pw = pen->width > 1 ? pen->width : 1;
  *pc = (uint8_t)color_index(pen->color);
  return pen;
}
/* a pen dot of width w centered at device (x, y) */
static void pen_dot(surf *s, gobj *d, int x, int y, int w, uint8_t c) {
  if (w <= 1) { dput(s, x, y, d->rop2, c); return; }
  int r = w / 2;
  for (int dy = -r; dy < w - r; dy++) {
    double fy = dy + 0.5 - (w & 1 ? 0.5 : 0.0);
    double hw = (double)w * w / 4.0 - fy * fy;
    if (hw < 0) continue;
    int h = (int)(sqrt(hw) + 0.5);
    pen_span(s, d, y + dy, x - h, x + h + ((w & 1) ? 1 : 0), c);
  }
}
/* line in device coords, last point excluded (Windows semantics) */
static void dev_line(surf *s, gobj *d, int x0, int y0, int x1, int y1, int w, uint8_t c) {
  int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1, dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1, err = dx + dy;
  for (;;) {
    if (x0 == x1 && y0 == y1) break;
    pen_dot(s, d, x0, y0, w, c);
    int e2 = 2 * err;
    if (e2 >= dy) { err += dy; x0 += sx; }
    if (e2 <= dx) { err += dx; y0 += sy; }
  }
}
static uint32_t api_LineTo(const uint32_t *a) {
  gobj *d = obj(a[0]);
  surf s;
  if (!d || !dc_surf(a[0], &s)) return 0;
  int pw; uint8_t pc;
  int x1 = S16(a[1]), y1 = S16(a[2]);
  if (dc_pen(d, &pw, &pc)) dev_line(&s, d, d->curx + s.ox, d->cury + s.oy, x1 + s.ox, y1 + s.oy, pw, pc);
  d->curx = x1; d->cury = y1;
  return 1;
}
API(MoveTo) { gobj *d = obj(a[0]); if (!d) return 0; uint32_t o = U16(d->curx) | (U16(d->cury) << 16); d->curx = S16(a[1]); d->cury = S16(a[2]); return o; }
API(SetTextColor) { gobj *d = obj(a[0]); uint32_t o = d ? d->textcolor : 0; if (d) d->textcolor = a[1]; return o; }
API(GetTextColor) { gobj *d = obj(a[0]); return d ? d->textcolor : 0; }
API(GetBkColor) { gobj *d = obj(a[0]); return d ? d->bkcolor : 0; }
API(CreatePen) {
  uint16_t h = obj_new(OBJ_PEN);
  gobj *p = obj(h);
  p->style = S16(a[0]); p->width = S16(a[1]); p->color = a[2];
  return h;
}
static void brush_set_pattern(gobj *b, uint16_t hbmp) {
  gobj *bm = obj(hbmp);
  b->style = 3;
  b->patbpp = bm ? bm->bpp : 8;
  for (int y = 0; y < 8; y++)
    for (int x = 0; x < 8; x++) b->pat[y * 8 + x] = bm && bm->w && bm->h ? bm->pix[(y % bm->h) * bm->w + (x % bm->w)] : 0;
}
API(CreateBrushIndirect) {
  uint32_t lb = a[0];
  uint16_t h = obj_new(OBJ_BRUSH);
  gobj *b = obj(h);
  b->style = (int)M16(lb); b->color = M32(lb + 2); b->hatch = (int)M16(lb + 6);
  if (b->style == 3) brush_set_pattern(b, (uint16_t)M16(lb + 6));
  if (b->style > 3) b->style = 0;
  return h;
}
API(CreateHatchBrush) { uint16_t h = obj_new(OBJ_BRUSH); gobj *b = obj(h); b->style = 2; b->hatch = S16(a[0]); b->color = a[1]; return h; }
API(CreatePatternBrush) { uint16_t h = obj_new(OBJ_BRUSH); brush_set_pattern(obj(h), (uint16_t)a[0]); return h; }

/* rectangle / ellipse: outer shape filled by the pen, the inset shape by the brush */
static void shape(uint32_t hdc, int l, int t, int r, int b, int ell) {
  gobj *d = obj(hdc);
  surf s;
  if (!d || !dc_surf(hdc, &s)) return;
  if (r < l) { int k = l; l = r; r = k; }
  if (b < t) { int k = t; t = b; b = k; }
  l += s.ox; r += s.ox; t += s.oy; b += s.oy;
  int pw = 0; uint8_t pc = 0;
  if (!dc_pen(d, &pw, &pc)) pw = 0;
  gobj *br = obj(d->brush);
  double cx = (l + r) / 2.0, cy = (t + b) / 2.0, rx = (r - l) / 2.0, ry = (b - t) / 2.0;
  double irx = rx - pw, iry = ry - pw;
  for (int y = t; y < b; y++) {
    int ox0 = l, ox1 = r, ix0 = l + pw, ix1 = r - pw, inner = y >= t + pw && y < b - pw;
    if (ell) {
      double fy = y + 0.5 - cy;
      double k = 1.0 - (fy * fy) / (ry * ry);
      if (k < 0) continue;
      double hw = rx * sqrt(k);
      ox0 = (int)floor(cx - hw + 0.5); ox1 = (int)floor(cx + hw + 0.5);
      inner = 0;
      if (iry > 0 && irx > 0) {
        double ki = 1.0 - (fy * fy) / (iry * iry);
        if (ki > 0) { double ihw = irx * sqrt(ki); ix0 = (int)floor(cx - ihw + 0.5); ix1 = (int)floor(cx + ihw + 0.5); inner = ix1 > ix0; }
      }
    }
    if (!inner) { ix0 = ix1 = (ox0 + ox1) / 2; }
    if (pw) { pen_span(&s, d, y, ox0, ix0, pc); pen_span(&s, d, y, ix1, ox1, pc); }
    if (inner) brush_span(&s, d, br, y, ix0, ix1);
    else if (!pw) brush_span(&s, d, br, y, ox0, ox1);
  }
}
API(Rectangle) { shape(a[0], S16(a[1]), S16(a[2]), S16(a[3]), S16(a[4]), 0); return 1; }
API(Ellipse) { shape(a[0], S16(a[1]), S16(a[2]), S16(a[3]), S16(a[4]), 1); return 1; }
static void poly(uint32_t hdc, uint32_t pts, int n, int fill) {
  gobj *d = obj(hdc);
  surf s;
  if (!d || !dc_surf(hdc, &s) || n < 2 || n > 4096) return;
  int *px = (int *)malloc(sizeof(int) * (size_t)n * 2), *py = px + n;
  int y0 = 1 << 30, y1 = -(1 << 30);
  for (int i = 0; i < n; i++) {
    px[i] = S16(M16(pts + i * 4)) + s.ox; py[i] = S16(M16(pts + i * 4 + 2)) + s.oy;
    if (py[i] < y0) y0 = py[i];
    if (py[i] > y1) y1 = py[i];
  }
  if (fill) {
    gobj *br = obj(d->brush);
    int xs[256];
    for (int y = y0; y <= y1; y++) {
      int k = 0;
      double fy = y + 0.5;
      for (int i = 0; i < n && k < 256; i++) {
        int j = (i + 1) % n;
        double ya = py[i], yb = py[j];
        if ((fy >= ya && fy < yb) || (fy >= yb && fy < ya)) xs[k++] = (int)floor(px[i] + (fy - ya) * (px[j] - px[i]) / (yb - ya) + 0.5);
      }
      for (int i = 1; i < k; i++) for (int j = i; j > 0 && xs[j - 1] > xs[j]; j--) { int t = xs[j]; xs[j] = xs[j - 1]; xs[j - 1] = t; }
      for (int i = 0; i + 1 < k; i += 2) brush_span(&s, d, br, y, xs[i], xs[i + 1]);
    }
  }
  int pw; uint8_t pc;
  if (dc_pen(d, &pw, &pc)) {
    for (int i = 0; i + 1 < n; i++) dev_line(&s, d, px[i], py[i], px[i + 1], py[i + 1], pw, pc);
    if (fill) dev_line(&s, d, px[n - 1], py[n - 1], px[0], py[0], pw, pc);
  }
  free(px);
}
API(Polygon) { poly(a[0], a[1], S16(a[2]), 1); return 1; }
API(Polyline) { poly(a[0], a[1], S16(a[2]), 0); return 1; }
static uint32_t idx_rgb(int i) { return g_syspal[i & 255].r | (g_syspal[i & 255].g << 8) | ((uint32_t)g_syspal[i & 255].b << 16); }
API(GetPixel) {
  surf s;
  if (!dc_surf(a[0], &s)) return 0xffffffffu;
  int x = S16(a[1]) + s.ox, y = S16(a[2]) + s.oy;
  if (x < s.clipx0 || y < s.clipy0 || x >= s.clipx1 || y >= s.clipy1) return 0xffffffffu;
  uint8_t v = s.pix[y * s.pitch + x];
  if (s.bpp == 1) return v ? 0xffffff : 0;
  return idx_rgb(v);
}
API(SetPixel) {
  surf s;
  if (!dc_surf(a[0], &s)) return 0xffffffffu;
  int x = S16(a[1]) + s.ox, y = S16(a[2]) + s.oy;
  if (x < s.clipx0 || y < s.clipy0 || x >= s.clipx1 || y >= s.clipy1) return 0xffffffffu;
  int c = color_index(a[3]);
  s.pix[y * s.pitch + x] = s.bpp == 1 ? (a[3] & 0xffffff) != 0 : (uint8_t)c;
  return s.bpp == 1 ? ((a[3] & 0xffffff) ? 0xffffff : 0) : idx_rgb(c);
}
API(StretchBlt) {
  surf ds, ss;
  if (!dc_surf(a[0], &ds)) return 0;
  int x = S16(a[1]), y = S16(a[2]), w = S16(a[3]), h = S16(a[4]);
  int sx = S16(a[6]), sy = S16(a[7]), sw = S16(a[8]), sh = S16(a[9]);
  uint32_t rop = a[10];
  if (!U16(a[5]) || !dc_surf(a[5], &ss)) return api_PatBlt((uint32_t[]){a[0], a[1], a[2], a[3], a[4], rop});
  if (w == sw && h == sh && w > 0 && h > 0) return api_BitBlt((uint32_t[]){a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], rop});
  gobj *dd = obj(a[0]), *sd = obj(a[5]);
  int flipx = (w < 0) != (sw < 0), flipy = (h < 0) != (sh < 0);
  if (w < 0) { x += w + 1; w = -w; }
  if (h < 0) { y += h + 1; h = -h; }
  if (sw < 0) { sx += sw + 1; sw = -sw; }
  if (sh < 0) { sy += sh + 1; sh = -sh; }
  if (!w || !h || !sw || !sh) return 0;
  int hollow;
  uint8_t p = (uint8_t)brush_index(dd->brush, &hollow);
  uint8_t mono_fg = (uint8_t)color_index(dd->textcolor), mono_bg = (uint8_t)color_index(dd->bkcolor);
  uint8_t bkidx = (uint8_t)color_index(sd->bkcolor);
  int mono = ss.bpp == 1 && ds.bpp != 1, tomono = ss.bpp != 1 && ds.bpp == 1;
  /* read the source first (source and destination may be the same surface) */
  uint8_t *tmp = (uint8_t *)malloc((size_t)w * (size_t)h);
  for (int yy = 0; yy < h; yy++) {
    int ry = flipy ? h - 1 - yy : yy;
    int psy = sy + (int)((int64_t)ry * sh / h) + ss.oy;
    for (int xx = 0; xx < w; xx++) {
      int rx = flipx ? w - 1 - xx : xx;
      int psx = sx + (int)((int64_t)rx * sw / w) + ss.ox;
      tmp[yy * w + xx] = (psy >= 0 && psy < ss.h && psx >= 0 && psx < ss.w) ? ss.pix[psy * ss.pitch + psx] : 0;
    }
  }
  for (int yy = 0; yy < h; yy++) {
    int pdy = y + yy + ds.oy;
    if (pdy < ds.clipy0 || pdy >= ds.clipy1) continue;
    for (int xx = 0; xx < w; xx++) {
      int pdx = x + xx + ds.ox;
      if (pdx < ds.clipx0 || pdx >= ds.clipx1) continue;
      uint8_t sc = tmp[yy * w + xx];
      if (mono) sc = sc ? mono_bg : mono_fg;
      else if (tomono) sc = sc == bkidx ? 1 : 0;
      uint8_t *q = &ds.pix[pdy * ds.pitch + pdx];
      if (ds.bpp == 1 && !tomono) { *q = rop3(rop, *q, sc, p) ? 1 : 0; continue; }
      *q = rop3(rop, *q, sc, p);
    }
  }
  free(tmp);
  return 1;
}
/* ExtFloodFill(hdc, x, y, color, type): 0 = FLOODFILLBORDER (fill up to color), 1 = FLOODFILLSURFACE (fill color) */
API(ExtFloodFill) {
  gobj *d = obj(a[0]);
  surf s;
  if (!d || !dc_surf(a[0], &s)) return 0;
  int x = S16(a[1]) + s.ox, y = S16(a[2]) + s.oy;
  if (x < s.clipx0 || y < s.clipy0 || x >= s.clipx1 || y >= s.clipy1) return 0;
  int surface = U16(a[4]) == 1;
  uint8_t ci = s.bpp == 1 ? ((a[3] & 0xffffff) != 0) : (uint8_t)color_index(a[3]);
  if (surface && s.pix[y * s.pitch + x] != ci) return 0;
  if (!surface && s.pix[y * s.pitch + x] == ci) return 0;
  gobj *br = obj(d->brush);
  int W_ = s.clipx1 - s.clipx0, H_ = s.clipy1 - s.clipy0;
  uint8_t *seen = (uint8_t *)calloc((size_t)W_ * (size_t)H_, 1);
#define INSIDE(px, py) (!seen[((py) - s.clipy0) * W_ + (px) - s.clipx0] && \
                        (surface ? s.pix[(py) * s.pitch + (px)] == ci : s.pix[(py) * s.pitch + (px)] != ci))
  int cap = 65536, n = 0;
  int *st = (int *)malloc(sizeof(int) * 2 * (size_t)cap);
  st[n++] = x; st[n++] = y;
  while (n) {
    int py = st[--n], px = st[--n];
    if (!INSIDE(px, py)) continue;
    int l = px, r = px;
    while (l > s.clipx0 && INSIDE(l - 1, py)) l--;
    while (r + 1 < s.clipx1 && INSIDE(r + 1, py)) r++;
    for (int k = l; k <= r; k++) seen[(py - s.clipy0) * W_ + k - s.clipx0] = 1;
    for (int dy = -1; dy <= 1; dy += 2) {
      int ny = py + dy;
      if (ny < s.clipy0 || ny >= s.clipy1) continue;
      for (int k = l; k <= r; k++)
        if (INSIDE(k, ny) && (k == l || !INSIDE(k - 1, ny))) {
          if (n + 2 > cap * 2) { cap *= 2; st = (int *)realloc(st, sizeof(int) * 2 * (size_t)cap); }
          st[n++] = k; st[n++] = ny;
        }
    }
  }
#undef INSIDE
  for (int py = s.clipy0; py < s.clipy1; py++)
    for (int px = s.clipx0; px < s.clipx1; px++)
      if (seen[(py - s.clipy0) * W_ + px - s.clipx0]) {
        int c = brush_at(d, br, px, py);
        if (c >= 0) s.pix[py * s.pitch + px] = s.bpp == 1 ? (c != 0) : rop2_apply(d->rop2, s.pix[py * s.pitch + px], (uint8_t)c);
      }
  free(seen);
  free(st);
  return 1;
}
API(FloodFill) { return api_ExtFloodFill((uint32_t[]){a[0], a[1], a[2], a[3], 0}); }
/* GetDIBits(hdc, hbm, start, n, bits, bmi, usage): 8 or 24 bpp out */
API(GetDIBits) {
  gobj *b = obj(a[1]);
  if (!b || b->type != OBJ_BITMAP) return 0;
  uint32_t bmi = a[5], bits = a[4];
  int start = (int)U16(a[2]), n = (int)U16(a[3]);
  int bpp = (int)M16(bmi + 14);
  if (bpp != 8 && bpp != 24 && bpp != 4 && bpp != 1) bpp = 8;
  int stride = ((b->w * bpp + 31) / 32) * 4;
  W32(bmi, 40); W32(bmi + 4, (uint32_t)b->w); W32(bmi + 8, (uint32_t)b->h); W16(bmi + 12, 1); W16(bmi + 14, (uint32_t)bpp);
  W32(bmi + 16, 0); W32(bmi + 20, (uint32_t)(stride * b->h)); W32(bmi + 24, 0); W32(bmi + 28, 0);
  int ncol = bpp <= 8 ? 1 << bpp : 0;
  W32(bmi + 32, (uint32_t)ncol); W32(bmi + 36, 0);
  uint8_t map[256];
  for (int i = 0; i < 256; i++) map[i] = (uint8_t)i;
  if (bpp == 8)
    for (int i = 0; i < 256; i++) {
      if (U16(a[6]) == 1) W16(bmi + 40 + i * 2, (uint32_t)i);
      else { W8(bmi + 40 + i * 4, g_syspal[i].b); W8(bmi + 40 + i * 4 + 1, g_syspal[i].g); W8(bmi + 40 + i * 4 + 2, g_syspal[i].r); W8(bmi + 40 + i * 4 + 3, 0); }
    }
  else if (bpp == 4 || bpp == 1) {
    /* the 16 (2) standard colors; pixels map to the nearest */
    static const uint8_t vga[16][3] = {{0, 0, 0}, {128, 0, 0}, {0, 128, 0}, {128, 128, 0}, {0, 0, 128}, {128, 0, 128}, {0, 128, 128}, {192, 192, 192},
                                       {128, 128, 128}, {255, 0, 0}, {0, 255, 0}, {255, 255, 0}, {0, 0, 255}, {255, 0, 255}, {0, 255, 255}, {255, 255, 255}};
    for (int i = 0; i < ncol; i++) {
      const uint8_t *c = bpp == 1 ? vga[i ? 15 : 0] : vga[i];
      W8(bmi + 40 + i * 4, c[2]); W8(bmi + 40 + i * 4 + 1, c[1]); W8(bmi + 40 + i * 4 + 2, c[0]); W8(bmi + 40 + i * 4 + 3, 0);
    }
    for (int i = 0; i < 256; i++) {
      int best = 0, bd = 1 << 30;
      for (int k = 0; k < ncol; k++) {
        const uint8_t *c = bpp == 1 ? vga[k ? 15 : 0] : vga[k];
        int dr = g_syspal[i].r - c[0], dg = g_syspal[i].g - c[1], db = g_syspal[i].b - c[2], dd = dr * dr + dg * dg + db * db;
        if (dd < bd) { bd = dd; best = k; }
      }
      map[i] = (uint8_t)best;
    }
  }
  if (!bits) return (uint32_t)b->h;
  int done = 0;
  for (int i = start; i < start + n && i < b->h; i++, done++) {
    const uint8_t *src = b->pix + (size_t)(b->h - 1 - i) * b->w;
    uint32_t row = bits + (uint32_t)((i - start) * stride);
    memset(MEM + row, 0, (size_t)stride);
    for (int x = 0; x < b->w; x++) {
      uint8_t v = b->bpp == 1 ? (src[x] ? 255 : 0) : src[x];
      if (b->bpp == 1 && bpp == 8) v = (uint8_t)pal_nearest(v, v, v);
      switch (bpp) {
        case 8: MEM[row + x] = v; break;
        case 24: MEM[row + x * 3] = g_syspal[v].b; MEM[row + x * 3 + 1] = g_syspal[v].g; MEM[row + x * 3 + 2] = g_syspal[v].r; break;
        case 4: MEM[row + x / 2] |= (uint8_t)(map[v] << ((x & 1) ? 0 : 4)); break;
        case 1: if (map[v]) MEM[row + x / 8] |= (uint8_t)(0x80 >> (x & 7)); break;
      }
    }
  }
  return (uint32_t)done;
}
API(GetPaletteEntries) {
  gobj *p = obj(a[0]);
  if (!p || p->type != OBJ_PALETTE) return 0;
  int st = (int)U16(a[1]), n = (int)U16(a[2]);
  if (!a[3]) return (uint32_t)p->npal;
  int k = 0;
  for (; k < n && st + k < p->npal; k++) memcpy(MEM + a[3] + k * 4, &p->pal[st + k], 4);
  return (uint32_t)k;
}
API(SetPaletteEntries) {
  gobj *p = obj(a[0]);
  if (!p || p->type != OBJ_PALETTE) return 0;
  int st = (int)U16(a[1]), n = (int)U16(a[2]);
  int k = 0;
  for (; k < n && st + k < 256; k++) memcpy(&p->pal[st + k], MEM + a[3] + k * 4, 4);
  if (st + k > p->npal) p->npal = st + k;
  return (uint32_t)k;
}
API(SetRect) { W16(a[0], a[1]); W16(a[0] + 2, a[2]); W16(a[0] + 4, a[3]); W16(a[0] + 6, a[4]); return 1; }
API(AdjustWindowRect) { (void)a; return 1; }
API(GetDesktopWindow) { (void)a; return 0; }
API(DrawText) {
  gobj *d = obj(a[0]);
  surf s;
  if (!d || !dc_surf(a[0], &s)) return 0;
  const char *t = GS(a[1]);
  int n = S16(a[2]);
  if (n < 0) n = (int)strlen(t);
  uint32_t r = a[3], fmt = U16(a[4]);
  gobj *f = obj(d->font);
  int l = S16(M16(r)), tp = S16(M16(r + 2)), rr = S16(M16(r + 4)), bb = S16(M16(r + 6));
  int tw = text_width(f, t, n), th = text_height(f);
  if (fmt & 0x400) { W16(r + 4, (uint32_t)(l + tw)); W16(r + 6, (uint32_t)(tp + th)); return (uint32_t)th; }
  int x = l, y = tp;
  if (fmt & 1) x = l + (rr - l - tw) / 2;
  else if (fmt & 2) x = rr - tw;
  if (fmt & 4) y = tp + (bb - tp - th) / 2;
  else if (fmt & 8) y = bb - th;
  draw_text(&s, d, x, y, t, n);
  return (uint32_t)th;
}

/* ---- icons: 8-bit indices into their own color table + AND mask */
uint16_t win_icon_new(int w, int h, const uint8_t *idx, const uint8_t *andmask, const uint8_t *rgbquad, int ncol) {
  uint16_t hi = obj_new(OBJ_ICON);
  gobj *o = obj(hi);
  o->w = w; o->h = h;
  o->pix = (uint8_t *)malloc((size_t)w * (size_t)h * 2);
  memcpy(o->pix, idx, (size_t)w * (size_t)h);
  memcpy(o->pix + w * h, andmask, (size_t)w * (size_t)h);
  o->npal = ncol > 256 ? 256 : ncol;
  for (int i = 0; i < o->npal; i++) o->pal[i] = (palent){rgbquad[i * 4 + 2], rgbquad[i * 4 + 1], rgbquad[i * 4], 0};
  return hi;
}
API(DrawIcon) {
  gobj *d = obj(a[0]), *ic = obj(a[3]);
  surf s;
  if (!d || !ic || ic->type != OBJ_ICON || !dc_surf(a[0], &s)) return 0;
  int x0 = S16(a[1]) + s.ox, y0 = S16(a[2]) + s.oy;
  uint8_t map[256];
  for (int i = 0; i < ic->npal; i++) map[i] = (uint8_t)pal_nearest(ic->pal[i].r, ic->pal[i].g, ic->pal[i].b);
  const uint8_t *m = ic->pix + ic->w * ic->h;
  for (int y = 0; y < ic->h; y++)
    for (int x = 0; x < ic->w; x++) {
      int px = x0 + x, py = y0 + y;
      if (px < s.clipx0 || py < s.clipy0 || px >= s.clipx1 || py >= s.clipy1) continue;
      uint8_t c = ic->pix[y * ic->w + x];
      palent pe = ic->pal[c];
      uint8_t *q = &s.pix[py * s.pitch + px];
      if (!m[y * ic->w + x]) *q = map[c];
      else if (pe.r || pe.g || pe.b) *q ^= map[c];
    }
  return 1;
}
API(DestroyIcon) { gobj *o = obj(a[0]); if (o && o->type == OBJ_ICON) obj_free(a[0]); return 1; }
/* cursor from top-down 1-bit AND/XOR rows of (w+7)/8 bytes */
uint16_t win_cursor_new(int hx, int hy, int w, int h, const uint8_t *andm, const uint8_t *xorm) {
  int i;
  for (i = 0; i < 16 && g_cur[i].used; i++);
  if (i == 16) return 1;
  wcursor *c = &g_cur[i];
  c->used = 1; c->hx = hx; c->hy = hy; c->w = w; c->h = h;
  int n = (w + 7) / 8 * h;
  if (n > 128) n = 128;
  memcpy(c->andm, andm, (size_t)n);
  memcpy(c->xorm, xorm, (size_t)n);
  return (uint16_t)(HCUR_BASE + i);
}

/* ---- system "button" class: owner-draw (BS_OWNERDRAW) and plain push buttons */
static void button_draw(uint16_t h, int action) {
  wnd *w = W(h);
  if (!w || !w->visible) return;
  uint16_t dc = dc_new(0, h);
  if ((w->style & 15) == 11) {
    uint32_t dis = gmalloc(32);
    W16(dis, 4); W16(dis + 2, w->id); W16(dis + 4, 0); W16(dis + 6, (uint32_t)action);
    W16(dis + 8, w->pressed ? 1 : 0); W16(dis + 10, h); W16(dis + 12, dc);
    W16(dis + 14, 0); W16(dis + 16, 0); W16(dis + 18, (uint32_t)w->w); W16(dis + 20, (uint32_t)w->h); W32(dis + 22, 0);
    uint16_t sel = sel_alloc(dis, 31);
    send(w->parent, 0x002b /*WM_DRAWITEM*/, w->id, (uint32_t)sel << 16);
    sel_free(sel);
    gfree(dis);
  } else {
    surf s;
    gobj *d = obj(dc);
    if (dc_surf(dc, &s)) {
      fill_rect(&s, 0, 0, w->w, w->h, (uint8_t)pal_nearest(192, 192, 192));
      uint8_t dk = (uint8_t)pal_nearest(64, 64, 64), lt = (uint8_t)pal_nearest(255, 255, 255);
      fill_rect(&s, 0, 0, w->w, 1, w->pressed ? dk : lt); fill_rect(&s, 0, 0, 1, w->h, w->pressed ? dk : lt);
      fill_rect(&s, 0, w->h - 1, w->w, w->h, w->pressed ? lt : dk); fill_rect(&s, w->w - 1, 0, w->w, w->h, w->pressed ? lt : dk);
      char t[128]; int k = 0;
      for (const char *p = w->title; *p && k < 127; p++) if (*p != '&') t[k++] = *p;
      d->bkmode = 1;
      draw_text(&s, d, (w->w - text_width(obj(d->font), t, k)) / 2, (w->h - text_height(obj(d->font))) / 2, t, k);
    }
  }
  obj_free(dc);
}
static uint32_t button_proc(uint16_t h, uint32_t msg, uint32_t wp, uint32_t lp) {
  wnd *w = W(h);
  if (!w) return 0;
  switch (msg) {
    case 0x000f: w->invalid = 0; button_draw(h, 1); return 0;
    case 0x0201: case 0x0203: /* WM_LBUTTONDOWN / DBLCLK */
      if (!w->enabled) return 0;
      w->pressed = 1; g_capture = h; button_draw(h, 4); return 0;
    case 0x0200: { /* WM_MOUSEMOVE: pressed while the pointer is inside */
      if (g_capture != h) return 0;
      int x = S16(lp & 0xffff), y = S16(lp >> 16), in = x >= 0 && y >= 0 && x < w->w && y < w->h;
      if (in != w->pressed) { w->pressed = in; button_draw(h, 4); }
      return 0;
    }
    case 0x0202: { /* WM_LBUTTONUP */
      if (g_capture != h) return 0;
      g_capture = 0;
      int x = S16(lp & 0xffff), y = S16(lp >> 16), in = x >= 0 && y >= 0 && x < w->w && y < w->h;
      w->pressed = 0;
      button_draw(h, 4);
      if (in) send(w->parent, 0x0111 /*WM_COMMAND*/, w->id, h /* BN_CLICKED = 0 in the high word */);
      return 0;
    }
    case 0x0020: g_cursor = 1; return 1;  /* WM_SETCURSOR: the arrow... unless the parent's class cursor applies */
  }
  (void)wp;
  return api_DefWindowProc((uint32_t[]){h, msg, wp, lp});
}

/* ---- the API table for other modules (the Paint program's import dispatcher) */
static uint32_t win_api_lookup_call(const char *name, const uint32_t *a, int *found);
uint32_t win_call_api(const char *name, const uint32_t *a, int *found) { return win_api_lookup_call(name, a, found); }
