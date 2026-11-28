/* LexiKIDS port: the Paint program (PAINT/PAINT.EXE, Borland C++ Win16) run by the 16-bit interpreter (lk_cpu16.c).
 * This file loads the NE executable (segments, relocations, resources), dispatches its imports (KERNEL/USER/GDI/
 * MMSYSTEM by ordinal) to the HLE in lk_win16.c / lk_snd.c / lk_midi.c, and provides the parts that differ for a
 * 16-bit program: task startup, global/local memory, files, resources, DOS int 21h with 16:16 pointers. */
#include "lk_cpu16.h"
#include "lk_host.h"
#include "lk_vfs.h"
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>
#include <unistd.h>

uint32_t win_call_api(const char *name, const uint32_t *a, int *found);
extern uint32_t (*win_cb16_hook)(uint32_t cbp, int n, const uint32_t *args);
extern void (*lk_fatal_hook)(void);
uint16_t win_icon_new(int w, int h, const uint8_t *idx, const uint8_t *andmask, const uint8_t *rgbquad, int ncol);
uint16_t win_cursor_new(int hx, int hy, int w, int h, const uint8_t *andm, const uint8_t *xorm);
void win_init(void);

typedef struct { const char *mod; int ord; const char *name; const char *args; int equ; int ret16; } pimp;
static const pimp g_imps[] = {
#include "lk_paint_imp.inc"
};
#define NIMP ((int)(sizeof g_imps / sizeof g_imps[0]))

#define AX (C.r[0])
#define CX (C.r[1])
#define DX (C.r[2])
#define BX (C.r[3])
#define SP (C.r[4])
#define BP (C.r[5])
#define SI (C.r[6])
#define DI (C.r[7])
enum { ES_ = 0, CS_ = 1, SS_ = 2, DS_ = 3 };

/* ---- the loaded module */
static uint8_t *g_exe;
static size_t g_exelen;
static uint32_t g_ne;
#define NSEG 16
static struct { uint32_t flat; uint16_t sel; uint32_t size; } g_seg[NSEG];
static int g_nseg, g_autodata;
static uint16_t g_dgroup, g_thunk_sel, g_ret_sel, g_psp_sel, g_scratch_sel;
static uint32_t g_scratch;
static uint32_t g_dta_far;
static jmp_buf g_exit_jb;
static int g_exit_code;
static int g_ndebug;

static uint16_t rd16(uint32_t o) { return (uint16_t)(g_exe[o] | (g_exe[o + 1] << 8)); }
static uint32_t rd32(uint32_t o) { return rd16(o) | ((uint32_t)rd16(o + 2) << 16); }
static inline uint32_t flat(uint32_t fp) { return fp ? far2flat(fp) : 0; }

/* ---- resources */
typedef struct { int type; char tname[16]; int id; char name[24]; uint32_t off, len; } res_t;
static res_t g_res[400];
static int g_nres;
static void res_parse(void) {
  uint32_t rt = g_ne + rd16(g_ne + 0x24);
  int shift = rd16(rt);
  uint32_t p = rt + 2;
  g_nres = 0;
  for (;;) {
    int t = rd16(p);
    if (!t) break;
    int cnt = rd16(p + 2);
    char tname[16] = "";
    if (!(t & 0x8000)) { int l = g_exe[rt + t]; snprintf(tname, sizeof tname, "%.*s", l, (char *)g_exe + rt + t + 1); }
    for (int i = 0; i < cnt && g_nres < 400; i++) {
      uint32_t e = p + 8 + 12 * (uint32_t)i;
      res_t *r = &g_res[g_nres++];
      r->type = t & 0x8000 ? t & 0x7fff : -1;
      snprintf(r->tname, sizeof r->tname, "%s", tname);
      r->off = (uint32_t)rd16(e) << shift;
      r->len = (uint32_t)rd16(e + 2) << shift;
      int id = rd16(e + 6);
      r->id = id & 0x8000 ? id & 0x7fff : -1;
      r->name[0] = 0;
      if (!(id & 0x8000)) { int l = g_exe[rt + id]; snprintf(r->name, sizeof r->name, "%.*s", l, (char *)g_exe + rt + id + 1); }
    }
    p += 8 + 12 * (uint32_t)cnt;
  }
}
static int nametable_id(int type, const char *name);
/* name: a flat string pointer (the import converter made it flat), or an integer id (MAKEINTRESOURCE: < 64K) */
static res_t *res_find(int type, uint32_t name) {
  char nm[64] = "";
  int id = -1;
  if (name >= 0x10000) {
    snprintf(nm, sizeof nm, "%s", (char *)MEM + name);
    if (nm[0] == '#') { id = atoi(nm + 1); nm[0] = 0; }
  } else id = (int)(name & 0xffff);
  for (int i = 0; i < g_nres; i++) {
    res_t *r = &g_res[i];
    if (r->type != type) continue;
    if (id >= 0 ? r->id == id : (r->id < 0 && !strcasecmp(r->name, nm))) return r;
  }
  if (id < 0) {
    int nid = nametable_id(type, nm);
    if (nid >= 0) for (int i = 0; i < g_nres; i++) if (g_res[i].type == type && g_res[i].id == nid) return &g_res[i];
  }
  return NULL;
}
static res_t *res_find_id(int type, int id) { return res_find(type, (uint32_t)id); }
/* RT_NAMETABLE (0x800f, Windows 3.0 style): {WORD size, WORD type, WORD id, char typename[], char name[]} */
static int nametable_id(int type, const char *name) {
  for (int i = 0; i < g_nres; i++) {
    if (g_res[i].type != 0x000f) continue;
    const uint8_t *p = g_exe + g_res[i].off, *end = p + g_res[i].len;
    while (p + 6 < end) {
      int sz = p[0] | (p[1] << 8);
      if (!sz) break;
      int t = p[2] | (p[3] << 8), id = p[4] | (p[5] << 8);
      const char *tn = (const char *)p + 6, *nm = tn + strlen(tn) + 1;
      if ((t & 0x7fff) == type && !strcasecmp(nm, name)) return id & 0x7fff;
      p += sz;
    }
  }
  return -1;
}

/* icons (cached per resource: LoadIcon returns the same handle; DestroyIcon of it is ignored) */
static struct { res_t *r; uint16_t h; } g_icons[200];
static int g_nicons;
static uint16_t load_icon(res_t *grp) {
  for (int i = 0; i < g_nicons; i++) if (g_icons[i].r == grp) return g_icons[i].h;
  const uint8_t *g = g_exe + grp->off;
  int n = g[4] | (g[5] << 8), best = -1, bestscore = -1;
  for (int i = 0; i < n; i++) {
    const uint8_t *e = g + 6 + 14 * i;
    int w = e[0] ? e[0] : 256, bits = e[6] | (e[7] << 8), colors = e[2];
    int score = (w == 32 ? 1000 : 0) + (bits ? bits : colors == 16 ? 4 : 8);
    if (score > bestscore) { bestscore = score; best = i; }
  }
  if (best < 0) return 0;
  int iid = g[6 + 14 * best + 12] | (g[6 + 14 * best + 13] << 8);
  res_t *r = res_find_id(3, iid);
  if (!r) return 0;
  const uint8_t *d = g_exe + r->off;
  uint32_t hs = (uint32_t)(d[0] | (d[1] << 8));
  int w = (int)(d[4] | (d[5] << 8)), h = (int)(d[8] | (d[9] << 8)) / 2, bpp = d[14] | (d[15] << 8);
  int ncol = (int)(d[32] | (d[33] << 8));
  if (!ncol && bpp <= 8) ncol = 1 << bpp;
  if (w <= 0 || h <= 0 || w > 64 || h > 64 || (bpp != 1 && bpp != 4 && bpp != 8)) { lk_log("paint: icon %d: %dx%d %d bpp not supported", iid, w, h, bpp); return 0; }
  const uint8_t *ct = d + hs, *xb = ct + ncol * 4;
  int xs = ((w * bpp + 31) / 32) * 4, as = ((w + 31) / 32) * 4;
  const uint8_t *ab = xb + xs * h;
  uint8_t idx[64 * 64], m[64 * 64];
  for (int y = 0; y < h; y++) {
    const uint8_t *xr = xb + (h - 1 - y) * xs, *ar = ab + (h - 1 - y) * as;
    for (int x = 0; x < w; x++) {
      int v = bpp == 8 ? xr[x] : bpp == 4 ? (xr[x >> 1] >> ((x & 1) ? 0 : 4)) & 15 : (xr[x >> 3] >> (7 - (x & 7))) & 1;
      idx[y * w + x] = (uint8_t)v;
      m[y * w + x] = (ar[x >> 3] >> (7 - (x & 7))) & 1;
    }
  }
  uint16_t hi = win_icon_new(w, h, idx, m, ct, ncol);
  if (g_nicons < 200) { g_icons[g_nicons].r = grp; g_icons[g_nicons].h = hi; g_nicons++; }
  return hi;
}
static int is_cached_icon(uint16_t h) {
  for (int i = 0; i < g_nicons; i++) if (g_icons[i].h == h) return 1;
  return 0;
}
static uint16_t load_cursor(res_t *grp) {
  const uint8_t *g = g_exe + grp->off;
  int cid = g[6 + 12] | (g[6 + 13] << 8);
  res_t *r = res_find_id(1, cid);
  if (!r) return 1;
  const uint8_t *d = g_exe + r->off;
  int hx = d[0] | (d[1] << 8), hy = d[2] | (d[3] << 8);
  d += 4;
  uint32_t hs = (uint32_t)(d[0] | (d[1] << 8));
  int w = (int)(d[4] | (d[5] << 8)), h = (int)(d[8] | (d[9] << 8)) / 2;
  if (w > 32 || h > 32 || w <= 0 || h <= 0) return 1;
  const uint8_t *xb = d + hs + 8;
  int st = ((w + 31) / 32) * 4;
  const uint8_t *ab = xb + st * h;
  uint8_t am[128], xm[128];
  int wb = (w + 7) / 8;
  for (int y = 0; y < h; y++) {
    memcpy(am + y * wb, ab + (h - 1 - y) * st, (size_t)wb);
    memcpy(xm + y * wb, xb + (h - 1 - y) * st, (size_t)wb);
  }
  return win_cursor_new(hx, hy, w, h, am, xm);
}

/* ---- global memory (huge blocks: consecutive selectors, __AHINCR = 8) */
typedef struct { uint16_t sel; uint32_t flat, size; } gblk;
static gblk g_gm[512];
static gblk *gm_find(uint16_t sel) {
  sel |= 7;
  for (int i = 0; i < 512; i++) if (g_gm[i].sel == sel) return &g_gm[i];
  return NULL;
}
static void gm_free_sels(gblk *b) {
  int n = (int)((b->size + 0xffffu) >> 16);
  for (int k = 0; k < (n ? n : 1); k++) sel_free((uint16_t)(b->sel + k * 8));
}
static uint16_t gm_alloc(uint32_t size, uint32_t flags) {
  int i;
  for (i = 0; i < 512 && g_gm[i].sel; i++);
  if (i == 512) return 0;
  if (!size) size = 16;
  uint32_t p = gmalloc(size);
  if (!p) return 0;
  (void)flags; /* gmalloc zero-fills */
  g_gm[i] = (gblk){sel_alloc_n(p, size), p, size};
  return g_gm[i].sel;
}

/* ---- local heap in DGROUP: [g_lh_lo, g_lh_hi), blocks with a 2-byte size header (bit 0 = used) */
static uint32_t g_lh_lo, g_lh_hi;
static uint32_t dg(uint32_t off) { return g_seg[g_autodata].flat + off; }
static void lh_init(uint32_t lo, uint32_t hi) {
  g_lh_lo = (lo + 3) & ~1u; g_lh_hi = hi & ~1u;
  W16(dg(g_lh_lo), (g_lh_hi - g_lh_lo) & ~1u);
}
static uint16_t lh_alloc(uint32_t n, int zero) {
  n = (n + 3) & ~1u;
  for (uint32_t o = g_lh_lo; o < g_lh_hi;) {
    uint32_t h = M16(dg(o)), sz = h & ~1u;
    if (!sz) break;
    if (!(h & 1)) {
      /* merge following free blocks */
      while (o + sz < g_lh_hi && !(M16(dg(o + sz)) & 1) && (M16(dg(o + sz)) & ~1u)) sz += M16(dg(o + sz)) & ~1u;
      W16(dg(o), sz);
      if (sz >= n) {
        if (sz - n >= 8) { W16(dg(o + n), sz - n); sz = n; }
        W16(dg(o), sz | 1);
        if (zero) memset(MEM + dg(o + 2), 0, sz - 2);
        return (uint16_t)(o + 2);
      }
    }
    o += sz;
  }
  lk_log("paint: local heap full (%u bytes)", n);
  return 0;
}
static void lh_free(uint16_t p) { if (p >= g_lh_lo + 2 && p < g_lh_hi) W16(dg(p - 2u), M16(dg(p - 2u)) & ~1u); }

/* ---- files through the DOS layer */
static int dos_call(uint32_t eax, uint32_t ebx, uint32_t ecx, uint32_t edx) {
  R.eax = eax; R.ebx = ebx; R.ecx = ecx; R.edx = edx; R.esi = R.edi = 0;
  dos_int21();
  return R.cf ? -1 : (int)(R.eax & 0xffff);
}
static int file_exists(const char *dos) { char hp[1024]; return dos_to_host(dos, hp, sizeof hp, 0) && !vfs_stat(hp, NULL, NULL); }
/* OpenFile(name, OFSTRUCT, style) */
static uint32_t k_OpenFile(const uint32_t *a) {
  const char *name = (const char *)MEM + a[0];
  uint32_t of = a[1], style = a[2] & 0xffff;
  char path[260];
  snprintf(path, sizeof path, "%s", name);
  /* search: current dir (= the Paint dir), then the Windows dir (= the base dir) */
  if (!strchr(path, '\\') && !strchr(path, ':') && !(style & 0x1000) && !file_exists(path)) {
    char alt[264];
    snprintf(alt, sizeof alt, "\\%s", name);
    if (file_exists(alt)) snprintf(path, sizeof path, "%s", alt);
  }
  if (of) {
    memset(MEM + of, 0, 136);
    W8(of, 136); W8(of + 1, 1);
    char full[260];
    if (path[0] == '\\') snprintf(full, sizeof full, "C:%s", path);
    else if (path[1] == ':') snprintf(full, sizeof full, "%s", path);
    else snprintf(full, sizeof full, "C:\\LEXIKIDS\\PAINT\\%s", path);
    for (char *q = full; *q; q++) *q = (char)toupper((unsigned char)*q);
    snprintf((char *)MEM + of + 8, 128, "%s", full);
  }
  uint32_t s = gstrdup(path);
  int r;
  if (style & 0x200) { r = dos_call(0x4100, 0, 0, s); r = r < 0 ? -1 : 1; }
  else if (style & 0x100) r = 0;
  else if (style & 0x1000) r = dos_call(0x3c00, 0, 0, s);
  else {
    r = dos_call(0x3d00 | (style & 3), 0, 0, s);
    if (r >= 0 && (style & 0x4000)) { dos_call(0x3e00, (uint32_t)r, 0, 0); r = 1; }
  }
  gfree(s);
  if (r < 0 && of) W16(of + 2, 2);
  lk_log("paint: OpenFile(%s, %x) -> %d", path, style, r);
  return r < 0 ? 0xffff : (uint32_t)r;
}

/* ---- the import dispatcher */
static int g_cur_imp;
static uint32_t hle(int idx, uint32_t *a, int *handled) {
  const char *n = g_imps[idx].name;
  *handled = 1;
#define IS(x) (!strcmp(n, x))
  /* KERNEL */
  if (IS("InitTask")) {
    BX = (BX & 0xffff0000u) | 0x81;
    CX = (CX & 0xffff0000u) | 0x2000;
    DI = (DI & 0xffff0000u) | g_dgroup;
    SI = SI & 0xffff0000u;
    c16_setseg(ES_, g_psp_sel);
    return 0x00010001u; /* AX = 1, DX = nCmdShow (SW_SHOWNORMAL) */
  }
  if (IS("WaitEvent")) return 0;
  if (IS("InitApp")) return 1;
  if (IS("GetModuleHandle")) return g_dgroup;
  if (IS("GetModuleFileName")) {
    const char *p = "C:\\LEXIKIDS\\PAINT\\PAINT.EXE";
    uint32_t m = a[2] & 0xffff;
    if (!m) return 0;
    snprintf((char *)MEM + a[1], m, "%s", p);
    return (uint32_t)strlen((char *)MEM + a[1]);
  }
  if (IS("GetInstanceData")) return a[2] & 0xffff;
  if (IS("GlobalAlloc")) return gm_alloc(a[1], a[0]);
  if (IS("GlobalReAlloc")) {
    gblk *b = gm_find((uint16_t)a[0]);
    if (!b) return 0;
    if (a[2] & 0x80) return b->sel;  /* GMEM_MODIFY */
    uint32_t ns = a[1] ? a[1] : 16;
    int oldn = (int)((b->size + 0xffffu) >> 16), newn = (int)((ns + 0xffffu) >> 16);
    uint32_t p = gmalloc(ns);
    if (!p) return 0;
    memcpy(MEM + p, MEM + b->flat, b->size < ns ? b->size : ns);
    gfree(b->flat);
    if (newn == oldn) {
      for (int k = 0; k < newn; k++) {
        uint32_t left = ns - (uint32_t)k * 0x10000u;
        sel_set((uint16_t)(b->sel + k * 8), p + (uint32_t)k * 0x10000u, left > 0x10000u ? 0xffffu : left - 1);
      }
      b->flat = p; b->size = ns;
      return b->sel;
    }
    gm_free_sels(b);
    b->sel = sel_alloc_n(p, ns); b->flat = p; b->size = ns;
    return b->sel;
  }
  if (IS("GlobalFree")) { gblk *b = gm_find((uint16_t)a[0]); if (b) { gfree(b->flat); gm_free_sels(b); b->sel = 0; } return 0; }
  if (IS("GlobalLock")) { gblk *b = gm_find((uint16_t)a[0]); return b ? (uint32_t)b->sel << 16 : (a[0] & 0xffff) << 16; }
  if (IS("GlobalUnlock")) return 0;
  if (IS("GlobalSize")) { gblk *b = gm_find((uint16_t)a[0]); return b ? b->size : 0; }
  if (IS("GlobalHandle")) { gblk *b = gm_find((uint16_t)a[0]); return b ? ((uint32_t)b->sel << 16) | b->sel : 0; }
  if (IS("LocalAlloc")) return lh_alloc(a[1] & 0xffff, (a[0] & 0x40) != 0);
  if (IS("LocalFree")) { lh_free((uint16_t)a[0]); return 0; }
  if (IS("LocalLock")) return a[0] & 0xffff;
  if (IS("LocalUnlock")) return 0;
  if (IS("lstrlen")) return a[0] ? (uint32_t)strlen((char *)MEM + a[0]) : 0;
  if (IS("OpenFile")) return k_OpenFile(a);
  if (IS("_lclose")) { dos_call(0x3e00, a[0] & 0xffff, 0, 0); return 0; }
  if (IS("_llseek")) {
    R.eax = 0x4200 | (a[2] & 0xff); R.ebx = a[0] & 0xffff; R.ecx = a[1] >> 16; R.edx = a[1] & 0xffff;
    dos_int21();
    if (R.cf) return 0xffffffffu;
    return (R.eax & 0xffff) | ((R.edx & 0xffff) << 16);
  }
  if (IS("_lread")) {
    uint32_t n2 = a[2] & 0xffff, buf = flat(a[1]);
    int r = dos_call(0x3f00, a[0] & 0xffff, n2, buf);
    return r < 0 ? 0xffff : (uint32_t)R.eax & 0xffff;
  }
  if (IS("_lwrite")) {
    int r = dos_call(0x4000, a[0] & 0xffff, a[2] & 0xffff, a[1]);
    return r < 0 ? 0xffff : (uint32_t)R.eax & 0xffff;
  }
  if (IS("GetTempFileName")) {
    static unsigned uniq = 1;
    unsigned u = (a[2] & 0xffff) ? (a[2] & 0xffff) : uniq++;
    snprintf((char *)MEM + a[3], 144, "C:\\LEXIKIDS\\TEMP\\~%.3s%04X.TMP", (char *)MEM + a[1], u & 0xffff);
    return u;
  }
  /* USER */
  if (IS("RegisterClass")) {
    uint32_t wc = a[0], t = gmalloc(32);
    memcpy(MEM + t, MEM + wc, 26);
    W32(t + 0x16, flat(M32(wc + 0x16)));
    W32(t + 0x12, flat(M32(wc + 0x12)));
    int f;
    uint32_t r = win_call_api("RegisterClass", (uint32_t[]){t}, &f);
    gfree(t);
    return r;
  }
  if (IS("LoadIcon")) {
    if (!(a[0] & 0xffff)) return 2;
    res_t *r = res_find(14, a[1]);
    if (!r) { lk_log("paint: LoadIcon %08x not found", a[1]); return 0; }
    return load_icon(r);
  }
  if (IS("DestroyIcon")) { if (is_cached_icon((uint16_t)a[0])) return 1; *handled = 0; return 0; }
  if (IS("LoadCursor")) {
    if (!(a[0] & 0xffff)) return 1;
    res_t *r = res_find(12, a[1]);
    return r ? load_cursor(r) : 1;
  }
  if (IS("LoadBitmap")) {
    res_t *r = res_find(2, a[1]);
    if (!r) { lk_log("paint: LoadBitmap %08x not found", a[1]); return 0; }
    uint32_t p = gmalloc(r->len);
    memcpy(MEM + p, g_exe + r->off, r->len);
    uint32_t hs = M32(p), bpp = M16(p + 14), nc = M32(p + 32);
    if (!nc && bpp <= 8) nc = 1u << bpp;
    int f;
    uint32_t h = win_call_api("CreateDIBitmap", (uint32_t[]){0, p, 4, p + hs + nc * 4, p, 0}, &f);
    gfree(p);
    return h;
  }
  if (IS("LoadString")) {
    int id = (int)(a[1] & 0xffff);
    res_t *r = res_find_id(6, id / 16 + 1);
    uint32_t buf = a[2];
    int max = (int)(int16_t)a[3];
    if (max <= 0) return 0;
    MEM[buf] = 0;
    if (!r) return 0;
    const uint8_t *p = g_exe + r->off;
    for (int i = 0; i < id % 16; i++) p += 1 + *p;
    int l = *p < max - 1 ? *p : max - 1;
    memcpy(MEM + buf, p + 1, (size_t)l);
    MEM[buf + l] = 0;
    return (uint32_t)l;
  }
  if (IS("CreateDC")) {
    const char *drv = a[0] ? (const char *)MEM + a[0] : "";
    if (strcasecmp(drv, "DISPLAY")) { lk_log("paint: CreateDC(%s): no printer", drv); return 0; }
    *handled = 0;
    return 0;
  }
  if (IS("Escape")) return 0;
  *handled = 0;
  return 0;
#undef IS
}
static int api_call(int idx) {
  const pimp *im = &g_imps[idx];
  uint32_t a[16] = {0};
  int n = (int)strlen(im->args), bytes = 0;
  uint32_t p = C.sbase[SS_] + (SP & 0xffff) + 4;
  for (int i = n - 1; i >= 0; i--) {
    char k = im->args[i];
    uint32_t v;
    if (k == 'w' || k == 's') { v = M16(p); p += 2; bytes += 2; }
    else { v = M32(p); p += 4; bytes += 4; }
    if (k == 'p' || k == 't') v = flat(v);
    if (i < 16) a[i] = v;
  }
  if (getenv("LK_TRACE_PAINT") && g_ndebug < 4000) {
    g_ndebug++;
    lk_log("paint api %s.%s(%x, %x, %x, %x, %x) from %04x:%04x", im->mod, im->name, a[0], a[1], a[2], a[3], a[4], M16(p - (uint32_t)bytes - 2), M16(p - (uint32_t)bytes - 4));
  }
  g_cur_imp = idx;
  int handled;
  uint32_t r = hle(idx, a, &handled);
  if (!handled) {
    int found;
    r = win_call_api(im->name, a, &found);
    if (!found) {
      static int warned[256];
      if (idx < 256 && warned[idx]++ < 3) lk_log("paint: unimplemented %s.%s", im->mod, im->name);
      r = 0;
    }
  }
  /* pascal return: pop IP, CS and the arguments */
  uint32_t ip = c16_pop16();
  uint16_t cs = (uint16_t)c16_pop16();
  SP = (SP & 0xffff0000u) | ((SP + (uint32_t)bytes) & 0xffff);
  AX = (AX & 0xffff0000u) | (r & 0xffff);
  DX = (DX & 0xffff0000u) | ((r >> 16) & 0xffff);
  c16_setseg(CS_, cs);
  C.ip = ip;
  return 1;
}
static int farcall(uint16_t sel, uint16_t off) {
  if (sel != g_thunk_sel) return 0;
  if (off >= NIMP) lk_fatal("paint: bad import thunk %u", off);
  return api_call(off);
}

/* ---- DOS int 21h with 16:16 pointers; int 1Ah ticks */
static int intr(int n) {
  if (n == 0x1a) {
    uint32_t t = (uint32_t)((uint64_t)host_ticks_ms() * 182 / 10000);
    CX = (CX & 0xffff0000u) | (t >> 16); DX = (DX & 0xffff0000u) | (t & 0xffff); AX &= 0xffffff00u;
    return 1;
  }
  if (n != 0x21) return 0;
  uint32_t ah = (AX >> 8) & 0xff;
  switch (ah) {
    case 0x4c: g_exit_code = (int)(AX & 0xff); longjmp(g_exit_jb, 1);
    case 0x2f: BX = (BX & 0xffff0000u) | (g_dta_far & 0xffff); c16_setseg(ES_, (uint16_t)(g_dta_far >> 16)); return 1;
    case 0x30: AX = (AX & 0xffff0000u) | 0x0005; BX &= 0xffff0000u; CX &= 0xffff0000u; return 1;
    case 0x1c: case 0x1b: /* allocation info: AL sectors/cluster, CX bytes/sector, DX clusters, DS:BX media byte */
      AX = (AX & 0xffffff00u) | 64; CX = (CX & 0xffff0000u) | 512; DX = (DX & 0xffff0000u) | 0xffff;
      W8(g_scratch, 0xf8); BX &= 0xffff0000u; c16_setseg(DS_, g_scratch_sel); return 1;
    case 0x2b: case 0x2d: AX &= 0xffffff00u; return 1;
  }
  static const uint8_t dsdx[] = {0x09, 0x1a, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3f, 0x40, 0x41, 0x43, 0x4e, 0x56, 0x5a, 0x5b};
  int ptr = memchr(dsdx, (int)ah, sizeof dsdx) != NULL;
  uint16_t dx = (uint16_t)DX;
  R.eax = AX & 0xffff; R.ebx = BX & 0xffff; R.ecx = CX & 0xffff; R.edx = DX & 0xffff;
  R.esi = SI & 0xffff; R.edi = DI & 0xffff;
  if (ptr) R.edx = C.sbase[DS_] + dx;
  if (ah == 0x47) R.esi = C.sbase[DS_] + (SI & 0xffff);
  if (ah == 0x56) R.edi = C.sbase[ES_] + (DI & 0xffff);
  if (ah == 0x1a) g_dta_far = ((uint32_t)C.sreg[DS_] << 16) | dx;
  R.cf = 0;
  dos_int21();
  AX = (AX & 0xffff0000u) | (R.eax & 0xffff);
  BX = (BX & 0xffff0000u) | (R.ebx & 0xffff);
  CX = (CX & 0xffff0000u) | (R.ecx & 0xffff);
  DX = (DX & 0xffff0000u) | (ptr ? dx : (R.edx & 0xffff));
  if (R.cf) C.flags |= 1; else C.flags &= ~1u;
  return 1;
}

/* window procedures of the program, called by the USER layer */
static uint32_t cb16(uint32_t cbp, int n, const uint32_t *args) {
  uint16_t sel = (uint16_t)(cbp >> 16);
  int ok = 0;
  for (int i = 0; i < g_nseg; i++) if (g_seg[i].sel == sel) ok = 1;
  if (!ok) { lk_log("paint: callback to unknown %08x", cbp); return 0; }
  if (n == 4) { c16_push16(args[0]); c16_push16(args[1]); c16_push16(args[2]); c16_push32(args[3]); }
  else for (int i = 0; i < n; i++) c16_push16(args[i]);
  return c16_call(sel, (uint16_t)cbp, g_dgroup);
}

/* ---- loading */
static int entry_target(int ord, int *seg, uint16_t *off) {
  uint32_t et = g_ne + rd16(g_ne + 0x04);
  int cur = 1;
  for (uint32_t p = et;;) {
    int cnt = g_exe[p], type = g_exe[p + 1];
    if (!cnt) return 0;
    p += 2;
    for (int i = 0; i < cnt; i++, cur++) {
      if (type == 0) continue;
      if (type == 0xff) { if (cur == ord) { *seg = g_exe[p + 3]; *off = rd16(p + 4); return 1; } p += 6; }
      else { if (cur == ord) { *seg = type; *off = rd16(p + 1); return 1; } p += 3; }
    }
    if (type == 0) continue;
  }
}
static int load(const char *dospath) {
  char hp[1024];
  if (!dos_to_host(dospath, hp, sizeof hp, 0)) { lk_log("paint: %s not found", dospath); return 0; }
  FILE *f = vfs_fopen(hp, "rb");
  if (!f) return 0;
  fseek(f, 0, SEEK_END);
  g_exelen = (size_t)ftell(f);
  fseek(f, 0, SEEK_SET);
  free(g_exe);
  g_exe = (uint8_t *)malloc(g_exelen);
  if (fread(g_exe, 1, g_exelen, f) != g_exelen) { fclose(f); return 0; }
  fclose(f);
  g_ne = rd16(0x3c);
  if (g_exe[g_ne] != 'N' || g_exe[g_ne + 1] != 'E') return 0;
  g_nseg = rd16(g_ne + 0x1c);
  g_autodata = rd16(g_ne + 0x0e) - 1;
  int align = rd16(g_ne + 0x32);
  uint32_t segtab = g_ne + rd16(g_ne + 0x22), modref = g_ne + rd16(g_ne + 0x28), impnam = g_ne + rd16(g_ne + 0x2a);
  if (g_nseg > NSEG) return 0;
  for (int i = 0; i < g_nseg; i++) {
    uint32_t off = (uint32_t)rd16(segtab + i * 8) << align, sz = rd16(segtab + i * 8 + 2);
    uint32_t p = gmalloc(0x10000);
    if (off) memcpy(MEM + p, g_exe + off, sz ? sz : 0x10000);
    g_seg[i].flat = p;
    g_seg[i].size = sz ? sz : 0x10000;
    g_seg[i].sel = sel_alloc(p, 0xffff);
  }
  /* relocations */
  char mods[8][16];
  int nmod = rd16(g_ne + 0x1e);
  for (int i = 0; i < nmod && i < 8; i++) { uint32_t o = impnam + rd16(modref + i * 2); snprintf(mods[i], 16, "%.*s", g_exe[o], (char *)g_exe + o + 1); }
  for (int s = 0; s < g_nseg; s++) {
    uint32_t off = (uint32_t)rd16(segtab + s * 8) << align, sz = rd16(segtab + s * 8 + 2), fl = rd16(segtab + s * 8 + 4);
    if (!(fl & 0x100) || !off) continue;
    uint32_t r = off + (sz ? sz : 0x10000);
    int n = rd16(r);
    uint8_t *seg = MEM + g_seg[s].flat;
    for (int k = 0; k < n; k++) {
      uint32_t e = r + 2 + (uint32_t)k * 8;
      int st = g_exe[e], ft = g_exe[e + 1];
      uint32_t so = rd16(e + 2), a1 = rd16(e + 4), a2 = rd16(e + 6);
      uint16_t tsel = 0, toff = 0;
      int equ = -1;
      switch (ft & 3) {
        case 0:
          if (a1 == 0xff) { int es_; if (!entry_target((int)a2, &es_, &toff)) { lk_log("paint: entry %u?", a2); continue; } tsel = g_seg[es_ - 1].sel; }
          else { tsel = g_seg[a1 - 1].sel; toff = (uint16_t)a2; }
          break;
        case 1: {
          const char *m = a1 >= 1 && (int)a1 <= nmod ? mods[a1 - 1] : "?";
          int idx = -1;
          for (int i = 0; i < NIMP; i++) if (!strcmp(g_imps[i].mod, m) && g_imps[i].ord == (int)a2) { idx = i; break; }
          if (idx < 0) { lk_log("paint: import %s.%u unknown", m, a2); continue; }
          if (!strcmp(g_imps[idx].args, "EQU")) equ = g_imps[idx].equ;
          else { tsel = g_thunk_sel; toff = (uint16_t)idx; }
          break;
        }
        default: continue;  /* by name / OS fixups (FPU): none needed */
      }
      for (uint32_t o = so;;) {
        uint32_t next = seg[o] | (seg[o + 1] << 8);
        uint32_t add = (ft & 4) ? next : 0;
        switch (st) {
          case 0: seg[o] = (uint8_t)((equ >= 0 ? (uint32_t)equ : toff) + add); break;
          case 2: { uint32_t v = (equ >= 0 ? (uint32_t)equ : tsel) + add; seg[o] = (uint8_t)v; seg[o + 1] = (uint8_t)(v >> 8); break; }
          case 3: { uint32_t v = toff + add; seg[o] = (uint8_t)v; seg[o + 1] = (uint8_t)(v >> 8); seg[o + 2] = (uint8_t)tsel; seg[o + 3] = (uint8_t)(tsel >> 8); break; }
          case 5: { uint32_t v = (equ >= 0 ? (uint32_t)equ : toff) + add; seg[o] = (uint8_t)v; seg[o + 1] = (uint8_t)(v >> 8); break; }
          default: lk_log("paint: relocation type %d not supported", st); break;
        }
        if ((ft & 4) || next == 0xffff || next >= 0xffff || next == o) break;
        o = next;
      }
    }
  }
  res_parse();
  return 1;
}

static void paint_fatal(void) { g_exit_code = -1; longjmp(g_exit_jb, 2); }

int paint_main(const char *args) {
  lk_log("paint: start '%s'", args);
  extern int lk_mem_init(void);
  if (!lk_mem_init()) return -1;
  win_init();
  dos_set_cwd("C:\\LEXIKIDS\\PAINT");
  c16_reset();
  g_thunk_sel = sel_alloc(0, 0);
  g_ret_sel = sel_alloc(0, 0);
  g_scratch = gmalloc(256);
  g_scratch_sel = sel_alloc(g_scratch, 255);
  g_nicons = 0;
  memset(g_gm, 0, sizeof g_gm);
  g_dta_far = 0;
  if (!load("\\PAINT\\PAINT.EXE")) { lk_log("paint: cannot load PAINT.EXE"); dos_set_cwd("C:\\LEXIKIDS"); return -1; }
  C16H.farcall = farcall;
  C16H.intr = intr;
  C16H.ret_sel = g_ret_sel;
  win_cb16_hook = cb16;
  g_dgroup = g_seg[g_autodata].sel;
  /* DGROUP: data, local heap, stack (as the Windows loader lays it out) */
  uint32_t dsz = rd16(g_ne + rd16(g_ne + 0x22) + (uint32_t)g_autodata * 8 + 6);
  uint32_t heap = rd16(g_ne + 0x10), stack = rd16(g_ne + 0x12);
  uint32_t stack_lo = (dsz + heap + 15) & ~15u, sp = (stack_lo + stack) & ~1u;
  if (sp > 0xfff0) sp = 0xfff0;
  lh_init(sp + 16, 0xfff0);
  uint32_t dgf = g_seg[g_autodata].flat;
  W16(dgf + 0x0a, stack_lo); W16(dgf + 0x0c, stack_lo); W16(dgf + 0x0e, sp);
  /* PSP with the command line */
  uint32_t psp = gmalloc(256);
  g_psp_sel = sel_alloc(psp, 255);
  W8(psp, 0xcd); W8(psp + 1, 0x20);
  int l = (int)strlen(args);
  if (l > 125) l = 125;
  W8(psp + 0x80, (uint32_t)l);
  memcpy(MEM + psp + 0x81, args, (size_t)l);
  MEM[psp + 0x81 + l] = 0;   /* WinMain's lpCmdLine = ES:BX = PSP:81h, zero-terminated */
  int cs = rd16(g_ne + 0x16), ip = rd16(g_ne + 0x14);
  c16_setseg(CS_, g_seg[cs - 1].sel);
  C.ip = (uint32_t)ip;
  c16_setseg(DS_, g_dgroup);
  c16_setseg(SS_, g_dgroup);
  c16_setseg(ES_, g_psp_sel);
  SP = sp;
  BX = stack; CX = heap; DI = g_dgroup; SI = 0;
  C.flags = 0x202;
  lk_log("paint: loaded, %d segments, DGROUP %04x (data %x, heap %x, stack %x, sp %x), %d resources", g_nseg, g_dgroup, dsz, heap, stack, sp, g_nres);
  g_exit_code = 0;
  int how = setjmp(g_exit_jb);
  if (!how) {
    lk_fatal_hook = paint_fatal;
    for (;;) c16_step();
  }
  lk_fatal_hook = NULL;
  win_cb16_hook = NULL;
  C16H.farcall = NULL;
  C16H.intr = NULL;
  dos_set_cwd("C:\\LEXIKIDS");
  lk_log("paint: exit %d%s", g_exit_code, how == 2 ? " (after an error)" : "");
  return g_exit_code;
}
