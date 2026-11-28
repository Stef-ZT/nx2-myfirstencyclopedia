/* LexiKIDS port: load ACER.EXE from the user's disc at startup (interpreter build).
 *
 * ACER.EXE is a Watcom Win386 program: a 16-bit NE "supervisor" with a bound 32-bit flat image (REX "MQ" format).
 * This file
 *   - extracts the 32-bit image (it is used as is at address 0: its relocations are relative to base 0),
 *   - finds the program's Win16 API covers (`mov ebx, slot<<16|thunk ; call far cs:[gate]`) and names them from the
 *     supervisor's import relocations (module + ordinal -> lk_win16_ords.inc) or the DLL function names stored after
 *     lazily resolved covers,
 *   - registers covers and the replaced helpers with the interpreter (lk_cpu32.c).
 * Only the published ACER.EXE build is known (the German and English discs carry the identical file); the few fixed
 * addresses below belong to that build. */
#include "lk_cpu.h"
#include "lk_win.h"
#include "lk_host.h"
#include "lk_vfs.h"
#include "lk_cpu32.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lk_win16_ords.inc"

#define ACER_SIZE 774136u
#define ACER_CRC32 0x4cb0d551u

static uint32_t crc32(const uint8_t *p, size_t n) {
  uint32_t c = 0xffffffffu;
  for (size_t i = 0; i < n; i++) {
    c ^= p[i];
    for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
  }
  return ~c;
}
static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t u32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* internal supervisor services (relocation "seg 255 off N") */
static const char *int_name(unsigned off, char *buf, size_t n) {
  switch (off) {
    case 0x04: return "AppendMenu";
    case 0x05: return "CreateBitmap";
    case 0x07: return "CreateDIBitmap";
    case 0x08: return "Escape";
    case 0x09: return "GetBitmapBits";
    case 0x0c: return "GetMessage";
    case 0x0f: return "PeekMessage";
    case 0x13: return "SetDIBitsToDevice";
    case 0x15: return "StretchDIBits";
    case 0x16: return "WinHelp";
    case 0x18: return "AllocAlias16";
    case 0x34: return "FreeAlias16";
    case 0x1a: return "w386_GrowHeap";
    case 0x23: return "w386_access";
    case 0x24: return "w386_unlink";
    case 0x25: return "w386_errno";
  }
  snprintf(buf, n, "w386_%x", off);
  return buf;
}

/* supervisor segment 2 relocations, by offset */
typedef struct { uint16_t off; uint8_t kind; char mod[16]; uint16_t a, b; } nerel;
static nerel *g_rel;
static int g_nrel;
static const nerel *rel_at(unsigned off) {
  for (int i = 0; i < g_nrel; i++) if (g_rel[i].off == off) return &g_rel[i];
  return NULL;
}
static int ne_relocs(const uint8_t *d, size_t len) {
  uint32_t ne = u16(d + 0x3c);
  if (ne + 64 > len || d[ne] != 'N' || d[ne + 1] != 'E') return 0;
  const uint8_t *h = d + ne;
  unsigned segcnt = u16(h + 0x1c), modcnt = u16(h + 0x1e), segtab = u16(h + 0x22), modref = u16(h + 0x28), impnam = u16(h + 0x2a);
  unsigned align = u16(h + 0x32);
  if (segcnt < 2) return 0;
  const uint8_t *se = h + segtab + 8;   /* segment 2 */
  uint32_t off = (uint32_t)u16(se) << align, sz = u16(se + 2), fl = u16(se + 4);
  if (!(fl & 0x100)) return 0;
  uint32_t r = off + (sz ? sz : 0x10000);
  if (r + 2 > len) return 0;
  unsigned n = u16(d + r);
  g_rel = (nerel *)calloc(n, sizeof *g_rel);
  g_nrel = 0;
  for (unsigned k = 0; k < n; k++) {
    const uint8_t *e = d + r + 2 + k * 8;
    uint8_t ft = e[1];
    uint16_t so = u16(e + 2), a = u16(e + 4), b = u16(e + 6);
    nerel *x = NULL;
    for (int i = 0; i < g_nrel; i++) if (g_rel[i].off == so) x = &g_rel[i];
    if ((ft & 3) == 1) {   /* import by ordinal: later entries replace earlier ones */
      if (!x) x = &g_rel[g_nrel++];
      x->off = so; x->kind = 1; x->a = a; x->b = b;
      if (a >= 1 && a <= modcnt) {
        unsigned o = u16(h + modref + (a - 1) * 2);
        const uint8_t *s = h + impnam + o;
        unsigned l = s[0] < sizeof x->mod ? s[0] : sizeof x->mod - 1;
        memcpy(x->mod, s + 1, l); x->mod[l] = 0;
      }
    } else if (!x) {       /* internal reference or import by name: first entry wins */
      x = &g_rel[g_nrel++];
      x->off = so; x->kind = (ft & 3) == 2 ? 2 : 3; x->a = a; x->b = b;
    }
  }
  return 1;
}

static lk_apient *g_api;
static unsigned g_napi;
const lk_apient *lk_api_table(unsigned *n) { *n = g_napi; return g_api; }

static int cmp_api(const void *a, const void *b) {
  uint32_t x = ((const lk_apient *)a)->cover, y = ((const lk_apient *)b)->cover;
  return x < y ? -1 : x > y;
}

/* find and name the covers; registers them with the interpreter */
static int find_covers(const uint8_t *img, uint32_t len) {
  unsigned cap = 256;
  g_api = (lk_apient *)calloc(cap, sizeof *g_api);
  g_napi = 0;
  for (uint32_t a = 0; a + 12 <= len; a++) {
    const uint8_t *p = img + a;
    if (p[0] != 0xbb || p[5] != 0x2e || p[6] != 0xff || p[7] != 0x1d || p[9] != 0x30 || p[10] != 0x0a || p[11] != 0) continue;
    if (p[8] != 0x60 && p[8] != 0x5a && p[8] != 0x72) continue;
    uint32_t ebx = u32(p + 1), hi = ebx >> 16, lo = ebx & 0xffff;
    uint32_t end = a + 12;
    /* function start: the last "push ebp; push edi; push esi" in the 0x40 bytes before the gate */
    int64_t st = -1;
    for (int64_t q = (int64_t)a - 3; q >= (int64_t)a - 0x40 && q >= 0; q--)
      if (img[q] == 0x55 && img[q + 1] == 0x57 && img[q + 2] == 0x56) { st = q; break; }
    if (st < 0) { lk_log("acer: cover at %06x without a function start", a); continue; }
    /* ret n / ret within 16 bytes */
    int64_t r2 = -1, r3 = -1;
    for (uint32_t q = end; q < end + 16 && q < len; q++) { if (r2 < 0 && img[q] == 0xc2) r2 = q; if (r3 < 0 && img[q] == 0xc3) r3 = q; }
    int ret = (r2 >= 0 && (r3 < 0 || r2 < r3)) ? u16(img + r2 + 1) : 0;
    /* result conversion right after the gate: movsx eax, ax / movzx eax, ax */
    int conv = (p[12] == 0x0f && p[13] == 0xbf && p[14] == 0xc0) ? 1 : (p[12] == 0x0f && p[13] == 0xb7 && p[14] == 0xc0) ? 2 : 0;
    /* lazily resolved DLL functions: DLL index byte + name after the cover's ret */
    char lazymod[16] = "", lazyname[64] = "";
    int64_t rr = -1;
    uint8_t want = ret ? 0xc2 : 0xc3;
    for (uint32_t q = end; q < end + 12 && q < len; q++) if (img[q] == want) { rr = q; break; }
    if (rr >= 0) {
      uint32_t q = (uint32_t)rr + (ret ? 3 : 1);
      while (q < (uint32_t)rr + 8 && (img[q] == 0 || img[q] == 0x90)) q++;
      if (q < len && img[q] < 10) {
        uint32_t e = q + 1;
        while (e < q + 64 && e < len && img[e]) e++;
        uint32_t nl = e - (q + 1);
        int ok = e < q + 64 && e < len && nl > 2 && nl < sizeof lazyname;
        for (uint32_t k = 0; ok && k < nl; k++) if (img[q + 1 + k] <= 32 || img[q + 1 + k] >= 127) ok = 0;
        if (ok) { snprintf(lazymod, sizeof lazymod, "dll%d", img[q]); memcpy(lazyname, img + q + 1, nl); lazyname[nl] = 0; }
      }
    }
    const char *mod = "None", *name = "?";
    char ibuf[32];
    const nerel *rl = rel_at(hi + 0x144);
    if (rl && rl->kind == 1) {
      mod = rl->mod;
      for (size_t k = 0; k < sizeof k_ords / sizeof k_ords[0]; k++)
        if (k_ords[k].ord == rl->b && !strcmp(k_ords[k].mod, rl->mod)) { name = k_ords[k].name; break; }
    } else if (rl) { mod = "INT"; name = int_name(rl->b, ibuf, sizeof ibuf); }
    if (lazyname[0]) { mod = lazymod; name = lazyname; }
    if (g_napi == cap) { cap *= 2; g_api = (lk_apient *)realloc(g_api, cap * sizeof *g_api); }
    lk_apient *x = &g_api[g_napi++];
    x->cover = (uint32_t)st; x->slot = hi; x->ret = ret;
    x->mod = strdup(mod); x->name = strdup(name);
    cpu32_add_cover((uint32_t)st, hi, lo, ret, conv);
    a = end - 1;
  }
  qsort(g_api, g_napi, sizeof *g_api, cmp_api);
  return (int)g_napi;
}

/* ---- public: load ACER.EXE bytes -> 32-bit image */
int lk_acer_load(const uint8_t *exe, size_t len, uint8_t **img_out, uint32_t *imglen_out) {
  uint32_t crc = crc32(exe, len);
  if (len != ACER_SIZE || crc != ACER_CRC32)
    lk_log("acer: ACER.EXE is not the known build (size %zu, crc %08x); trying anyway", len, crc);
  size_t mq = 0;
  for (size_t i = 0x9000; i + 32 < len; i++) if (exe[i] == 'M' && exe[i + 1] == 'Q') { mq = i; break; }
  if (!mq) { lk_log("acer: no bound 32-bit image (MQ) in ACER.EXE"); return 0; }
  const uint8_t *h = exe + mq;
  uint32_t lastpg = u16(h + 2), pages = u16(h + 4), hdrpara = u16(h + 8);
  uint32_t size = (pages - 1) * 512 + (lastpg ? lastpg : 512), hdr = hdrpara * 16;
  if (mq + size > len || hdr >= size) { lk_log("acer: bad MQ header"); return 0; }
  uint32_t imglen = size - hdr;
  uint8_t *img = (uint8_t *)malloc(imglen);
  memcpy(img, exe + mq + hdr, imglen);
  lk_log("acer: image %u bytes (header esp %08x eip %08x)", imglen, u32(h + 14), u32(h + 20));

  cpu32_reset_specials();
  free(g_rel); g_rel = NULL; g_nrel = 0;
  if (!ne_relocs(exe, len)) { lk_log("acer: cannot read the supervisor's relocations"); free(img); return 0; }
  int n = find_covers(img, imglen);
  lk_log("acer: %d API covers", n);
  /* helpers replaced by host code and the program's exit points (this ACER.EXE build) */
  cpu32_add_hle(0x909da, lk_hle_getproc16);
  cpu32_add_hle(0x8b6d4, lk_hle_getproc16);
  cpu32_add_hle(0x8b748, lk_hle_releaseproc16);
  cpu32_add_hle(0x79535, lk_hle_vtd_time);
  cpu32_set_exit_sites(0x85a65, 0x85a86);
  if (getenv("LK_DUMP_API"))
    for (unsigned i = 0; i < g_napi; i++)
      lk_log("apitab %x %x %s %s %d", g_api[i].cover, g_api[i].slot, g_api[i].mod, g_api[i].name, g_api[i].ret);
  *img_out = img;
  *imglen_out = imglen;
  return 1;
}

/* read ACER.EXE from the game folder (SUPPORT\ACER.EXE on the German disc, SUPPORT\CMN\ACER.EXE on the English one) */
int lk_acer_load_file(uint8_t **img, uint32_t *imglen) {
  static const char *const paths[] = {"C:\\SUPPORT\\ACER.EXE", "C:\\SUPPORT\\CMN\\ACER.EXE", "C:\\ACER.EXE"};
  for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
    char hp[1024];
    if (!dos_to_host(paths[i], hp, sizeof hp, 0)) continue;
    FILE *f = vfs_fopen(hp, "rb");
    if (!f) continue;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = (uint8_t *)malloc((size_t)n);
    size_t got = fread(d, 1, (size_t)n, f);
    fclose(f);
    lk_log("acer: %s (%ld bytes)", hp, n);
    int ok = got == (size_t)n && lk_acer_load(d, (size_t)n, img, imglen);
    free(d);
    return ok;
  }
  lk_log("acer: ACER.EXE not found (SUPPORT\\ACER.EXE or SUPPORT\\CMN\\ACER.EXE)");
  return 0;
}
