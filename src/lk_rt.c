/* LexiKIDS port: runtime for the recompiled Win386 image.
 * CPU helpers, guest memory and selectors, control-transfer dispatch, DPMI (int 31h) and DOS (int 21h) services. */
#include "lk_cpu.h"
#include "lk_host.h"
#include "lk_win.h"
#include "lk_vfs.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <setjmp.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>

lk_cpu R;
uint8_t *MEM;
uint64_t lk_ct_n, lk_ct_from = ~0ull, lk_ct_to;
void lk_ctrace_log(uint32_t t) {
  lk_log("c %llu %06x esp=%08x eax=%08x ecx=%08x edx=%08x ebx=%08x ebp=%08x esi=%08x edi=%08x", (unsigned long long)lk_ct_n, t,
         R.esp, R.eax, R.ecx, R.edx, R.ebx, R.ebp, R.esi, R.edi);
}
static void ctrace_init(void) {
  const char *e = getenv("LK_CTRACE");
  if (!e) return;
  char *q;
  lk_ct_from = strtoull(e, &q, 0);
  lk_ct_to = lk_ct_from + (*q == ',' ? strtoull(q + 1, NULL, 0) : 100000);
}

/* ------------------------------------------------------------------------------------------------ log */
static FILE *g_log;
void lk_log(const char *fmt, ...) {
  va_list ap;
  if (!g_log) {
    char p[512];
    snprintf(p, sizeof p, "%s/myfirstencyclopedia.log", host_base_dir());
    g_log = fopen(p, "w");
    if (!g_log) g_log = stderr;
  }
  va_start(ap, fmt);
  vfprintf(g_log, fmt, ap);
  va_end(ap);
  fputc('\n', g_log);
  fflush(g_log);
#ifdef LK_LOG_STDERR
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
#endif
}

void (*lk_fatal_hook)(void);
_Noreturn void lk_fatal(const char *fmt, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  lk_log("FATAL: %s", buf);
  if (lk_fatal_hook) { void (*h)(void) = lk_fatal_hook; lk_fatal_hook = NULL; h(); }
  lk_log("  eax=%08x ebx=%08x ecx=%08x edx=%08x esi=%08x edi=%08x ebp=%08x esp=%08x", R.eax, R.ebx, R.ecx, R.edx,
         R.esi, R.edi, R.ebp, R.esp);
  /* guest stack: likely return addresses */
  for (int i = 0; i < 48 && R.esp + i * 4 + 4 < LK_MEM_SIZE; i++) {
    uint32_t v = M32(R.esp + i * 4);
    if (v < 0x95600 && v > 0x1000
#ifndef LK_INTERP
        && lk_lookup(v) == NULL
#endif
        ) lk_log("  stack+%03x: %08x", i * 4, v);
  }
  host_fatal(buf);
  exit(1);
}

_Noreturn void lk_trap(uint32_t addr, const char *what) { lk_fatal("trap at %06x: %s", addr, what); }
_Noreturn void lk_divzero(uint32_t addr) { lk_fatal("divide by zero at %06x", addr); }

/* ------------------------------------------------------------------------------------------------ x87 */
double MF80(uint32_t a) {
  uint64_t m = M64(a);
  uint32_t se = M16(a + 8);
  int e = se & 0x7fff;
  if (e == 0 && m == 0) return (se & 0x8000) ? -0.0 : 0.0;
  double v = ldexp((double)m, e - 16383 - 63);
  return (se & 0x8000) ? -v : v;
}
void WF80(uint32_t a, double v) {
  uint16_t se = 0;
  uint64_t m = 0;
  if (v != 0.0) {
    int e;
    double f = frexp(fabs(v), &e); /* v = f * 2^e, 0.5 <= f < 1 */
    m = (uint64_t)ldexp(f, 64);
    se = (uint16_t)(e - 1 + 16383);
  }
  if (signbit(v)) se |= 0x8000;
  W64(a, m);
  W16(a + 8, se);
}
static uint32_t g_fcc; /* C0/C2/C3 bits */
void lk_fcom(double a, double b) {
  if (isnan(a) || isnan(b)) g_fcc = 0x4500;
  else if (a > b) g_fcc = 0;
  else if (a < b) g_fcc = 0x0100;
  else g_fcc = 0x4000;
}
uint32_t lk_fsw(void) { return (g_fcc & 0x4700) | ((R.ftop & 7) << 11); }
void lk_finit(void) { R.ftop = 0; R.fcw = 0x37f; g_fcc = 0; }
double lk_fround(double v) {
  switch ((R.fcw >> 10) & 3) {
    case 0: return nearbyint(v);
    case 1: return floor(v);
    case 2: return ceil(v);
    default: return trunc(v);
  }
}
int32_t lk_fsat32(double v) {
  if (!(v >= -2147483648.0 && v <= 2147483647.0)) return (int32_t)0x80000000;
  return (int32_t)v;
}
int32_t lk_fsat16(double v) {
  if (!(v >= -32768.0 && v <= 32767.0)) return -32768;
  return (int32_t)v;
}

/* ------------------------------------------------------------------------------------------------ selectors */
#define NSEL 8192
static uint32_t g_selbase[NSEL];
static uint32_t g_sellim[NSEL];
static uint8_t g_selused[NSEL];

uint32_t sel_base(uint16_t sel) { return g_selbase[(sel >> 3) & (NSEL - 1)]; }
uint32_t sel_limit(uint16_t sel) { return g_sellim[(sel >> 3) & (NSEL - 1)]; }
uint16_t sel_alloc(uint32_t base, uint32_t limit) {
  for (int i = 16; i < NSEL; i++)
    if (!g_selused[i]) {
      g_selused[i] = 1;
      g_selbase[i] = base;
      g_sellim[i] = limit;
      return (uint16_t)((i << 3) | 7);
    }
  lk_fatal("out of selectors");
}
/* n consecutive selectors (Win16 huge blocks: selector increment 8) covering [base, base+size) */
uint16_t sel_alloc_n(uint32_t base, uint32_t size) {
  int n = (int)((size + 0xffffu) >> 16);
  if (n < 1) n = 1;
  for (int i = 16; i + n <= NSEL; i++) {
    int k;
    for (k = 0; k < n && !g_selused[i + k]; k++);
    if (k < n) { i += k; continue; }
    for (k = 0; k < n; k++) {
      uint32_t left = size - (uint32_t)k * 0x10000u;
      g_selused[i + k] = 1;
      g_selbase[i + k] = base + (uint32_t)k * 0x10000u;
      g_sellim[i + k] = left > 0x10000u ? 0xffffu : (left ? left - 1 : 0);
    }
    return (uint16_t)((i << 3) | 7);
  }
  lk_fatal("out of selectors (%d)", n);
}
int sel_valid(uint16_t sel) { int i = sel >> 3; return (sel & 7) == 7 && i >= 16 && i < NSEL && g_selused[i]; }
void sel_set(uint16_t sel, uint32_t base, uint32_t limit) {
  g_selbase[(sel >> 3) & (NSEL - 1)] = base;
  g_sellim[(sel >> 3) & (NSEL - 1)] = limit;
}
void sel_free(uint16_t sel) {
  int i = (sel >> 3) & (NSEL - 1);
  if (i >= 16) g_selused[i] = 0;
}
void lk_setseg(uint16_t *sel, uint32_t *base, uint16_t v) {
  *sel = v;
  *base = g_selbase[(v >> 3) & (NSEL - 1)];
}
/* far 16:16 pointer -> flat guest address */
uint32_t far2flat(uint32_t fp) {
  if (!fp) return 0;
  return sel_base((uint16_t)(fp >> 16)) + (fp & 0xffff);
}

/* ------------------------------------------------------------------------------------------------ guest heap */
/* A simple first-fit allocator with a free list, over [HEAP_LO, LK_MEM_SIZE). Blocks carry a 16-byte header. */
#define HEAP_LO 0x00200000u
typedef struct { uint32_t size, free, next, magic; } ghdr;
static uint32_t g_heap_top = HEAP_LO;
static uint32_t g_free_head;
uint32_t gmalloc(uint32_t n) {
  n = (n + 15) & ~15u;
  if (!n) n = 16;
  uint32_t prev = 0;
  for (uint32_t b = g_free_head; b; b = ((ghdr *)(MEM + b))->next) {
    ghdr *h = (ghdr *)(MEM + b);
    if (h->size >= n) {
      if (prev) ((ghdr *)(MEM + prev))->next = h->next;
      else g_free_head = h->next;
      h->free = 0;
      memset(MEM + b + 16, 0, h->size);
      return b + 16;
    }
    prev = b;
  }
  if (g_heap_top + 16 + n > LK_MEM_SIZE) lk_fatal("guest heap exhausted (%u)", n);
  uint32_t b = g_heap_top;
  g_heap_top += 16 + n;
  ghdr *h = (ghdr *)(MEM + b);
  h->size = n; h->free = 0; h->next = 0; h->magic = 0x4c4b4844;
  memset(MEM + b + 16, 0, n);
  return b + 16;
}
void gfree(uint32_t p) {
  if (!p) return;
  ghdr *h = (ghdr *)(MEM + p - 16);
  if (h->magic != 0x4c4b4844 || h->free) { lk_log("gfree: bad block %08x", p); return; }
  h->free = 1;
  h->next = g_free_head;
  g_free_head = p - 16;
}
uint32_t gheap_free(void) { return LK_MEM_SIZE - g_heap_top; }
uint32_t gsize(uint32_t p) { return p ? ((ghdr *)(MEM + p - 16))->size : 0; }
uint32_t gstrdup(const char *s) {
  uint32_t p = gmalloc((uint32_t)strlen(s) + 1);
  strcpy((char *)MEM + p, s);
  return p;
}

/* ------------------------------------------------------------------------------------------------ dispatch */
#ifndef LK_INTERP
const lk_apient *lk_api_table(unsigned *n) { *n = lk_apitab_n; return lk_apitab; }
lk_fn lk_lookup(uint32_t addr) {
  unsigned lo = 0, hi = lk_fntab_n;
  while (lo < hi) {
    unsigned mid = (lo + hi) / 2;
    if (lk_fntab[mid].addr < addr) lo = mid + 1;
    else hi = mid;
  }
  if (lo < lk_fntab_n && lk_fntab[lo].addr == addr) return lk_fntab[lo].fn;
  return NULL;
}
#ifdef LK_CALLSTATS
static uint32_t g_cs_addr[8192], g_cs_n[8192];
static void cs_dump(void) {
  FILE *f = fopen(getenv("LK_CALLSTATS"), "w");
  if (!f) return;
  for (int i = 0; i < 8192; i++) if (g_cs_n[i]) fprintf(f, "%06x %u\n", g_cs_addr[i], g_cs_n[i]);
  fclose(f);
}
static void cs_hit(uint32_t a) {
  static int init;
  if (!init) { init = 1; if (getenv("LK_CALLSTATS")) atexit(cs_dump); }
  uint32_t h = (a * 2654435761u) >> 19;
  for (;;) { if (!g_cs_n[h]) { g_cs_addr[h] = a; g_cs_n[h] = 1; return; } if (g_cs_addr[h] == a) { g_cs_n[h]++; return; } h = (h + 1) & 8191; }
}
#else
#define cs_hit(a) ((void)0)
#endif
void lk_call(uint32_t addr) {
  cs_hit(addr);
  lk_fn f = lk_lookup(addr);
  if (!f) lk_fatal("call to unknown address %08x", addr);
  f();
}
void lk_jmp(uint32_t addr) {
  lk_fn f = lk_lookup(addr);
  if (!f) lk_fatal("jump to unknown address %08x", addr);
  f();
}
static int g_unwinds;
void lk_unwind(uint32_t expected) {
  if (g_unwinds++ < 20) lk_log("unwind: returned to %08x, frame expected %08x", R.ret, expected);
}
#else
static int g_unwinds;
#endif

/* call a guest function with 32-bit stack arguments (pushed in the order given: pascal convention puts the first
 * argument deepest). Works for both pascal (callee pops) and cdecl (caller pops) because esp is restored. */
#define CB_RET 0x00fffff0u
uint32_t lk_guest_call(uint32_t fn, int n, const uint32_t *args) {
  lk_cpu save = R;
  for (int i = 0; i < n; i++) PUSH32(args[i]);
  PUSH32(CB_RET);
  lk_call(fn);
  if (R.ret != CB_RET) lk_log("guest call %08x: returned to %08x", fn, R.ret);
  uint32_t r = R.eax;
  uint32_t edx = R.edx;
  R = save;
  R.eax = r;
  R.edx = edx;
  return r;
}
/* 16:32 far callback (Win386 GetProc16 thunks call the 32-bit routine with a far call; the routine ends in retf n) */
uint32_t lk_guest_call_far(uint32_t fn, int n, const uint32_t *args) {
  lk_cpu save = R;
  for (int i = 0; i < n; i++) PUSH32(args[i]);
  PUSH32(g_code_sel);
  PUSH32(CB_RET);
  lk_call(fn);
  if (R.ret != CB_RET) lk_log("far guest call %08x: returned to %08x", fn, R.ret);
  uint32_t r = R.eax, edx = R.edx;
  R = save;
  R.eax = r;
  R.edx = edx;
  return r;
}
/* register-convention call (Watcom: eax, edx, ebx, ecx) */
uint32_t lk_guest_call_reg(uint32_t fn, uint32_t a, uint32_t d, uint32_t b, uint32_t c) {
  lk_cpu save = R;
  R.eax = a; R.edx = d; R.ebx = b; R.ecx = c;
  PUSH32(CB_RET);
  lk_call(fn);
  uint32_t r = R.eax;
  R = save;
  R.eax = r;
  return r;
}

/* ------------------------------------------------------------------------------------------------ DPMI */
void lk_int(int n, uint32_t site) {
  if (n == 0x31) {
    uint32_t ax = R.eax & 0xffff;
    R.cf = 0;
    switch (ax) {
      case 0x0600: case 0x0601: return;                 /* lock / unlock linear region */
      case 0x0202: R.ecx = (R.ecx & 0xffff0000u) | R.cs; R.edx = 0; return; /* get exception handler */
      case 0x0203: return;                              /* set exception handler: ignored */
      case 0x0204: R.ecx = (R.ecx & 0xffff0000u) | R.cs; R.edx = 0; return;
      case 0x0205: return;
      default:
        lk_log("int 31h ax=%04x at %06x: not handled", ax, site);
        R.cf = 1;
        return;
    }
  }
  lk_log("int %02xh at %06x ignored", n, site);
}

/* ------------------------------------------------------------------------------------------------ DOS */
#define NFH 64
static FILE *g_fh[NFH];
static char g_cwd[256] = "C:\\LEXIKIDS";
void dos_set_cwd(const char *p) { snprintf(g_cwd, sizeof g_cwd, "%s", p); }
static uint32_t g_dta;
static int g_errno_dos;

/* map a DOS path to a host path (case-insensitive lookup under host_base_dir()) */
static int ci_lookup(const char *dir, const char *name, char *out, size_t outn) {
  DIR *d = opendir(dir);
  if (!d) return 0;
  struct dirent *e;
  int ok = 0;
  while ((e = readdir(d))) {
    if (!strcasecmp(e->d_name, name)) {
      snprintf(out, outn, "%s/%s", dir, e->d_name);
      ok = 1;
      break;
    }
  }
  closedir(d);
  return ok;
}
/* mkdir -p for a host path (folders that exist only on the disc get a writable twin in the game folder) */
static void mkdir_p(const char *path) {
  char t[512];
  snprintf(t, sizeof t, "%s", path);
  size_t b = strlen(host_base_dir());
  for (char *q = t + b + 1; *q; q++)
    if (*q == '/') { *q = 0; mkdir(t, 0777); *q = '/'; }
  mkdir(t, 0777);
}
/* walk a DOS path through both layers: the disc image (see lk_vfs.h) and the game folder (host, writable).
 * host: the path in the game folder (exists if *hex), disc: "disc:/..." (exists if *dex).
 * Returns 1 if the path exists in a layer; 0 if not, with host = where it would be created and
 * *parent_ok = 1 when only the last component is missing. */
static int dos_resolve(const char *dos, char *host, size_t hn_, char *disc, size_t dn_, int *hex, int *dex, int *parent_ok) {
  const char *p = dos;
  char full[512];
  if (p[0] && p[1] == ':') p += 2;   /* drive letter */
  if (*p == '\\' || *p == '/') snprintf(full, sizeof full, "%s", p + 1);
  else {
    const char *c = g_cwd;
    if (c[0] && c[1] == ':') c += 2;
    if (*c == '\\') c++;
    snprintf(full, sizeof full, "%s%s%s", c, *c ? "\\" : "", p);
  }
  /* the CD root and the install dir are both our base dir: strip a leading LEXIKIDS\ install folder */
  if (!strncasecmp(full, "LEXIKIDS\\", 9)) memmove(full, full + 9, strlen(full + 9) + 1);
  else if (!strcasecmp(full, "LEXIKIDS")) full[0] = 0;
  *hex = 1; *dex = 1; *parent_ok = 0;
  snprintf(host, hn_, "%s", host_base_dir());
  snprintf(disc, dn_, "disc:");
  char *s = full;
  while (*s) {
    char comp[256];
    int k = 0;
    while (*s && *s != '\\' && *s != '/' && k < 255) comp[k++] = *s++;
    comp[k] = 0;
    while (*s == '\\' || *s == '/') s++;
    if (!k || !strcmp(comp, ".")) continue;
    if (!strcmp(comp, "..")) {
      char *sl = strrchr(host, '/');
      if (sl && sl > host + strlen(host_base_dir()) - 1) *sl = 0;
      sl = strrchr(disc, '/');
      if (sl) *sl = 0;
      continue;
    }
    char hn[512], dn[512];
    int hisdir = 0, disdir = 0;
    int hf = *hex && ci_lookup(host, comp, hn, sizeof hn);
    if (hf) { struct stat st; hisdir = !stat(hn, &st) && S_ISDIR(st.st_mode); }
    int df = *dex && vfs_disc_lookup(disc, comp, dn, sizeof dn, &disdir);
    if (!hf && !df) {
      size_t l = strlen(host);
      snprintf(host + l, hn_ - l, "/%s", comp);
      *hex = *dex = 0;
      *parent_ok = !*s;
      return 0;
    }
    /* a regular file used as a directory (the TREE bale): files "inside" it live next to it, e.g. ACE.RET */
    if (*s && (df ? !disdir : !hisdir)) continue;
    if (hf) snprintf(host, hn_, "%s", hn);
    else { size_t l = strlen(host); snprintf(host + l, hn_ - l, "/%s", strrchr(dn, '/') + 1); *hex = 0; }
    if (df) snprintf(disc, dn_, "%s", dn); else *dex = 0;
  }
  return 1;
}
/* map a DOS path to a host path: "disc:/..." if it is on the disc, else in the game folder.
 * create: a missing last component is returned as a host path in the game folder (its folders are created). */
int dos_to_host(const char *dos, char *out, size_t outn, int create) {
  char host[512], disc[512];
  int hex, dex, pok;
  if (dos_resolve(dos, host, sizeof host, disc, sizeof disc, &hex, &dex, &pok)) {
    /* a mounted disc wins over loose files (old extracted files of another language must not mix in) */
    snprintf(out, outn, "%s", dex ? disc : host);
    return 1;
  }
  snprintf(out, outn, "%s", host);
  if (!create || !pok) return 0;
  char par[512];
  snprintf(par, sizeof par, "%s", host);
  char *sl = strrchr(par, '/');
  if (sl) { *sl = 0; mkdir_p(par); }
  return 1;
}

static const char *gstr(uint32_t a) { return (const char *)MEM + a; }

static void dos_ret_err(int code) {
  R.cf = 1;
  R.eax = (R.eax & 0xffff0000u) | (uint32_t)code;
  g_errno_dos = code;
}

/* findfirst state: one search at a time (enough for the app) */
static char g_find_pat[64];
static vfs_dir *g_find_d;
static int match_pat(const char *pat, const char *name) {
  /* DOS 8.3 wildcard match, case-insensitive */
  for (; *pat; pat++, name++) {
    if (*pat == '*') {
      pat++;
      if (!*pat) return 1;
      if (*pat == '.') { const char *dot = strrchr(name, '.'); if (!dot) return !strcmp(pat, ".*") || !strcmp(pat, "."); name = dot; continue; }
      while (*name && toupper(*name) != toupper(*pat)) name++;
      if (!*name) return 0;
      continue;
    }
    if (!*name) return *pat == '.' && pat[1] == '*' && !pat[2];
    if (*pat != '?' && toupper(*pat) != toupper(*name)) return 0;
  }
  return !*name;
}
static int find_next(void) {
  const char *nm;
  int isdir;
  uint32_t size;
  while (g_find_d && (nm = vfs_readdir(g_find_d, &isdir, &size))) {
    if (!match_pat(g_find_pat, nm)) continue;
    uint8_t *d = MEM + g_dta;
    d[0x15] = isdir ? 0x10 : 0x20;
    W16(g_dta + 0x16, 0);
    W16(g_dta + 0x18, (16 << 9) | (1 << 5) | 1);
    W32(g_dta + 0x1a, size);
    char up[13];
    int k = 0;
    for (const char *q = nm; *q && k < 12; q++) up[k++] = (char)toupper(*q);
    up[k] = 0;
    strcpy((char *)d + 0x1e, up);
    R.cf = 0;
    return 1;
  }
  return 0;
}

void dos_int21(void) {
  uint32_t ah = (R.eax >> 8) & 0xff, al = R.eax & 0xff;
  char hp[1024];
  R.cf = 0;
  switch (ah) {
    case 0x0e: /* select drive */
      R.eax = (R.eax & 0xffffff00u) | 26; return;
    case 0x19: /* current drive: C: */
      R.eax = (R.eax & 0xffffff00u) | 2; return;
    case 0x1a: g_dta = R.edx; return;
    case 0x33: /* ctrl-break flag / boot drive */
      if ((R.eax & 0xff) == 5) R.edx = (R.edx & 0xffffff00u) | 3;  /* booted from C: */
      else if ((R.eax & 0xff) == 6) R.ebx = (R.ebx & 0xffff0000u) | 0x0a07;  /* true DOS version 7.10 */
      else R.edx &= 0xffffff00u;
      return;
    case 0x2f: R.ebx = g_dta; return;
    case 0x2a: { time_t t = time(NULL); struct tm *tm = localtime(&t);
      R.ecx = (R.ecx & 0xffff0000u) | (uint32_t)(tm->tm_year + 1900);
      R.edx = (R.edx & 0xffff0000u) | ((uint32_t)(tm->tm_mon + 1) << 8) | (uint32_t)tm->tm_mday;
      R.eax = (R.eax & 0xffffff00u) | (uint32_t)tm->tm_wday; return; }
    case 0x2c: { uint32_t ms = host_ticks_ms(); uint32_t s = ms / 1000;
      R.ecx = (R.ecx & 0xffff0000u) | (((s / 3600) % 24) << 8) | ((s / 60) % 60);
      R.edx = (R.edx & 0xffff0000u) | ((s % 60) << 8) | ((ms / 10) % 100); return; }
    case 0x36: /* free disk space */
      R.eax = (R.eax & 0xffff0000u) | 64; R.ebx = (R.ebx & 0xffff0000u) | 0x7fff;
      R.ecx = (R.ecx & 0xffff0000u) | 512; R.edx = (R.edx & 0xffff0000u) | 0xffff; return;
    case 0x39: dos_to_host(gstr(R.edx), hp, sizeof hp, 1); mkdir(hp, 0777); return;
    case 0x3b: /* chdir */
      snprintf(g_cwd, sizeof g_cwd, "%s", gstr(R.edx)); lk_log("dos chdir %s", g_cwd); return;
    case 0x3c: case 0x3d: { /* create / open */
      const char *name = gstr(R.edx);
      int create = ah == 0x3c;
      int ok = dos_to_host(name, hp, sizeof hp, create);
      FILE *f = NULL;
      if (ok) f = vfs_fopen(hp, create ? "w+b" : ((al & 3) == 0 ? "rb" : "r+b"));
      if (!f && !create && (al & 3)) f = vfs_fopen(hp, "rb");
      if (!f) { lk_log("dos open %s -> %s: not found", name, hp); dos_ret_err(2); return; }
      int h;
      for (h = 5; h < NFH && g_fh[h]; h++);
      if (h == NFH) { fclose(f); dos_ret_err(4); return; }
      g_fh[h] = f;
      lk_log("dos open %s -> %d", name, h);
      R.eax = (R.eax & 0xffff0000u) | (uint32_t)h; return; }
    case 0x3e: { int h = R.ebx & 0xffff; if (h < NFH && g_fh[h]) { fclose(g_fh[h]); g_fh[h] = NULL; } return; }
    case 0x3f: { int h = R.ebx & 0xffff;
      if (h >= NFH || !g_fh[h]) { dos_ret_err(6); return; }
      size_t n = fread(MEM + R.edx, 1, R.ecx, g_fh[h]);
      if (getenv("LK_TRACE_DOS")) lk_log("dos read h%d %u -> %u at %08x", h, R.ecx, (unsigned)n, R.edx);
      R.eax = (uint32_t)n; return; }
    case 0x40: { int h = R.ebx & 0xffff;
      if (h == 1 || h == 2) { fwrite(MEM + R.edx, 1, R.ecx, stderr); R.eax = R.ecx; return; }
      if (h >= NFH || !g_fh[h]) { dos_ret_err(6); return; }
      size_t n = R.ecx ? fwrite(MEM + R.edx, 1, R.ecx, g_fh[h]) : 0;
      R.eax = (uint32_t)n; return; }
    case 0x41: dos_to_host(gstr(R.edx), hp, sizeof hp, 0); if (remove(hp)) dos_ret_err(2); return;
    case 0x42: { int h = R.ebx & 0xffff;
      if (h >= NFH || !g_fh[h]) { dos_ret_err(6); return; }
      int32_t off = (int32_t)(((R.ecx & 0xffff) << 16) | (R.edx & 0xffff));
      if (fseek(g_fh[h], off, al == 0 ? SEEK_SET : al == 1 ? SEEK_CUR : SEEK_END)) { dos_ret_err(25); return; }
      long p = ftell(g_fh[h]);
      if (getenv("LK_TRACE_DOS")) lk_log("dos seek h%d %d/%u -> %ld", h, off, al, p);
      R.eax = (R.eax & 0xffff0000u) | ((uint32_t)p & 0xffff);
      R.edx = (R.edx & 0xffff0000u) | (((uint32_t)p >> 16) & 0xffff);
      return; }
    case 0x43: { /* get/set attributes */
      if (!dos_to_host(gstr(R.edx), hp, sizeof hp, 0)) { dos_ret_err(2); return; }
      int isdir; if (vfs_stat(hp, &isdir, NULL)) { dos_ret_err(2); return; }
      R.ecx = (R.ecx & 0xffff0000u) | (isdir ? 0x10u : 0x20u); return; }
    case 0x44: /* ioctl */
      if (al == 0) { int h = R.ebx & 0xffff; R.edx = (R.edx & 0xffff0000u) | (h < 3 ? 0x80d3u : 0x0002u); return; }
      if (al == 8) { R.eax = (R.eax & 0xffff0000u) | 1; return; }
      if (al == 9) { R.edx = (R.edx & 0xffff0000u) | 0; return; }
      dos_ret_err(1); return;
    case 0x47: { /* getcwd for drive dl */
      const char *c = g_cwd;
      if (c[0] && c[1] == ':') c += 2;
      if (*c == '\\') c++;
      strcpy((char *)MEM + R.esi, c); return; }
    case 0x4e: { /* findfirst */
      const char *pat = gstr(R.edx);
      const char *bs = strrchr(pat, '\\');
      char dirpart[256];
      if (bs) { snprintf(dirpart, sizeof dirpart, "%.*s", (int)(bs - pat), pat); snprintf(g_find_pat, sizeof g_find_pat, "%s", bs + 1); }
      else { snprintf(dirpart, sizeof dirpart, "."); snprintf(g_find_pat, sizeof g_find_pat, "%s", pat); }
      if (g_find_d) vfs_closedir(g_find_d);
      { char host[512], disc[512]; int hex, dex, pok;
        if (!dos_resolve(dirpart, host, sizeof host, disc, sizeof disc, &hex, &dex, &pok)) hex = dex = 0;
        g_find_d = vfs_opendir2(hex ? host : NULL, dex ? disc : NULL); }
      if (!find_next()) { lk_log("dos findfirst %s: none", pat); dos_ret_err(18); }
      return; }
    case 0x4f: if (!find_next()) dos_ret_err(18); return;
    case 0x57: /* file date/time */
      if (al == 0) { R.ecx = (R.ecx & 0xffff0000u); R.edx = (R.edx & 0xffff0000u) | ((16 << 9) | (1 << 5) | 1); }
      return;
    case 0x59: R.eax = (R.eax & 0xffff0000u) | (uint32_t)g_errno_dos; return;
    default:
      lk_log("int 21h ah=%02x al=%02x: not handled", ah, al);
      dos_ret_err(1);
  }
}

uint32_t dos_read(int h, uint32_t buf, uint32_t n) {
  if (h < 0 || h >= NFH || !g_fh[h]) return 0xffffffffu;
  return (uint32_t)fread(MEM + buf, 1, n, g_fh[h]);
}
uint32_t dos_write(int h, uint32_t buf, uint32_t n) {
  if (h < 0 || h >= NFH || !g_fh[h]) return 0xffffffffu;
  return (uint32_t)fwrite(MEM + buf, 1, n, g_fh[h]);
}

/* int86 / int86x / intdos from the Watcom C library (Win386 supervisor services). They use the 16-bit REGS layout:
 * ax, bx, cx, dx, si, di, cflag (words); SREGS = es, cs, ss, ds (words). Returns ax. */
static void mscdex(void) {
  uint32_t ax = R.eax & 0xffff;
  switch (ax) {
    case 0x1500: R.ebx = (R.ebx & 0xffff0000u) | 1; R.ecx = (R.ecx & 0xffff0000u) | 3; return; /* one CD drive: D: */
    case 0x150b: R.eax = (R.eax & 0xffff0000u) | (((R.ecx & 0xffff) == 3) ? 0x5ad8u : 0); R.ebx = (R.ebx & 0xffff0000u) | 0xadad; return;
    case 0x150c: R.ebx = (R.ebx & 0xffff0000u) | 0x0215; return;  /* MSCDEX 2.21 */
    case 0x150d: W8(R.esb + (R.ebx & 0xffff), 3); return;            /* drive letters into es:bx */
    case 0x1684: R.edi = 0; lk_setseg(&R.es, &R.esb, 0); return;  /* no VxD API entry points */
    case 0x1600: R.eax = (R.eax & 0xffffff00u) | 3; return;          /* enhanced mode Windows 3.x */
    default: lk_log("int 2fh ax=%04x: not handled", ax); R.cf = 1; return;
  }
}
uint32_t w386_int(int no, uint32_t in, uint32_t out, uint32_t sregs) {
  lk_cpu save = R;
  R.eax = M16(in); R.ebx = M16(in + 2); R.ecx = M16(in + 4); R.edx = M16(in + 6); R.esi = M16(in + 8); R.edi = M16(in + 10);
  R.cf = 0;
  if (sregs) lk_setseg(&R.es, &R.esb, (uint16_t)M16(sregs));
  if (no == 0x21) dos_int21();
  else if (no == 0x2f) mscdex();
  else if (no == 0x31) lk_int(0x31, 0);
  else { lk_log("int386(%02x) ax=%04x: not handled", no, R.eax & 0xffff); R.cf = 1; }
  W16(out, R.eax); W16(out + 2, R.ebx); W16(out + 4, R.ecx); W16(out + 6, R.edx); W16(out + 8, R.esi); W16(out + 10, R.edi);
  W16(out + 12, R.cf);
  if (sregs) W16(sregs, R.es);
  uint32_t r = R.eax & 0xffff;
  R = save;
  return r;
}

/* VTD (virtual timer device) PM API: 0x100 system time, 0x101 VM execution time, both in ms */
int lk_hle_vtd_time(void) { R.eax = host_ticks_ms() + 1000; return 0; }

/* ------------------------------------------------------------------------------------------------ far calls */
void lk_farcall(uint32_t site, uint32_t next) {
  /* decode the gate: [prefix] ff 1d imm32 */
  const uint8_t *p = MEM + site;
  if (p[0] == 0x2e || p[0] == 0x26 || p[0] == 0x3e) p++;
  uint32_t gate = 0;
  if (p[0] == 0xff && p[1] == 0x1d) memcpy(&gate, p + 2, 4);
  if (gate == 0xa3054) { dos_int21(); return; }
  if (gate == 0xa3060 || gate == 0xa305a) {
    /* a cover the lifter did not replace: arguments start at esp+0x10 (three pushes after the call) */
    win_api_gate(R.ebx >> 16, R.esp + 0x10);
    return;
  }
  if (gate == 0xa307e) { win_call16(R.edi); return; }
  lk_fatal("far call at %06x through %08x not handled", site, gate);
}
/* ---- program exit / restart (the KALOAD loop in lk_kaload.c starts the next program in the same process) */
static jmp_buf *g_exit_jb;
static int g_exit_code;
void lk_program_exit(int code) {
  g_exit_code = code;
  if (g_exit_jb) longjmp(*g_exit_jb, 1);
  host_exit(code);
}
int lk_run_program(const uint8_t *img, uint32_t imglen, const char *cmdline) {
  jmp_buf jb;
  g_exit_jb = &jb;
  if (!setjmp(jb)) g_exit_code = lk_start(img, imglen, cmdline);
  g_exit_jb = NULL;
  return g_exit_code;
}
void rt_reset(void) {
  for (int i = 0; i < NFH; i++) if (g_fh[i]) { fclose(g_fh[i]); g_fh[i] = NULL; }
  if (g_find_d) { vfs_closedir(g_find_d); g_find_d = NULL; }
  memset(g_selbase, 0, sizeof g_selbase); memset(g_sellim, 0, sizeof g_sellim); memset(g_selused, 0, sizeof g_selused);
  g_heap_top = HEAP_LO; g_free_head = 0;
  g_unwinds = 0; g_fcc = 0;
  snprintf(g_cwd, sizeof g_cwd, "C:\\LEXIKIDS");
  g_dta = 0; g_errno_dos = 0;
  g_flat_sel = g_code_sel = 0;
}
void lk_retf(uint32_t site, int n) {
  if (site == 0x85a65 || site == 0x85a86) {
    lk_log("program exit (retf at %06x), eax=%08x", site, R.eax);
    lk_program_exit((int)R.eax);
  }
  /* far return: only callbacks entered through lk_guest_call_far end this way */
  R.ret = POP32();
  POP32(); /* cs */
  R.esp += (uint32_t)n;
  (void)site;
}

/* ------------------------------------------------------------------------------------------------ string ops */
void lk_rep_movsb(uint32_t srcbase) {
  uint32_t n = R.ecx;
  if (!n) return;
  if (R.df) { while (R.ecx) { W8(R.esb + R.edi, M8(srcbase + R.esi)); R.esi--; R.edi--; R.ecx--; } return; }
  memmove(MEM + R.esb + R.edi, MEM + srcbase + R.esi, n);
  R.esi += n; R.edi += n; R.ecx = 0;
}
void lk_rep_movsd(uint32_t srcbase) {
  uint32_t n = R.ecx;
  if (!n) return;
  if (R.df) { while (R.ecx) { W32(R.esb + R.edi, M32(srcbase + R.esi)); R.esi -= 4; R.edi -= 4; R.ecx--; } return; }
  uint32_t d = R.esb + R.edi, s = srcbase + R.esi;
  if (d > s && d < s + n * 4) { /* overlapping forward copy: element by element semantics */
    for (uint32_t i = 0; i < n; i++) W32(d + i * 4, M32(s + i * 4));
  } else memmove(MEM + d, MEM + s, (size_t)n * 4);
  R.esi += n * 4; R.edi += n * 4; R.ecx = 0;
}
void lk_rep_stosb(void) {
  uint32_t n = R.ecx;
  if (!n) return;
  if (R.df) { while (R.ecx) { W8(R.esb + R.edi, R.eax); R.edi--; R.ecx--; } return; }
  memset(MEM + R.esb + R.edi, (int)(R.eax & 0xff), n);
  R.edi += n; R.ecx = 0;
}
void lk_rep_stosd(void) {
  uint32_t n = R.ecx;
  if (!n) return;
  if (R.df) { while (R.ecx) { W32(R.esb + R.edi, R.eax); R.edi -= 4; R.ecx--; } return; }
  uint32_t d = R.esb + R.edi;
  for (uint32_t i = 0; i < n; i++) W32(d + i * 4, R.eax);
  R.edi += n * 4; R.ecx = 0;
}

/* ------------------------------------------------------------------------------------------------ start */
#define ENTRY 0x00085912u
#define IMG_LEN_MAX 0xa3bd8u
#define STACK_TOP 0x000c18d0u
#define CMDLINE_BUF 0x000c1900u

uint16_t g_flat_sel, g_code_sel;

int lk_mem_init(void) {
  if (!MEM) MEM = (uint8_t *)host_alloc_guest(LK_MEM_SIZE);
  return MEM != NULL;
}
int lk_start(const uint8_t *img, uint32_t imglen, const char *cmdline) {
  lk_mem_init();
  if (!MEM) { lk_log("cannot allocate guest memory"); return 1; }
  memset(MEM, 0, LK_MEM_SIZE);
  memcpy(MEM, img, imglen);
  /* the program's relocations are relative to base 0: the image is used as is */
  g_flat_sel = sel_alloc(0, LK_MEM_SIZE - 1);
  g_code_sel = sel_alloc(0, LK_MEM_SIZE - 1);
  memset(&R, 0, sizeof R);
  R.cs = g_code_sel;
  lk_setseg(&R.ds, &R.dsb, g_flat_sel);
  lk_setseg(&R.es, &R.esb, g_flat_sel);
  lk_setseg(&R.ss, &R.ssb, g_flat_sel);
  lk_setseg(&R.fs, &R.fsb, 0);
  lk_setseg(&R.gs, &R.gsb, g_flat_sel);
  lk_finit();
  win_init();
  /* Win386 header (filled by the 16-bit supervisor in the original) */
  W16(0xa3010, g_flat_sel);
  W16(0xa3012, WIN_HINSTANCE); /* hInstance (WinMain's first argument) */
  W16(0xa3014, 0);            /* hPrevInstance */
  /* The disc starts ACER.EXE through KALOAD.EXE, which measures memory and appends its findings. Without -LOC the
   * startup script decides the machine is "slow / low memory" and turns off music and animation. Values in KB. */
  char full[512];
  snprintf(full, sizeof full, "%s", cmdline);
  if (!strstr(full, "-KALOAD")) strncat(full, " -KALOAD ACE.RET -iniSect tree -cd", sizeof full - strlen(full) - 1);
  if (!strstr(full, "-LOC")) strncat(full, " -VFM 24000 -VFB 16000 -LOC 16000", sizeof full - strlen(full) - 1);
  cmdline = full;
  uint32_t cl = gstrdup(cmdline);
  uint16_t clsel = sel_alloc(cl, 0xffff);
  W32(0xa3016, (uint32_t)clsel << 16);
  W16(0xa301a, 1);            /* nCmdShow = SW_SHOWNORMAL */
  /* far pointer to the supervisor word that receives the 32-bit exit routine */
  uint32_t hook = gmalloc(16);
  W32(0xa3044, hook);
  W16(0xa3048, g_flat_sel);
  W8(0xa301c, 1);
  W16(0xa3020, 0x0a03);       /* Windows version 3.10 */
  W16(0xa3022, g_flat_sel);
  W32(0xa3094, 0);
  /* entry registers: gs = flat data selector, bl = 0 (an application, not a DLL), ecx = command line buffer */
  R.gs = g_flat_sel;
  R.ebx = 0;
  R.ecx = CMDLINE_BUF;
  R.esp = STACK_TOP;
  PUSH32(CB_RET);
  ctrace_init();
  lk_log("starting at 85912, cmdline '%s'", cmdline);
  lk_call(ENTRY);
  lk_log("entry returned, eax=%08x", R.eax);
  return (int)R.eax;
}
