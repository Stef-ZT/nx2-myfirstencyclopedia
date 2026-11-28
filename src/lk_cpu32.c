/* LexiKIDS port: 32-bit x86 interpreter for the flat Win386 image of ACER.EXE (replaces the generated C code).
 *
 * The program is read from the user's disc at startup (lk_acer.c); this file only knows the x86 instruction set.
 * Semantics follow tools/lift.py exactly (same CPU state R, same flag formulas, same x87-as-double model), so the
 * runtime (lk_rt.c, lk_win16.c, ...) works unchanged:
 *   - memory is the flat block MEM; ds/ss/cs have base 0, es/fs/gs overrides add their selector base
 *   - flags live in R.cf/zf/sf/of/pfb (pfb = low result byte, parity on demand); AF is not modelled
 *   - call targets that are Win386 API covers or replaced helpers (lk_acer.c registers them) run host code
 *   - far calls through the Win386 gates go to lk_farcall, retf at the program's exit sites ends the program
 *   - lk_call(addr) runs until a ret/retf pops the host's return sentinel (CB_RET), so host -> guest callbacks nest
 * Self-modifying code works naturally: every instruction is decoded from memory when it runs. */
#include "lk_cpu.h"
#include "lk_win.h"
#include "lk_cpu32.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CB_RET 0x00fffff0u

/* ---------------------------------------------------------------------------------------------- special addresses */
typedef struct { uint32_t addr; int kind; uint32_t hi, lo; int ret, conv; int (*hle)(void); } special;
static special *g_sp;
static unsigned g_nsp, g_capsp;
static uint8_t *g_spbits;          /* one bit per byte address below g_spmax */
static uint32_t g_spmax;
static uint32_t g_exit1, g_exit2;  /* retf sites that end the program */

void cpu32_flush(void);
void cpu32_reset_specials(void) {
  cpu32_flush();
  free(g_sp); g_sp = NULL; g_nsp = g_capsp = 0;
  free(g_spbits); g_spbits = NULL; g_spmax = 0;
}
static void sp_add(special s) {
  if (g_nsp == g_capsp) { g_capsp = g_capsp ? g_capsp * 2 : 256; g_sp = (special *)realloc(g_sp, g_capsp * sizeof *g_sp); }
  g_sp[g_nsp++] = s;
  if (s.addr + 1 > g_spmax) {
    uint32_t nmax = (s.addr + 0x10000) & ~0xffffu;
    g_spbits = (uint8_t *)realloc(g_spbits, nmax / 8);
    memset(g_spbits + g_spmax / 8, 0, (nmax - g_spmax) / 8);
    g_spmax = nmax;
  }
  g_spbits[s.addr >> 3] |= (uint8_t)(1u << (s.addr & 7));
}
void cpu32_add_cover(uint32_t addr, uint32_t hi, uint32_t lo, int ret, int conv) {
  special s = {addr, 1, hi, lo, ret, conv, NULL};
  sp_add(s);
}
void cpu32_add_hle(uint32_t addr, int (*fn)(void)) {
  special s = {addr, 2, 0, 0, 0, 0, fn};
  sp_add(s);
}
void cpu32_set_exit_sites(uint32_t a, uint32_t b) { g_exit1 = a; g_exit2 = b; }
static const special *sp_find(uint32_t a) {
  if (a >= g_spmax || !(g_spbits[a >> 3] & (1u << (a & 7)))) return NULL;
  for (unsigned i = 0; i < g_nsp; i++) if (g_sp[i].addr == a) return &g_sp[i];
  return NULL;
}
/* run host code for a special address; the return address is on the stack. Returns the address to continue at. */
uint64_t cpu32_host_ns;   /* time spent in host code called from the interpreter (statistics) */
#include <time.h>
static inline uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static uint32_t sp_run_(const special *s);
static uint32_t sp_run(const special *s) { uint64_t t0 = now_ns(); uint32_t r = sp_run_(s); cpu32_host_ns += now_ns() - t0; return r; }
static uint32_t sp_run_(const special *s) {
  if (s->kind == 1) {
    lk_api(s->hi, s->lo, s->ret, s->addr, s->conv);
    uint32_t r = POP32(); R.esp += (uint32_t)s->ret;
    return r;
  }
  int n = s->hle();
  uint32_t r = POP32(); R.esp += (uint32_t)n;
  return r;
}

/* ---------------------------------------------------------------------------------------------- statistics */
uint64_t cpu32_icount;

/* ---------------------------------------------------------------------------------------------- registers */
/* run() keeps registers and flags in a local copy (the compiler can keep it in host registers: guest memory writes
 * through MEM cannot alias it) and syncs with R only around calls into the runtime */
typedef struct { uint32_t r[9]; uint32_t cf, zf, sf, of, pfb; } cst;   /* r[8] = 0: "no register" in decoded addresses */
static inline void cst_load(cst *X) { memcpy(X->r, &R.eax, 32); X->r[8] = 0; X->cf = R.cf; X->zf = R.zf; X->sf = R.sf; X->of = R.of; X->pfb = R.pfb; }
static inline void cst_save(const cst *X) { memcpy(&R.eax, X->r, 32); R.cf = X->cf; R.zf = X->zf; R.sf = X->sf; R.of = X->of; R.pfb = (uint8_t)X->pfb; }
#define SREG(n) (((uint16_t *)&R.es)[n])
#define SBASE(n) (((uint32_t *)&R.esb)[n])
static inline uint32_t msk(int sz) { return sz == 1 ? 0xffu : sz == 2 ? 0xffffu : 0xffffffffu; }
static inline uint32_t sbit(int sz) { return sz == 1 ? 0x80u : sz == 2 ? 0x8000u : 0x80000000u; }
static inline uint32_t getr(const cst *X, int n, int sz) {
  if (sz == 4) return X->r[n];
  if (sz == 2) return X->r[n] & 0xffff;
  return n < 4 ? X->r[n] & 0xff : (X->r[n - 4] >> 8) & 0xff;
}
static inline void setr(cst *X, int n, int sz, uint32_t v) {
  if (sz == 4) X->r[n] = v;
  else if (sz == 2) X->r[n] = (X->r[n] & 0xffff0000u) | (v & 0xffff);
  else if (n < 4) X->r[n] = (X->r[n] & 0xffffff00u) | (v & 0xff);
  else X->r[n - 4] = (X->r[n - 4] & 0xffff00ffu) | ((v & 0xff) << 8);
}
static inline uint32_t rdm(uint32_t a, int sz) { return sz == 4 ? M32(a) : sz == 2 ? M16(a) : M8(a); }
static inline void wrm(uint32_t a, int sz, uint32_t v) { if (sz == 4) W32(a, v); else if (sz == 2) W16(a, v); else W8(a, v); }

static inline int cond(const cst *X, int cc) {
  switch (cc) {
    case 0: return X->of != 0;
    case 1: return !X->of;
    case 2: return X->cf != 0;
    case 3: return !X->cf;
    case 4: return X->zf != 0;
    case 5: return !X->zf;
    case 6: return X->cf || X->zf;
    case 7: return !X->cf && !X->zf;
    case 8: return X->sf != 0;
    case 9: return !X->sf;
    case 10: return lk_parity((uint8_t)X->pfb);
    case 11: return !lk_parity((uint8_t)X->pfb);
    case 12: return (X->sf != 0) != (X->of != 0);
    case 13: return (X->sf != 0) == (X->of != 0);
    case 14: return X->zf || ((X->sf != 0) != (X->of != 0));
    default: return !X->zf && ((X->sf != 0) == (X->of != 0));
  }
}
static inline void szp(cst *X, uint32_t r, int sz) { X->zf = r == 0; X->sf = (r & sbit(sz)) != 0; X->pfb = r & 0xff; }

/* op: 0 add 1 or 2 adc 3 sbb 4 and 5 sub 6 xor 7 cmp; a, b already masked to sz */
static inline uint32_t alu(cst *X, int op, uint32_t a, uint32_t b, int sz) {
  uint32_t m = msk(sz), sb = sbit(sz), r, c;
  switch (op) {
    case 0: r = (a + b) & m; X->cf = r < a; X->of = (~(a ^ b) & (a ^ r) & sb) != 0; break;
    case 2: c = X->cf; r = (a + b + c) & m; X->cf = c ? r <= a : r < a; X->of = (~(a ^ b) & (a ^ r) & sb) != 0; break;
    case 3: c = X->cf; r = (a - b - c) & m; X->cf = c ? a <= b : a < b; X->of = ((a ^ b) & (a ^ r) & sb) != 0; break;
    case 5: case 7: r = (a - b) & m; X->cf = a < b; X->of = ((a ^ b) & (a ^ r) & sb) != 0; break;
    case 4: r = a & b; X->cf = 0; X->of = 0; break;
    case 1: r = a | b; X->cf = 0; X->of = 0; break;
    default: r = (a ^ b) & m; X->cf = 0; X->of = 0; break;
  }
  szp(X, r, sz);
  return r;
}

/* shift/rotate group: op 0 rol 1 ror 2 rcl 3 rcr 4 shl 5 shr 6 sal 7 sar. Returns 1 and *out when the operand changes. */
static inline int shift(cst *X, int op, uint32_t ta, uint32_t cnt, int sz, uint32_t *out) {
  uint32_t tc = cnt & 31u, bits = (uint32_t)sz * 8, m = msk(sz), sb = sbit(sz), tr = ta;
  if (!tc) return 0;
  switch (op) {
    case 4: case 6:
      tr = (uint32_t)((uint64_t)ta << tc) & m; X->cf = tc <= bits ? (uint32_t)(((uint64_t)ta >> (bits - tc)) & 1u) : 0;
      X->of = ((tr & sb) != 0) ^ X->cf; szp(X, tr, sz); break;
    case 5:
      tr = (uint32_t)((uint64_t)ta >> tc); X->cf = (ta >> (tc - 1)) & 1u; X->of = (ta & sb) != 0; szp(X, tr, sz); break;
    case 7: {
      int32_t s = sz == 1 ? (int8_t)ta : sz == 2 ? (int16_t)ta : (int32_t)ta;
      uint32_t k1 = tc > bits - 1 ? bits - 1 : tc, k2 = tc > bits ? bits : tc;
      tr = (uint32_t)(s >> k1) & m; X->cf = (uint32_t)(s >> (k2 - 1)) & 1u; X->of = 0; szp(X, tr, sz); break;
    }
    case 0: { uint32_t k = tc % bits; tr = k ? ((ta << k) | (ta >> (bits - k))) & m : ta; X->cf = tr & 1u; X->of = ((tr & sb) != 0) ^ X->cf; break; }
    case 1: { uint32_t k = tc % bits; tr = k ? ((ta >> k) | (ta << (bits - k))) & m : ta; X->cf = (tr & sb) != 0; X->of = ((tr ^ (tr << 1)) & sb) != 0; break; }
    case 2: {
      uint64_t v = ta; uint32_t k = tc % (bits + 1);
      for (uint32_t i = 0; i < k; i++) { uint32_t nc = (uint32_t)(v >> (bits - 1)) & 1u; v = ((v << 1) | X->cf) & m; X->cf = nc; }
      tr = (uint32_t)v; X->of = ((tr & sb) != 0) ^ X->cf; break;
    }
    default: {
      uint64_t v = ta; uint32_t k = tc % (bits + 1);
      for (uint32_t i = 0; i < k; i++) { uint32_t nc = (uint32_t)v & 1u; v = (v >> 1) | ((uint64_t)X->cf << (bits - 1)); X->cf = nc; }
      tr = (uint32_t)v; X->of = ((tr ^ (tr << 1)) & sb) != 0; break;
    }
  }
  *out = tr;
  return 1;
}

static inline uint32_t getflags(const cst *X) {
  return 0x202u | (X->cf & 1) | (lk_parity((uint8_t)X->pfb) ? 4u : 0u) | ((X->zf & 1) << 6) | ((X->sf & 1) << 7) | ((R.df & 1) << 10) | ((X->of & 1) << 11);
}
static inline void setflags(cst *X, uint32_t v, int all) {
  X->cf = v & 1; X->pfb = (v & 4) ? 0 : 1; X->zf = (v >> 6) & 1; X->sf = (v >> 7) & 1;
  if (all) { X->of = (v >> 11) & 1; R.df = (v >> 10) & 1; }
}
/* guest memory through run()'s local copy of MEM (stores through MEM would otherwise force reloads of every global) */
#define LM8(a) ((uint32_t)mem[(uint32_t)(a)])
static inline uint32_t lm16(const uint8_t *m, uint32_t a) { uint16_t v; memcpy(&v, m + a, 2); return v; }
static inline uint32_t lm32(const uint8_t *m, uint32_t a) { uint32_t v; memcpy(&v, m + a, 4); return v; }
static inline uint64_t lm64(const uint8_t *m, uint32_t a) { uint64_t v; memcpy(&v, m + a, 8); return v; }
static inline float lmf32(const uint8_t *m, uint32_t a) { float v; memcpy(&v, m + a, 4); return v; }
static inline double lmf64(const uint8_t *m, uint32_t a) { double v; memcpy(&v, m + a, 8); return v; }
static inline void lw16(uint8_t *m, uint32_t a, uint32_t v) { uint16_t x = (uint16_t)v; memcpy(m + a, &x, 2); }
static inline void lw32(uint8_t *m, uint32_t a, uint32_t v) { memcpy(m + a, &v, 4); }
static inline void lw64(uint8_t *m, uint32_t a, uint64_t v) { memcpy(m + a, &v, 8); }
static inline void lwf32(uint8_t *m, uint32_t a, float v) { memcpy(m + a, &v, 4); }
static inline void lwf64(uint8_t *m, uint32_t a, double v) { memcpy(m + a, &v, 8); }
#define LM16(a) lm16(mem, (uint32_t)(a))
#define LM32(a) lm32(mem, (uint32_t)(a))
#define LM64(a) lm64(mem, (uint32_t)(a))
#define LMF32(a) lmf32(mem, (uint32_t)(a))
#define LMF64(a) lmf64(mem, (uint32_t)(a))
/* decoded-instruction cache: one entry per byte address, allocated per 4 KB page when code there first runs.
 * g_codepg marks pages whose bytes are (or may be, for an instruction crossing into the next page) cached code:
 * a store there clears the entries it touches (self-modifying code). */
static uint8_t g_codepg[LK_MEM_SIZE >> 12];
static void code_inval(uint32_t a, uint32_t n);
#define CHK(a, n) do { uint32_t a_ = (uint32_t)(a); if (__builtin_expect(g_codepg[(a_ >> 12) & ((LK_MEM_SIZE >> 12) - 1)], 0)) code_inval(a_, (n)); } while (0)
#define LW8(a, v) do { uint32_t w_ = (uint32_t)(a); CHK(w_, 1); mem[w_] = (uint8_t)(v); } while (0)
#define LW16(a, v) do { uint32_t w_ = (uint32_t)(a); CHK(w_, 2); lw16(mem, w_, (v)); } while (0)
#define LW32(a, v) do { uint32_t w_ = (uint32_t)(a); CHK(w_, 4); lw32(mem, w_, (v)); } while (0)
#define LW64(a, v) do { uint32_t w_ = (uint32_t)(a); CHK(w_, 8); lw64(mem, w_, (v)); } while (0)
#define LWF32(a, v) do { uint32_t w_ = (uint32_t)(a); CHK(w_, 4); lwf32(mem, w_, (v)); } while (0)
#define LWF64(a, v) do { uint32_t w_ = (uint32_t)(a); CHK(w_, 8); lwf64(mem, w_, (v)); } while (0)
static inline uint32_t lrdm(const uint8_t *m, uint32_t a, int sz) { return sz == 4 ? lm32(m, a) : sz == 2 ? lm16(m, a) : m[a]; }
static inline void lwrm(uint8_t *m, uint32_t a, int sz, uint32_t v) {
  CHK(a, (uint32_t)sz);
  if (sz == 4) lw32(m, a, v); else if (sz == 2) lw16(m, a, v); else m[a] = (uint8_t)v;
}
static inline void push32(uint8_t *m, cst *X, uint32_t v) { X->r[4] -= 4; lw32(m, X->r[4], v); }
static inline void push16(uint8_t *m, cst *X, uint32_t v) { X->r[4] -= 2; lw16(m, X->r[4], v); }
static inline uint32_t pop32(const uint8_t *m, cst *X) { uint32_t v = lm32(m, X->r[4]); X->r[4] += 4; return v; }
static inline uint32_t pop16(const uint8_t *m, cst *X) { uint32_t v = lm16(m, X->r[4]); X->r[4] += 2; return v; }

/* ---------------------------------------------------------------------------------------------- x87 */
static inline double fint(const uint8_t *m, uint32_t a, int sz) {
  return sz == 2 ? (double)(int16_t)lm16(m, a) : sz == 4 ? (double)(int32_t)lm32(m, a) : (double)(int64_t)lm64(m, a);
}
/* arith op: 0 add 1 mul 2 com 3 comp 4 sub 5 subr 6 div 7 divr; st(0) op= v */
static inline void farith(int op, double v) {
  switch (op) {
    case 0: ST(0) = ST(0) + v; break;
    case 1: ST(0) = ST(0) * v; break;
    case 2: lk_fcom(ST(0), v); break;
    case 3: lk_fcom(ST(0), v); FPOP(); break;
    case 4: ST(0) = ST(0) - v; break;
    case 5: ST(0) = v - ST(0); break;
    case 6: ST(0) = ST(0) / v; break;
    default: ST(0) = v / ST(0); break;
  }
}
static inline void fist(uint8_t *m, uint32_t a, int sz, int pop) {
  double r = lk_fround(ST(0));
  CHK(a, (uint32_t)sz);
  if (sz == 2) lw16(m, a, (uint32_t)(int32_t)lk_fsat16(r));
  else if (sz == 4) lw32(m, a, (uint32_t)lk_fsat32(r));
  else lw64(m, a, (uint64_t)(int64_t)r);
  if (pop) FPOP();
}

/* ---------------------------------------------------------------------------------------------- the interpreter */
_Noreturn static void bad(uint32_t a, const char *what) {
  char buf[96];
  snprintf(buf, sizeof buf, "%s (bytes %02x %02x %02x %02x)", what, M8(a), M8(a + 1), M8(a + 2), M8(a + 3));
  lk_trap(a, buf);
}

static uint64_t g_trace_from, g_trace_to;
static const uint8_t k_prefix[256] = {[0x26] = 1, [0x2e] = 1, [0x36] = 1, [0x3e] = 1, [0x64] = 1, [0x65] = 1, [0x66] = 1, [0x67] = 1,
                                      [0xf0] = 1, [0xf2] = 1, [0xf3] = 1};
#ifdef LK_OPSTATS
static uint64_t g_ops[0x200][2];
static void ops_dump(void) {
  FILE *f = fopen("opstats.txt", "w");
  for (int i = 0; i < 0x200; i++) for (int k = 0; k < 2; k++) if (g_ops[i][k]) fprintf(f, "%03x %d %llu\n", i, k, (unsigned long long)g_ops[i][k]);
  fclose(f);
}
__attribute__((constructor)) static void ops_init(void) { atexit(ops_dump); }
#endif
#ifdef LK_PROFILE
static uint64_t g_prof[1u << 14];
static void prof_dump(void) {
  FILE *f = fopen(getenv("LK_PROFILE") ? getenv("LK_PROFILE") : "prof.txt", "w");
  if (!f) return;
  for (unsigned i = 0; i < (1u << 14); i++) if (g_prof[i]) fprintf(f, "%06x %llu\n", i << 6, (unsigned long long)g_prof[i]);
  fclose(f);
}
#endif
/* ---------------------------------------------------------------------------------------------- decoded cache */
typedef struct {
  const void *h;          /* handler (label address in run()) */
  uint32_t disp;          /* memory displacement, or the absolute branch target */
  uint32_t imm;           /* immediate */
  uint8_t len, reg, rm;   /* length; modrm reg / opcode register; modrm rm (register form) or destination */
  uint8_t base, index, scale, seg;   /* address = seg + r[base] + (r[index] << scale) + disp (8 = no register) */
  uint8_t aux;            /* sub-operation: ALU op, condition code, shift op */
  uint8_t hid;            /* handler index (statistics) */
} dop;
enum { H_GENERIC, H_SPECIAL, H_MOV_RM32, H_MOV_MR32, H_MOV_RR32, H_MOV_RM8, H_MOV_MR8, H_MOV_RI32, H_LEA, H_JCC, H_JMP, H_CALL,
       H_RET, H_PUSH, H_POP, H_ALU_RR32, H_ALU_RI32, H_ALU_RM32, H_ALU_MR32, H_ALU_MI32, H_TEST_RR32, H_SHIFT_RI32, H_MOV_RR8,
       H_MOVZX8, H_MOVZX16, H_INC32, H_DEC32, H_MOV_MI32, H_ALU_RR8, H_ALU_RM8, H_ALU_MR8, H_ALU_RI8, H_ALU_MI8,
       H_SHIFT_RCL32, H_INCDEC8, H_COUNT };
static dop *g_pages[LK_MEM_SIZE >> 12];
#ifdef LK_HSTATS
static uint64_t g_hcount[64], g_ndecode, g_ninval;
static void hstats_dump(void) {
  uint64_t t = 0; for (int i = 0; i < 64; i++) t += g_hcount[i];
  fprintf(stderr, "hstats decodes %llu invalidations %llu\n", (unsigned long long)g_ndecode, (unsigned long long)g_ninval);
  for (int i = 0; i < 64; i++) if (g_hcount[i]) fprintf(stderr, "hstats %2d %12llu %5.1f%%\n", i, (unsigned long long)g_hcount[i], 100.0 * g_hcount[i] / t);
}
__attribute__((constructor)) static void hstats_init(void) { atexit(hstats_dump); }
#define HCOUNT(d) (g_hcount[(d)->hid]++)
#else
#define HCOUNT(d) ((void)0)
#endif
#ifdef LK_PROFILE
static uint64_t g_pfrom, g_pto = ~0ull;
__attribute__((constructor)) static void prof_range(void) {
  if (getenv("LK_PROF_FROM")) g_pfrom = strtoull(getenv("LK_PROF_FROM"), NULL, 0);
  if (getenv("LK_PROF_TO")) g_pto = strtoull(getenv("LK_PROF_TO"), NULL, 0);
}
#define PROF(a) (ic >= g_pfrom && ic < g_pto ? g_prof[((a) >> 6) & ((1u << 14) - 1)]++ : 0)
#else
#define PROF(a) ((void)0)
#endif
static const void *const *g_labels;

void cpu32_flush(void) {
  for (unsigned i = 0; i < (LK_MEM_SIZE >> 12); i++) if (g_pages[i]) { free(g_pages[i]); g_pages[i] = NULL; }
  memset(g_codepg, 0, sizeof g_codepg);
}
static dop *page_get(uint32_t ip) {
  uint32_t p = (ip >> 12) & ((LK_MEM_SIZE >> 12) - 1);
  if (!g_pages[p]) {
    g_pages[p] = (dop *)calloc(4096, sizeof(dop));
    g_codepg[p] = 1;
    if (p + 1 < (LK_MEM_SIZE >> 12)) g_codepg[p + 1] = 1;
  }
  return g_pages[p];
}
static void code_inval(uint32_t a, uint32_t n) {
  uint32_t lo = a >= 15 ? a - 15 : 0;
  for (uint32_t x = lo; x < a + n; x++) {
    dop *pg = g_pages[(x >> 12) & ((LK_MEM_SIZE >> 12) - 1)];
    if (pg && pg[x & 4095].h) {
      pg[x & 4095].h = NULL;
#ifdef LK_HSTATS
      g_ninval++;
#endif
    }
  }
}
/* modrm (+sib, disp) at p (32-bit addressing); returns the number of bytes */
static int dec_modrm(const uint8_t *p, dop *d, int *isreg) {
  uint32_t b = p[0], mod = b >> 6, rm = b & 7;
  int n = 1;
  d->reg = (uint8_t)((b >> 3) & 7);
  d->base = 8; d->index = 8; d->scale = 0; d->disp = 0;
  if (mod == 3) { *isreg = 1; d->rm = (uint8_t)rm; return 1; }
  *isreg = 0;
  if (rm == 4) {
    uint32_t sib = p[n++], bs = sib & 7, ix = (sib >> 3) & 7;
    if (bs == 5 && mod == 0) { memcpy(&d->disp, p + n, 4); n += 4; } else d->base = (uint8_t)bs;
    if (ix != 4) { d->index = (uint8_t)ix; d->scale = (uint8_t)(sib >> 6); }
  } else if (rm == 5 && mod == 0) { memcpy(&d->disp, p + n, 4); n += 4; }
  else d->base = (uint8_t)rm;
  if (mod == 1) { d->disp += (uint32_t)(int32_t)(int8_t)p[n]; n++; }
  else if (mod == 2) { uint32_t v; memcpy(&v, p + n, 4); d->disp += v; n += 4; }
  return n;
}
/* decode the instruction at ip into d: a fast form, or H_GENERIC (executed by the general code) */
static void decode(uint32_t ip, dop *d) {
  const uint8_t *p = MEM + ip;
  int h = H_GENERIC, isreg = 0, n;
  memset(d, 0, sizeof *d);
  d->base = d->index = 8;
  if (sp_find(ip)) { d->h = g_labels[H_SPECIAL]; return; }
  int seg = 0, k = 0;
  /* segment prefix only (others go to the general code) */
  if (p[0] == 0x26) { seg = 1; k = 1; } else if (p[0] == 0x64) { seg = 5; k = 1; } else if (p[0] == 0x65) { seg = 6; k = 1; }
  else if (p[0] == 0x2e || p[0] == 0x36 || p[0] == 0x3e) { k = 1; }
  const uint8_t *q = p + k;
  uint32_t op = q[0];
  d->seg = (uint8_t)seg;
  switch (op) {
    case 0x8b: case 0x89: case 0x8a: case 0x88:
      n = dec_modrm(q + 1, d, &isreg);
      /* register forms: H_MOV_RR* copies r[reg] into r[rm], so the "reg is destination" forms (8a, 8b) swap */
      if (isreg && (op & 2)) { uint8_t t = d->reg; d->reg = d->rm; d->rm = t; }
      if (op == 0x8b) h = isreg ? H_MOV_RR32 : H_MOV_RM32;
      else if (op == 0x89) h = isreg ? H_MOV_RR32 : H_MOV_MR32;
      else if (op == 0x8a) h = isreg ? H_MOV_RR8 : H_MOV_RM8;
      else h = isreg ? H_MOV_RR8 : H_MOV_MR8;
      d->len = (uint8_t)(k + 1 + n);
      break;
    case 0x8d:
      if (seg) break;
      n = dec_modrm(q + 1, d, &isreg);
      if (isreg) break;
      h = H_LEA; d->len = (uint8_t)(k + 1 + n);
      break;
    case 0xc7:
      n = dec_modrm(q + 1, d, &isreg);
      if (isreg || d->reg != 0) break;
      memcpy(&d->imm, q + 1 + n, 4);
      h = H_MOV_MI32; d->len = (uint8_t)(k + 1 + n + 4);
      break;
    case 0xb8: case 0xb9: case 0xba: case 0xbb: case 0xbc: case 0xbd: case 0xbe: case 0xbf:
      d->reg = (uint8_t)(op & 7); memcpy(&d->imm, q + 1, 4); h = H_MOV_RI32; d->len = (uint8_t)(k + 5);
      break;
    case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7a: case 0x7b: case 0x7c: case 0x7d: case 0x7e: case 0x7f:
      d->aux = (uint8_t)(op & 15); d->len = (uint8_t)(k + 2); d->disp = ip + d->len + (uint32_t)(int32_t)(int8_t)q[1]; h = H_JCC;
      break;
    case 0xeb: d->len = (uint8_t)(k + 2); d->disp = ip + d->len + (uint32_t)(int32_t)(int8_t)q[1]; h = H_JMP; break;
    case 0xe9: { int32_t r; memcpy(&r, q + 1, 4); d->len = (uint8_t)(k + 5); d->disp = ip + d->len + (uint32_t)r; h = H_JMP; break; }
    case 0xe8: { int32_t r; memcpy(&r, q + 1, 4); d->len = (uint8_t)(k + 5); d->disp = ip + d->len + (uint32_t)r; h = H_CALL; break; }
    case 0xc3: d->len = (uint8_t)(k + 1); h = H_RET; break;
    case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
      d->reg = (uint8_t)(op & 7); d->len = (uint8_t)(k + 1); h = H_PUSH; break;
    case 0x58: case 0x59: case 0x5a: case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f:
      d->reg = (uint8_t)(op & 7); d->len = (uint8_t)(k + 1); h = H_POP; break;
    case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
      d->reg = (uint8_t)(op & 7); d->len = (uint8_t)(k + 1); h = H_INC32; break;
    case 0x48: case 0x49: case 0x4a: case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f:
      d->reg = (uint8_t)(op & 7); d->len = (uint8_t)(k + 1); h = H_DEC32; break;
    case 0x85:
      n = dec_modrm(q + 1, d, &isreg);
      if (!isreg) break;
      h = H_TEST_RR32; d->len = (uint8_t)(k + 1 + n);
      break;
    case 0x81: case 0x83:
      n = dec_modrm(q + 1, d, &isreg);
      d->aux = d->reg;
      if (op == 0x83) { d->imm = (uint32_t)(int32_t)(int8_t)q[1 + n]; d->len = (uint8_t)(k + 1 + n + 1); }
      else { memcpy(&d->imm, q + 1 + n, 4); d->len = (uint8_t)(k + 1 + n + 4); }
      h = isreg ? H_ALU_RI32 : H_ALU_MI32;
      break;
    case 0xc1: case 0xd1: case 0xd3:
      n = dec_modrm(q + 1, d, &isreg);
      if (!isreg) break;
      d->aux = d->reg;
      if (op == 0xc1) { d->imm = q[1 + n]; d->len = (uint8_t)(k + 1 + n + 1); h = H_SHIFT_RI32; }
      else { d->imm = 1; d->len = (uint8_t)(k + 1 + n); h = op == 0xd1 ? H_SHIFT_RI32 : H_SHIFT_RCL32; }
      break;
    case 0xfe:
      n = dec_modrm(q + 1, d, &isreg);
      if (!isreg || d->reg > 1) break;
      d->aux = d->reg; d->len = (uint8_t)(k + 1 + n); h = H_INCDEC8;
      break;
    case 0x80:
      n = dec_modrm(q + 1, d, &isreg);
      d->aux = d->reg; d->imm = q[1 + n]; d->len = (uint8_t)(k + 1 + n + 1);
      h = isreg ? H_ALU_RI8 : H_ALU_MI8;
      break;
    case 0x0f:
      if (q[1] == 0xb6 || q[1] == 0xb7) {
        n = dec_modrm(q + 2, d, &isreg);
        h = q[1] == 0xb6 ? H_MOVZX8 : H_MOVZX16; d->aux = (uint8_t)isreg; d->len = (uint8_t)(k + 2 + n);
      } else if (q[1] >= 0x80 && q[1] <= 0x8f) {
        int32_t r; memcpy(&r, q + 2, 4);
        d->aux = (uint8_t)(q[1] & 15); d->len = (uint8_t)(k + 6); d->disp = ip + d->len + (uint32_t)r; h = H_JCC;
      }
      break;
    default:
      if (op < 0x40 && (op & 7) < 4 && (op & 1)) {   /* 32-bit ALU r/m forms: 01 03 09 0b ... 39 3b */
        n = dec_modrm(q + 1, d, &isreg);
        d->aux = (uint8_t)(op >> 3);
        d->len = (uint8_t)(k + 1 + n);
        if (isreg) {
          /* destination in rm, source in reg (form 1); form 3: destination reg */
          if (op & 2) { uint8_t t = d->reg; d->reg = d->rm; d->rm = t; }
          h = H_ALU_RR32;   /* rm = destination, reg = source */
        } else h = (op & 2) ? H_ALU_RM32 : H_ALU_MR32;
      } else if (op < 0x40 && (op & 7) < 4) {   /* 8-bit ALU r/m forms: 00 02 08 0a ... 38 3a */
        n = dec_modrm(q + 1, d, &isreg);
        d->aux = (uint8_t)(op >> 3);
        d->len = (uint8_t)(k + 1 + n);
        if (isreg) { if (op & 2) { uint8_t t = d->reg; d->reg = d->rm; d->rm = t; } h = H_ALU_RR8; }
        else h = (op & 2) ? H_ALU_RM8 : H_ALU_MR8;
      }
      break;
  }
  if (h == H_GENERIC) { memset(d, 0, sizeof *d); }
  d->h = g_labels[h]; d->hid = (uint8_t)h;
#ifdef LK_HSTATS
  g_ndecode++;
#endif
}

static void run(uint32_t ip) {
  if (!g_trace_from && getenv("LK_ITRACE")) {
    g_trace_from = strtoull(getenv("LK_ITRACE"), NULL, 0);
    g_trace_to = g_trace_from + (getenv("LK_ITRACE_N") ? strtoull(getenv("LK_ITRACE_N"), NULL, 0) : 2000);
  }
  cst S, *X = &S;
  cst_load(X);
  uint8_t *const mem = MEM;
  const uint8_t *const spbits = g_spbits;
  const uint32_t spmax = g_spmax;
  uint64_t ic = cpu32_icount;
  const uint64_t tr_from = g_trace_from ? g_trace_from : ~0ull;
#define XR(n) (X->r[n])
#define BAD(msg) do { cst_save(X); cpu32_icount = ic; bad(start, msg); } while (0)
#define CTRACE(t) do { if (++lk_ct_n >= lk_ct_from && lk_ct_n < lk_ct_to) { cst_save(X); cpu32_icount = ic; lk_ctrace_log(t); } } while (0)
#ifdef LK_PROFILE
  static int pinit; if (!pinit) { pinit = 1; atexit(prof_dump); }
#endif
  static const void *const labels[H_COUNT] = {
    [H_GENERIC] = &&L_GENERIC, [H_SPECIAL] = &&L_SPECIAL, [H_MOV_RM32] = &&L_MOV_RM32, [H_MOV_MR32] = &&L_MOV_MR32,
    [H_MOV_RR32] = &&L_MOV_RR32, [H_MOV_RM8] = &&L_MOV_RM8, [H_MOV_MR8] = &&L_MOV_MR8, [H_MOV_RI32] = &&L_MOV_RI32,
    [H_LEA] = &&L_LEA, [H_JCC] = &&L_JCC, [H_JMP] = &&L_JMP, [H_CALL] = &&L_CALL, [H_RET] = &&L_RET, [H_PUSH] = &&L_PUSH,
    [H_POP] = &&L_POP, [H_ALU_RR32] = &&L_ALU_RR32, [H_ALU_RI32] = &&L_ALU_RI32, [H_ALU_RM32] = &&L_ALU_RM32,
    [H_ALU_MR32] = &&L_ALU_MR32, [H_ALU_MI32] = &&L_ALU_MI32, [H_TEST_RR32] = &&L_TEST_RR32, [H_SHIFT_RI32] = &&L_SHIFT_RI32,
    [H_MOV_RR8] = &&L_MOV_RR8, [H_MOVZX8] = &&L_MOVZX8, [H_MOVZX16] = &&L_MOVZX16, [H_INC32] = &&L_INC32, [H_DEC32] = &&L_DEC32,
    [H_MOV_MI32] = &&L_MOV_MI32, [H_ALU_RR8] = &&L_ALU_RR8, [H_ALU_RM8] = &&L_ALU_RM8, [H_ALU_MR8] = &&L_ALU_MR8,
    [H_ALU_RI8] = &&L_ALU_RI8, [H_ALU_MI8] = &&L_ALU_MI8, [H_SHIFT_RCL32] = &&L_SHIFT_RCL32, [H_INCDEC8] = &&L_INCDEC8};
  g_labels = labels;
  (void)spbits; (void)spmax;
  dop *d;
  uint32_t start = ip;
#define SEGB(d) ((d)->seg ? SBASE((d)->seg - 1) : 0u)
#define EA(d) (SEGB(d) + X->r[(d)->base] + (X->r[(d)->index] << (d)->scale) + (d)->disp)
#define DISPATCH() do { \
    ic++; \
    if (__builtin_expect(ic >= tr_from, 0)) goto L_TRACE; \
    dop *pg_ = g_pages[(ip >> 12) & ((LK_MEM_SIZE >> 12) - 1)]; \
    if (__builtin_expect(!pg_, 0)) pg_ = page_get(ip); \
    d = &pg_[ip & 4095]; \
    if (__builtin_expect(!d->h, 0)) decode(ip, d); \
    HCOUNT(d); PROF(ip); \
    goto *d->h; } while (0)
/* straight-line successor: same page -> its decoded entry is d + len (one entry per byte address) */
#define NEXT() GO(ip + d->len)
/* continue at t: within the same 4 KB page the decoded entry is reached by pointer arithmetic */
#define GO(t) do { \
    uint32_t n_ = (t); \
    if (__builtin_expect(((n_ ^ ip) >> 12) != 0, 0)) { ip = n_; DISPATCH(); } \
    d += (int32_t)(n_ - ip); ip = n_; ic++; \
    if (__builtin_expect(ic >= tr_from, 0)) goto L_TRACE; \
    if (__builtin_expect(!d->h, 0)) decode(ip, d); \
    HCOUNT(d); PROF(ip); \
    goto *d->h; } while (0)

  DISPATCH();

L_TRACE:
  {
    dop *pg_ = g_pages[(ip >> 12) & ((LK_MEM_SIZE >> 12) - 1)];
    if (!pg_) pg_ = page_get(ip);
    d = &pg_[ip & 4095];
    if (!d->h) decode(ip, d);
    if (d->h == labels[H_SPECIAL]) goto L_SPECIAL;
  }
  if (ic < g_trace_to)
    lk_log("i %llu %06x: %02x %02x %02x %02x  eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x c%u z%u s%u o%u",
           (unsigned long long)ic, ip, LM8(ip), LM8(ip + 1), LM8(ip + 2), LM8(ip + 3), X->r[0], X->r[1], X->r[2], X->r[3], X->r[4], X->r[5],
           X->r[6], X->r[7], X->cf, X->zf, X->sf, X->of);
  {
    dop *pg_ = g_pages[(ip >> 12) & ((LK_MEM_SIZE >> 12) - 1)];
    if (!pg_) pg_ = page_get(ip);
    d = &pg_[ip & 4095];
    if (!d->h) decode(ip, d);
    goto *d->h;
  }

L_SPECIAL: {
    ic--;   /* host code is not a guest instruction */
    const special *s_ = sp_find(ip);
    cst_save(X); cpu32_icount = ic; ip = sp_run(s_); cst_load(X); ic = cpu32_icount;
    if (ip == CB_RET) { cst_save(X); cpu32_icount = ic; R.ret = ip; return; }
    DISPATCH();
  }
L_MOV_RM32: X->r[d->reg] = LM32(EA(d)); NEXT();
L_MOV_MR32: LW32(EA(d), X->r[d->reg]); NEXT();
L_MOV_RR32: X->r[d->rm] = X->r[d->reg]; NEXT();
L_MOV_RM8: setr(X, d->reg, 1, LM8(EA(d))); NEXT();
L_MOV_MR8: LW8(EA(d), getr(X, d->reg, 1)); NEXT();
L_MOV_RR8: setr(X, d->rm, 1, getr(X, d->reg, 1)); NEXT();
L_MOV_RI32: X->r[d->reg] = d->imm; NEXT();
L_MOV_MI32: LW32(EA(d), d->imm); NEXT();
L_LEA: X->r[d->reg] = X->r[d->base] + (X->r[d->index] << d->scale) + d->disp; NEXT();
L_JCC: if (cond(X, d->aux)) GO(d->disp); NEXT();
L_JMP: GO(d->disp);
L_CALL: { uint32_t r_ = ip + d->len; push32(mem, X, r_); CTRACE(d->disp); ip = d->disp; DISPATCH(); }
L_RET: ip = pop32(mem, X); if (ip == CB_RET) { cst_save(X); cpu32_icount = ic; R.ret = ip; return; } DISPATCH();
L_PUSH: { uint32_t v_ = X->r[d->reg]; push32(mem, X, v_); NEXT(); }
L_POP: { uint32_t v_ = pop32(mem, X); X->r[d->reg] = v_; NEXT(); }
L_INC32: { uint32_t a_ = X->r[d->reg], r_ = a_ + 1; X->of = r_ == 0x80000000u; szp(X, r_, 4); X->r[d->reg] = r_; NEXT(); }
L_DEC32: { uint32_t a_ = X->r[d->reg], r_ = a_ - 1; X->of = a_ == 0x80000000u; szp(X, r_, 4); X->r[d->reg] = r_; NEXT(); }
L_ALU_RR32: {
    if (d->aux == 6 && d->rm == d->reg) { X->r[d->rm] = 0; X->cf = X->of = 0; X->zf = 1; X->sf = 0; X->pfb = 0; NEXT(); }
    uint32_t r_ = alu(X, d->aux, X->r[d->rm], X->r[d->reg], 4);
    if (d->aux != 7) X->r[d->rm] = r_;
    NEXT();
  }
L_ALU_RI32: { uint32_t r_ = alu(X, d->aux, X->r[d->rm], d->imm, 4); if (d->aux != 7) X->r[d->rm] = r_; NEXT(); }
L_ALU_RM32: { uint32_t r_ = alu(X, d->aux, X->r[d->reg], LM32(EA(d)), 4); if (d->aux != 7) X->r[d->reg] = r_; NEXT(); }
L_ALU_MR32: { uint32_t a_ = EA(d), r_ = alu(X, d->aux, LM32(a_), X->r[d->reg], 4); if (d->aux != 7) LW32(a_, r_); NEXT(); }
L_ALU_MI32: { uint32_t a_ = EA(d), r_ = alu(X, d->aux, LM32(a_), d->imm, 4); if (d->aux != 7) LW32(a_, r_); NEXT(); }
L_TEST_RR32: alu(X, 4, X->r[d->rm], X->r[d->reg], 4); NEXT();
L_SHIFT_RI32: { uint32_t r_; if (shift(X, d->aux, X->r[d->rm], d->imm, 4, &r_)) X->r[d->rm] = r_; NEXT(); }
L_SHIFT_RCL32: { uint32_t r_; if (shift(X, d->aux, X->r[d->rm], X->r[1] & 0xff, 4, &r_)) X->r[d->rm] = r_; NEXT(); }
L_ALU_RR8: { uint32_t r_ = alu(X, d->aux, getr(X, d->rm, 1), getr(X, d->reg, 1), 1); if (d->aux != 7) setr(X, d->rm, 1, r_); NEXT(); }
L_ALU_RM8: { uint32_t r_ = alu(X, d->aux, getr(X, d->reg, 1), LM8(EA(d)), 1); if (d->aux != 7) setr(X, d->reg, 1, r_); NEXT(); }
L_ALU_MR8: { uint32_t a_ = EA(d), r_ = alu(X, d->aux, LM8(a_), getr(X, d->reg, 1), 1); if (d->aux != 7) LW8(a_, r_); NEXT(); }
L_ALU_RI8: { uint32_t r_ = alu(X, d->aux, getr(X, d->rm, 1), d->imm, 1); if (d->aux != 7) setr(X, d->rm, 1, r_); NEXT(); }
L_ALU_MI8: { uint32_t a_ = EA(d), r_ = alu(X, d->aux, LM8(a_), d->imm, 1); if (d->aux != 7) LW8(a_, r_); NEXT(); }
L_INCDEC8: {
    uint32_t a_ = getr(X, d->rm, 1), r_;
    if (d->aux == 0) { r_ = (a_ + 1) & 0xff; X->of = r_ == 0x80; } else { r_ = (a_ - 1) & 0xff; X->of = a_ == 0x80; }
    szp(X, r_, 1); setr(X, d->rm, 1, r_); NEXT();
  }
L_MOVZX8: X->r[d->reg] = d->aux ? getr(X, d->rm, 1) : LM8(EA(d)); NEXT();
L_MOVZX16: X->r[d->reg] = d->aux ? (X->r[d->rm] & 0xffff) : LM16(EA(d)); NEXT();

L_GENERIC:
  do {
    start = ip;
    uint32_t sbase = 0, srcbase = 0;   /* srcbase: string source override (es/fs/gs only) */
    int sz = 4, rep = 0, repne = 0;
    uint32_t op = LM8(ip++);
#ifdef LK_OPSTATS
    { uint32_t o2 = op == 0x0f ? 0x100 | LM8(ip) : op; uint32_t mr = LM8(ip + (op == 0x0f)); g_ops[o2][(mr >> 6) == 3]++; }
#endif
    while (__builtin_expect(k_prefix[op], 0)) {
      switch (op) {
        case 0x66: sz = 2; break;
        case 0x67: BAD( "16-bit addressing");
        case 0xf0: break;
        case 0xf2: rep = 1; repne = 1; break;
        case 0xf3: rep = 1; repne = 0; break;
        case 0x26: sbase = srcbase = R.esb; break;
        case 0x64: sbase = srcbase = R.fsb; break;
        case 0x65: sbase = srcbase = R.gsb; break;
        case 0x2e: case 0x36: case 0x3e: sbase = srcbase = 0; break;
      }
      op = LM8(ip++);
    }

    /* modrm decoding (32-bit addressing) */
    uint32_t mreg = 0, mrm = 0, misreg = 0, ma = 0;
#define MODRM() do { \
      uint32_t b_ = LM8(ip++), mod_ = b_ >> 6; mreg = (b_ >> 3) & 7; mrm = b_ & 7; misreg = mod_ == 3; \
      if (!misreg) { \
        uint32_t off_ = 0; \
        if (mrm == 4) { \
          uint32_t sib_ = LM8(ip++), bs_ = sib_ & 7, ix_ = (sib_ >> 3) & 7; \
          if (bs_ == 5 && mod_ == 0) { off_ = LM32(ip); ip += 4; } else off_ = XR(bs_); \
          if (ix_ != 4) off_ += XR(ix_) << (sib_ >> 6); \
        } else if (mrm == 5 && mod_ == 0) { off_ = LM32(ip); ip += 4; } \
        else off_ = XR(mrm); \
        if (mod_ == 1) { off_ += (uint32_t)(int32_t)(int8_t)LM8(ip); ip++; } \
        else if (mod_ == 2) { off_ += LM32(ip); ip += 4; } \
        ma = sbase + off_; \
      } } while (0)
#define RM_GET(s) (misreg ? getr(X, (int)mrm, (s)) : lrdm(mem, ma, (s)))
#define RM_SET(s, v) do { if (misreg) setr(X, (int)mrm, (s), (v)); else lwrm(mem, ma, (s), (v)); } while (0)
#define IMM(s) ((s) == 1 ? LM8(ip) : (s) == 2 ? LM16(ip) : LM32(ip))
#define GOTO(t) do { ip = (t); } while (0)

    if (op < 0x40 && (op & 7) < 6) {   /* ALU group 00..3f */
      int aop = (int)(op >> 3), form = (int)(op & 7);
      int s = (form & 1) ? sz : 1;
      if (form < 4) {
        MODRM();
        uint32_t a, b, r;
        if (form < 2) { a = RM_GET(s); b = getr(X, (int)mreg, s); }
        else { a = getr(X, (int)mreg, s); b = RM_GET(s); }
        if (aop == 6 && form >= 2 && misreg && mreg == mrm) { setr(X, (int)mreg, s, 0); X->cf = X->of = 0; X->zf = 1; X->sf = 0; X->pfb = 0; continue; }
        if (aop == 6 && form < 2 && misreg && mreg == mrm) { setr(X, (int)mrm, s, 0); X->cf = X->of = 0; X->zf = 1; X->sf = 0; X->pfb = 0; continue; }
        r = alu(X, aop, a, b, s);
        if (aop != 7) { if (form < 2) RM_SET(s, r); else setr(X, (int)mreg, s, r); }
      } else {
        uint32_t b = IMM(s); ip += (uint32_t)s;
        uint32_t r = alu(X, aop, getr(X, 0, s), b, s);
        if (aop != 7) setr(X, 0, s, r);
      }
      continue;
    }

    switch (op) {
      /* ---- segment push/pop */
      case 0x06: push32(mem, X, R.es); break;
      case 0x07: { uint32_t v = pop32(mem, X); lk_setseg(&R.es, &R.esb, (uint16_t)v); break; }
      case 0x0e: push32(mem, X, R.cs); break;
      case 0x16: push32(mem, X, R.ss); break;
      case 0x17: { uint32_t v = pop32(mem, X); lk_setseg(&R.ss, &R.ssb, (uint16_t)v); break; }
      case 0x1e: push32(mem, X, R.ds); break;
      case 0x1f: { uint32_t v = pop32(mem, X); lk_setseg(&R.ds, &R.dsb, (uint16_t)v); break; }

      case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47: {
        uint32_t a = getr(X, (int)(op & 7), sz), r = (a + 1) & msk(sz);
        X->of = r == sbit(sz); szp(X, r, sz); setr(X, (int)(op & 7), sz, r); break;
      }
      case 0x48: case 0x49: case 0x4a: case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f: {
        uint32_t a = getr(X, (int)(op & 7), sz), r = (a - 1) & msk(sz);
        X->of = a == sbit(sz); szp(X, r, sz); setr(X, (int)(op & 7), sz, r); break;
      }
      case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
        if (sz == 2) push16(mem, X, XR(op & 7) & 0xffff); else { uint32_t v = XR(op & 7); push32(mem, X, v); }
        break;
      case 0x58: case 0x59: case 0x5a: case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f:
        if (sz == 2) { uint32_t v = pop16(mem, X); setr(X, (int)(op & 7), 2, v); } else { uint32_t v = pop32(mem, X); XR(op & 7) = v; }
        break;
      case 0x60: { uint32_t s_ = X->r[4]; push32(mem, X, X->r[0]); push32(mem, X, X->r[1]); push32(mem, X, X->r[2]); push32(mem, X, X->r[3]); push32(mem, X, s_); push32(mem, X, X->r[5]); push32(mem, X, X->r[6]); push32(mem, X, X->r[7]); break; }
      case 0x61: X->r[7] = pop32(mem, X); X->r[6] = pop32(mem, X); X->r[5] = pop32(mem, X); X->r[4] += 4; X->r[3] = pop32(mem, X); X->r[2] = pop32(mem, X); X->r[1] = pop32(mem, X); X->r[0] = pop32(mem, X); break;
      case 0x68: { uint32_t v = IMM(sz); ip += (uint32_t)sz; if (sz == 2) push16(mem, X, v); else push32(mem, X, v); break; }
      case 0x6a: { uint32_t v = (uint32_t)(int32_t)(int8_t)LM8(ip); ip++; if (sz == 2) push16(mem, X, v & 0xffff); else push32(mem, X, v); break; }
      case 0x69: case 0x6b: {
        MODRM();
        uint32_t a = RM_GET(sz), b;
        if (op == 0x69) { b = IMM(sz); ip += (uint32_t)sz; } else { b = (uint32_t)(int32_t)(int8_t)LM8(ip); ip++; }
        if (sz == 4) { int64_t r = (int64_t)(int32_t)a * (int64_t)(int32_t)b; X->cf = X->of = r != (int64_t)(int32_t)r; setr(X, (int)mreg, 4, (uint32_t)r); }
        else { int32_t r = (int32_t)(int16_t)a * (int32_t)(int16_t)b; X->cf = X->of = r != (int16_t)r; setr(X, (int)mreg, 2, (uint32_t)r); }
        break;
      }
      case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
      case 0x78: case 0x79: case 0x7a: case 0x7b: case 0x7c: case 0x7d: case 0x7e: case 0x7f: {
        int32_t d = (int8_t)LM8(ip); ip++;
        if (cond(X, (int)(op & 15))) ip += (uint32_t)d;
        break;
      }
      case 0x80: case 0x81: case 0x83: {
        int s = op == 0x80 ? 1 : sz;
        MODRM();
        uint32_t b;
        if (op == 0x81) { b = IMM(s); ip += (uint32_t)s; }
        else { b = (uint32_t)(int32_t)(int8_t)LM8(ip) & msk(s); ip++; }
        uint32_t r = alu(X, (int)mreg, RM_GET(s), b, s);
        if (mreg != 7) RM_SET(s, r);
        break;
      }
      case 0x84: case 0x85: { int s = op == 0x84 ? 1 : sz; MODRM(); alu(X, 4, RM_GET(s), getr(X, (int)mreg, s), s); break; }
      case 0x86: case 0x87: {
        int s = op == 0x86 ? 1 : sz; MODRM();
        uint32_t t = RM_GET(s); RM_SET(s, getr(X, (int)mreg, s)); setr(X, (int)mreg, s, t); break;
      }
      case 0x88: case 0x89: { int s = op == 0x88 ? 1 : sz; MODRM(); RM_SET(s, getr(X, (int)mreg, s)); break; }
      case 0x8a: case 0x8b: { int s = op == 0x8a ? 1 : sz; MODRM(); setr(X, (int)mreg, s, RM_GET(s)); break; }
      case 0x8c: { MODRM(); uint32_t v = SREG(mreg); if (misreg) setr(X, (int)mrm, sz, v); else LW16(ma, v); break; }
      case 0x8d: {
        uint32_t keep = sbase; sbase = 0; MODRM(); sbase = keep;
        if (misreg) BAD( "lea reg");
        setr(X, (int)mreg, sz, ma); break;
      }
      case 0x8e: { MODRM(); uint32_t v = RM_GET(2); if (mreg > 5) BAD( "mov sreg"); lk_setseg(&SREG(mreg), &SBASE(mreg), (uint16_t)v); break; }
      case 0x8f: {
        /* pop r/m: esp is incremented before the address is computed */
        uint32_t v = sz == 2 ? pop16(mem, X) : pop32(mem, X);
        MODRM(); RM_SET(sz, v); break;
      }
      case 0x90: break;
      case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: {
        uint32_t t = getr(X, 0, sz); setr(X, 0, sz, getr(X, (int)(op & 7), sz)); setr(X, (int)(op & 7), sz, t); break;
      }
      case 0x98:
        if (sz == 2) X->r[0] = (X->r[0] & 0xffff0000u) | ((uint32_t)(int16_t)(int8_t)X->r[0] & 0xffffu);
        else X->r[0] = (uint32_t)(int32_t)(int16_t)X->r[0];
        break;
      case 0x99:
        if (sz == 2) X->r[2] = (X->r[2] & 0xffff0000u) | ((X->r[0] & 0x8000u) ? 0xffffu : 0u);
        else X->r[2] = (X->r[0] & 0x80000000u) ? 0xffffffffu : 0u;
        break;
      case 0x9a: ip += 6; { cst_save(X); cpu32_icount = ic; lk_farcall(start, ip); cst_load(X); ic = cpu32_icount; } break;
      case 0x9b: break;
      case 0x9c: if (sz == 2) push16(mem, X, getflags(X)); else push32(mem, X, getflags(X)); break;
      case 0x9d: { uint32_t v = sz == 2 ? pop16(mem, X) : pop32(mem, X); setflags(X, v, 1); break; }
      case 0x9e: setflags(X, (X->r[0] >> 8) & 0xff, 0); break;
      case 0x9f: X->r[0] = (X->r[0] & 0xffff00ffu) | ((getflags(X) & 0xffu) << 8); break;
      case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
        int s = (op & 1) ? sz : 1; uint32_t a = sbase + LM32(ip); ip += 4;
        if (op < 0xa2) setr(X, 0, s, lrdm(mem, a, s)); else lwrm(mem, a, s, getr(X, 0, s));
        break;
      }
      case 0xa8: case 0xa9: { int s = op == 0xa8 ? 1 : sz; uint32_t b = IMM(s); ip += (uint32_t)s; alu(X, 4, getr(X, 0, s), b, s); break; }
      /* ---- string instructions */
      case 0xa4: case 0xa5: case 0xaa: case 0xab: case 0xac: case 0xad: {
        int s = (op & 1) ? sz : 1;
        int32_t st = R.df ? -s : s;
        if (rep) {
          if (op == 0xa4) { { cst_save(X); cpu32_icount = ic; lk_rep_movsb(srcbase); cst_load(X); ic = cpu32_icount; } break; }
          if (op == 0xa5 && s == 4) { { cst_save(X); cpu32_icount = ic; lk_rep_movsd(srcbase); cst_load(X); ic = cpu32_icount; } break; }
          if (op == 0xaa) { { cst_save(X); cpu32_icount = ic; lk_rep_stosb(); cst_load(X); ic = cpu32_icount; } break; }
          if (op == 0xab && s == 4) { { cst_save(X); cpu32_icount = ic; lk_rep_stosd(); cst_load(X); ic = cpu32_icount; } break; }
        }
        do {
          if (rep && !X->r[1]) break;
          if (op <= 0xa5) { lwrm(mem, R.esb + X->r[7], s, lrdm(mem, srcbase + X->r[6], s)); X->r[6] += (uint32_t)st; X->r[7] += (uint32_t)st; }
          else if (op <= 0xab) { lwrm(mem, R.esb + X->r[7], s, X->r[0]); X->r[7] += (uint32_t)st; }
          else { uint32_t v = lrdm(mem, srcbase + X->r[6], s); X->r[0] = s == 4 ? v : (X->r[0] & ~msk(s)) | v; X->r[6] += (uint32_t)st; }
          if (rep) X->r[1]--;
        } while (rep);
        break;
      }
      case 0xa6: case 0xa7: case 0xae: case 0xaf: {
        int s = (op & 1) ? sz : 1;
        int32_t st = R.df ? -s : s;
        do {
          if (rep && !X->r[1]) break;
          uint32_t a, b;
          if (op <= 0xa7) { a = lrdm(mem, srcbase + X->r[6], s); b = lrdm(mem, R.esb + X->r[7], s); X->r[6] += (uint32_t)st; X->r[7] += (uint32_t)st; }
          else { a = X->r[0] & msk(s); b = lrdm(mem, R.esb + X->r[7], s); X->r[7] += (uint32_t)st; }
          alu(X, 5, a, b, s);
          if (rep) { X->r[1]--; if (repne ? X->zf : !X->zf) break; }
        } while (rep);
        break;
      }
      case 0xb0: case 0xb1: case 0xb2: case 0xb3: case 0xb4: case 0xb5: case 0xb6: case 0xb7:
        setr(X, (int)(op & 7), 1, LM8(ip)); ip++; break;
      case 0xb8: case 0xb9: case 0xba: case 0xbb: case 0xbc: case 0xbd: case 0xbe: case 0xbf:
        setr(X, (int)(op & 7), sz, IMM(sz)); ip += (uint32_t)sz; break;
      case 0xc0: case 0xc1: case 0xd0: case 0xd1: case 0xd2: case 0xd3: {
        int s = (op & 1) ? sz : 1;
        MODRM();
        uint32_t cnt;
        if (op <= 0xc1) { cnt = LM8(ip); ip++; } else if (op <= 0xd1) cnt = 1; else cnt = X->r[1] & 0xff;
        uint32_t r;
        if (shift(X, (int)mreg, RM_GET(s), cnt, s, &r)) RM_SET(s, r);
        break;
      }
      case 0xc2: case 0xc3: {
        uint32_t n = op == 0xc2 ? LM16(ip) : 0;
        ip = pop32(mem, X); X->r[4] += n;
        if (ip == CB_RET) { cst_save(X); cpu32_icount = ic; R.ret = ip; return; }
        break;
      }
      case 0xc4: {
        MODRM(); if (misreg) BAD( "les reg");
        setr(X, (int)mreg, 4, LM32(ma)); lk_setseg(&R.es, &R.esb, (uint16_t)LM16(ma + 4)); break;
      }
      case 0xc6: case 0xc7: { int s = op == 0xc6 ? 1 : sz; MODRM(); uint32_t v = IMM(s); ip += (uint32_t)s; RM_SET(s, v); break; }
      case 0xc8: {
        uint32_t n = LM16(ip), lvl = LM8(ip + 2); ip += 3;
        if (lvl) BAD( "enter with nesting level");
        push32(mem, X, X->r[5]); X->r[5] = X->r[4]; X->r[4] -= n; break;
      }
      case 0xc9: X->r[4] = X->r[5]; X->r[5] = pop32(mem, X); break;
      case 0xca: case 0xcb: {
        uint32_t n = op == 0xca ? LM16(ip) : 0;
        if (start == g_exit1 || start == g_exit2) {
          lk_log("program exit (retf at %06x), eax=%08x", start, X->r[0]);
          cst_save(X); cpu32_icount = ic; lk_program_exit((int)X->r[0]);
        }
        ip = pop32(mem, X); pop32(mem, X); X->r[4] += n;
        if (ip == CB_RET) { cst_save(X); cpu32_icount = ic; R.ret = ip; return; }
        break;
      }
      case 0xcc: BAD( "int3");
      case 0xcd: { int n = (int)LM8(ip); ip++; cst_save(X); cpu32_icount = ic; lk_int(n, start); cst_load(X); ic = cpu32_icount; break; }
      case 0xd7: X->r[0] = (X->r[0] & 0xffffff00u) | LM8(X->r[3] + (X->r[0] & 0xffu)); break;
      case 0xe0: case 0xe1: case 0xe2: {
        int32_t d = (int8_t)LM8(ip); ip++;
        X->r[1]--;
        int c = op == 0xe2 ? X->r[1] != 0 : op == 0xe1 ? (X->r[1] && X->zf) : (X->r[1] && !X->zf);
        if (c) ip += (uint32_t)d;
        break;
      }
      case 0xe3: { int32_t d = (int8_t)LM8(ip); ip++; if (X->r[1] == 0) ip += (uint32_t)d; break; }
      case 0xe8: { int32_t d = (int32_t)LM32(ip); ip += 4; push32(mem, X, ip); CTRACE(ip + (uint32_t)d); GOTO(ip + (uint32_t)d); break; }
      case 0xe9: { int32_t d = (int32_t)LM32(ip); ip += 4; GOTO(ip + (uint32_t)d); break; }
      case 0xeb: { int32_t d = (int8_t)LM8(ip); ip++; GOTO(ip + (uint32_t)d); break; }
      case 0xf4: BAD( "hlt");
      case 0xf5: X->cf = !X->cf; break;
      case 0xf6: case 0xf7: {
        int s = op == 0xf6 ? 1 : sz;
        MODRM();
        uint32_t v = RM_GET(s);
        switch (mreg) {
          case 0: case 1: { uint32_t b = IMM(s); ip += (uint32_t)s; alu(X, 4, v, b, s); break; }
          case 2: RM_SET(s, ~v); break;
          case 3: { uint32_t r = (0u - v) & msk(s); X->cf = v != 0; X->of = v == sbit(s); szp(X, r, s); RM_SET(s, r); break; }
          case 4:
            if (s == 4) { uint64_t r = (uint64_t)X->r[0] * v; X->r[0] = (uint32_t)r; X->r[2] = (uint32_t)(r >> 32); X->cf = X->of = X->r[2] != 0; }
            else if (s == 2) { uint32_t r = (X->r[0] & 0xffffu) * v; X->r[0] = (X->r[0] & 0xffff0000u) | (r & 0xffffu); X->r[2] = (X->r[2] & 0xffff0000u) | (r >> 16); X->cf = X->of = (r >> 16) != 0; }
            else { uint32_t r = (X->r[0] & 0xffu) * v; X->r[0] = (X->r[0] & 0xffff0000u) | (r & 0xffffu); X->cf = X->of = (r >> 8) != 0; }
            break;
          case 5:
            if (s == 4) { int64_t r = (int64_t)(int32_t)X->r[0] * (int64_t)(int32_t)v; X->r[0] = (uint32_t)r; X->r[2] = (uint32_t)((uint64_t)r >> 32); X->cf = X->of = r != (int64_t)(int32_t)r; }
            else if (s == 2) { int32_t r = (int32_t)(int16_t)X->r[0] * (int32_t)(int16_t)v; X->r[0] = (X->r[0] & 0xffff0000u) | ((uint32_t)r & 0xffffu); X->r[2] = (X->r[2] & 0xffff0000u) | (((uint32_t)r >> 16) & 0xffffu); X->cf = X->of = r != (int16_t)r; }
            else { int32_t r = (int32_t)(int8_t)X->r[0] * (int32_t)(int8_t)v; X->r[0] = (X->r[0] & 0xffff0000u) | ((uint32_t)r & 0xffffu); X->cf = X->of = r != (int8_t)r; }
            break;
          case 6:
            if (!v) { cst_save(X); cpu32_icount = ic; lk_divzero(start); };
            if (s == 4) { uint64_t n = ((uint64_t)X->r[2] << 32) | X->r[0]; X->r[0] = (uint32_t)(n / v); X->r[2] = (uint32_t)(n % v); }
            else if (s == 2) { uint32_t n = ((X->r[2] & 0xffffu) << 16) | (X->r[0] & 0xffffu); X->r[0] = (X->r[0] & 0xffff0000u) | ((n / v) & 0xffffu); X->r[2] = (X->r[2] & 0xffff0000u) | (n % v); }
            else { uint32_t n = X->r[0] & 0xffffu; X->r[0] = (X->r[0] & 0xffff0000u) | ((n % v) << 8) | ((n / v) & 0xffu); }
            break;
          default:
            if (!v) { cst_save(X); cpu32_icount = ic; lk_divzero(start); };
            if (s == 4) { int32_t d = (int32_t)v; int64_t n = (int64_t)(((uint64_t)X->r[2] << 32) | X->r[0]); X->r[0] = (uint32_t)(int32_t)(n / d); X->r[2] = (uint32_t)(int32_t)(n % d); }
            else if (s == 2) { int32_t d = (int16_t)v; int32_t n = (int32_t)(((X->r[2] & 0xffffu) << 16) | (X->r[0] & 0xffffu)); X->r[0] = (X->r[0] & 0xffff0000u) | ((uint32_t)(n / d) & 0xffffu); X->r[2] = (X->r[2] & 0xffff0000u) | ((uint32_t)(n % d) & 0xffffu); }
            else { int32_t d = (int8_t)v; int32_t n = (int16_t)X->r[0]; X->r[0] = (X->r[0] & 0xffff0000u) | (((uint32_t)(n % d) & 0xffu) << 8) | ((uint32_t)(n / d) & 0xffu); }
            break;
        }
        break;
      }
      case 0xf8: X->cf = 0; break;
      case 0xf9: X->cf = 1; break;
      case 0xfa: case 0xfb: break;
      case 0xfc: R.df = 0; break;
      case 0xfd: R.df = 1; break;
      case 0xfe: {
        MODRM();
        uint32_t a = RM_GET(1), r;
        if (mreg == 0) { r = (a + 1) & 0xff; X->of = r == 0x80; }
        else if (mreg == 1) { r = (a - 1) & 0xff; X->of = a == 0x80; }
        else BAD( "fe /r");
        szp(X, r, 1); RM_SET(1, r); break;
      }
      case 0xff: {
        MODRM();
        switch (mreg) {
          case 0: case 1: {
            uint32_t a = RM_GET(sz), r = mreg == 0 ? (a + 1) & msk(sz) : (a - 1) & msk(sz);
            X->of = mreg == 0 ? r == sbit(sz) : a == sbit(sz); szp(X, r, sz); RM_SET(sz, r); break;
          }
          case 2: { uint32_t t = RM_GET(4); push32(mem, X, ip); CTRACE(t); GOTO(t); break; }   /* target read before the push */
          case 3: { cst_save(X); cpu32_icount = ic; lk_farcall(start, ip); cst_load(X); ic = cpu32_icount; } break;
          case 4: GOTO(RM_GET(4)); break;
          case 6: if (sz == 2) push16(mem, X, RM_GET(2)); else { uint32_t v = RM_GET(4); push32(mem, X, v); } break;
          default: BAD( "ff /r");
        }
        break;
      }

      /* ---- x87 */
      case 0xd8: case 0xd9: case 0xda: case 0xdb: case 0xdc: case 0xdd: case 0xde: case 0xdf: {
        MODRM();
        int r = (int)mreg, i = (int)mrm;
        if (!misreg) {
          switch (op) {
            case 0xd8: farith(r, (double)LMF32(ma)); break;
            case 0xdc: farith(r, LMF64(ma)); break;
            case 0xda: farith(r, fint(mem, ma, 4)); break;
            case 0xde: farith(r, fint(mem, ma, 2)); break;
            case 0xd9:
              if (r == 0) { double v = (double)LMF32(ma); FPUSH(v); }
              else if (r == 2) LWF32(ma, (float)ST(0));
              else if (r == 3) { LWF32(ma, (float)ST(0)); FPOP(); }
              else if (r == 5) R.fcw = LM16(ma);
              else if (r == 7) LW16(ma, R.fcw);
              else BAD( "fpu d9 mem");
              break;
            case 0xdb:
              if (r == 0) { double v = fint(mem, ma, 4); FPUSH(v); }
              else if (r == 2) fist(mem, ma, 4, 0);
              else if (r == 3) fist(mem, ma, 4, 1);
              else if (r == 5) { double v = MF80(ma); FPUSH(v); }
              else if (r == 7) { WF80(ma, ST(0)); FPOP(); }
              else BAD( "fpu db mem");
              break;
            case 0xdd:
              if (r == 0) { double v = LMF64(ma); FPUSH(v); }
              else if (r == 2) LWF64(ma, ST(0));
              else if (r == 3) { LWF64(ma, ST(0)); FPOP(); }
              else if (r == 7) LW16(ma, lk_fsw());
              else BAD( "fpu dd mem");
              break;
            default: /* df */
              if (r == 0) { double v = fint(mem, ma, 2); FPUSH(v); }
              else if (r == 2) fist(mem, ma, 2, 0);
              else if (r == 3) fist(mem, ma, 2, 1);
              else if (r == 5) { double v = fint(mem, ma, 8); FPUSH(v); }
              else if (r == 7) fist(mem, ma, 8, 1);
              else BAD( "fpu df mem");
              break;
          }
          break;
        }
        switch (op) {
          case 0xd8: farith(r, ST(i)); break;
          case 0xdc: case 0xde: {
            /* st(i) op= st(0); dc/de swap sub/subr and div/divr relative to d8 */
            double a = ST(i), b = ST(0);
            switch (r) {
              case 0: ST(i) = a + b; break;
              case 1: ST(i) = a * b; break;
              case 2: lk_fcom(ST(0), ST(i)); break;
              case 3: lk_fcom(ST(0), ST(i)); if (op == 0xdc) FPOP(); break;
              case 4: ST(i) = b - a; break;
              case 5: ST(i) = a - b; break;
              case 6: ST(i) = b / a; break;
              default: ST(i) = a / b; break;
            }
            if (op == 0xde) {
              if (r == 3) { if (i != 1) BAD( "fpu de d8+i"); lk_fcom(ST(0), ST(1)); FPOP(); FPOP(); }
              else if (r == 2) BAD( "fpu de d0+i");
              else FPOP();
            }
            break;
          }
          case 0xd9:
            if (r == 0) { double v = ST(i); FPUSH(v); }
            else if (r == 1) { double v = ST(0); ST(0) = ST(i); ST(i) = v; }
            else if (r == 2 && i == 0) {}
            else if (r == 4 && i == 0) ST(0) = -ST(0);
            else if (r == 4 && i == 1) ST(0) = fabs(ST(0));
            else if (r == 4 && i == 4) lk_fcom(ST(0), 0.0);
            else if (r == 5) {
              static const double k[7] = {1.0, 3.3219280948873623479, 1.4426950408889634074, 3.14159265358979323846,
                                          0.30102999566398119521, 0.69314718055994530942, 0.0};
              if (i == 7) BAD( "fpu d9 ef");
              FPUSH(k[i]);
            }
            else if (r == 6 && i == 0) ST(0) = exp2(ST(0)) - 1.0;
            else if (r == 6 && i == 1) { ST(1) = ST(1) * log2(ST(0)); FPOP(); }
            else if (r == 6 && i == 2) { ST(0) = tan(ST(0)); FPUSH(1.0); }
            else if (r == 6 && i == 3) { ST(1) = atan2(ST(1), ST(0)); FPOP(); }
            else if (r == 7 && i == 0) { ST(0) = fmod(ST(0), ST(1)); R.fsw &= ~0x400u; }
            else if (r == 7 && i == 2) ST(0) = sqrt(ST(0));
            else if (r == 7 && i == 4) ST(0) = lk_fround(ST(0));
            else if (r == 7 && i == 5) ST(0) = ldexp(ST(0), (int)trunc(ST(1)));
            else if (r == 7 && i == 6) ST(0) = sin(ST(0));
            else if (r == 7 && i == 7) ST(0) = cos(ST(0));
            else BAD( "fpu d9 reg");
            break;
          case 0xda:
            if (r == 5 && i == 1) { lk_fcom(ST(0), ST(1)); FPOP(); FPOP(); }
            else BAD( "fpu da reg");
            break;
          case 0xdb:
            if (r == 4 && i == 2) {}
            else if (r == 4 && i == 3) lk_finit();
            else BAD( "fpu db reg");
            break;
          case 0xdd:
            if (r == 0) {}
            else if (r == 2) ST(i) = ST(0);
            else if (r == 3) { ST(i) = ST(0); FPOP(); }
            else if (r == 4) lk_fcom(ST(0), ST(i));
            else if (r == 5) { lk_fcom(ST(0), ST(i)); FPOP(); }
            else BAD( "fpu dd reg");
            break;
          default: /* df */
            if (r == 4 && i == 0) X->r[0] = (X->r[0] & 0xffff0000u) | lk_fsw();
            else BAD( "fpu df reg");
            break;
        }
        break;
      }

      /* ---- two-byte opcodes */
      case 0x0f: {
        uint32_t op2 = LM8(ip++);
        if (op2 >= 0x80 && op2 <= 0x8f) {
          int32_t d = (int32_t)LM32(ip); ip += 4;
          if (cond(X, (int)(op2 & 15))) ip += (uint32_t)d;
          break;
        }
        if (op2 >= 0x90 && op2 <= 0x9f) { MODRM(); RM_SET(1, cond(X, (int)(op2 & 15)) ? 1u : 0u); break; }
        if (op2 >= 0x40 && op2 <= 0x4f) { MODRM(); uint32_t v = RM_GET(sz); if (cond(X, (int)(op2 & 15))) setr(X, (int)mreg, sz, v); break; }
        if (op2 >= 0xc8 && op2 <= 0xcf) { XR(op2 & 7) = __builtin_bswap32(XR(op2 & 7)); break; }
        switch (op2) {
          case 0x00: MODRM(); if (mreg == 4 || mreg == 5) X->zf = 1; else BAD( "0f 00"); break;
          case 0xa0: push32(mem, X, R.fs); break;
          case 0xa1: { uint32_t v = pop32(mem, X); lk_setseg(&R.fs, &R.fsb, (uint16_t)v); break; }
          case 0xa8: push32(mem, X, R.gs); break;
          case 0xa9: { uint32_t v = pop32(mem, X); lk_setseg(&R.gs, &R.gsb, (uint16_t)v); break; }
          case 0xa3: case 0xab: case 0xb3: case 0xbb: case 0xba: {
            MODRM();
            uint32_t b, k;
            if (op2 == 0xba) { b = LM8(ip); ip++; k = mreg; if (k < 4) BAD( "0f ba"); }
            else { b = getr(X, (int)mreg, sz); k = op2 == 0xa3 ? 4 : op2 == 0xab ? 5 : op2 == 0xb3 ? 6 : 7; }
            uint32_t bits = (uint32_t)sz * 8;
            if (!misreg && op2 != 0xba) { /* bit string: the register offset selects the element */
              int32_t sb = sz == 2 ? (int16_t)b : (int32_t)b;
              ma += (uint32_t)((sb >> (sz == 2 ? 4 : 5)) * (sz)); b &= bits - 1;
            }
            uint32_t v = RM_GET(sz), bit = b % bits;
            X->cf = (v >> bit) & 1u;
            if (k == 5) RM_SET(sz, v | (1u << bit));
            else if (k == 6) RM_SET(sz, v & ~(1u << bit));
            else if (k == 7) RM_SET(sz, v ^ (1u << bit));
            break;
          }
          case 0xa4: case 0xa5: case 0xac: case 0xad: {
            MODRM();
            if (sz != 4) BAD( "shld/shrd 16");
            uint32_t ta = RM_GET(4), tb = XR(mreg), tc;
            if (op2 == 0xa4 || op2 == 0xac) { tc = LM8(ip) & 31u; ip++; } else tc = X->r[1] & 31u;
            if (tc) {
              uint32_t tr;
              if (op2 <= 0xa5) { tr = (ta << tc) | (tb >> (32 - tc)); X->cf = (ta >> (32 - tc)) & 1u; }
              else { tr = (ta >> tc) | (tb << (32 - tc)); X->cf = (ta >> (tc - 1)) & 1u; }
              X->of = ((tr ^ ta) & 0x80000000u) != 0; X->zf = tr == 0; X->sf = tr >> 31; X->pfb = (uint8_t)tr;
              RM_SET(4, tr);
            }
            break;
          }
          case 0xaf: {
            MODRM();
            uint32_t a = getr(X, (int)mreg, sz), b = RM_GET(sz);
            if (sz == 4) { int64_t r = (int64_t)(int32_t)a * (int64_t)(int32_t)b; X->cf = X->of = r != (int64_t)(int32_t)r; setr(X, (int)mreg, 4, (uint32_t)r); }
            else { int32_t r = (int32_t)(int16_t)a * (int32_t)(int16_t)b; X->cf = X->of = r != (int16_t)r; setr(X, (int)mreg, 2, (uint32_t)r); }
            break;
          }
          case 0xb4: case 0xb5: {
            MODRM(); if (misreg) BAD( "lfs/lgs reg");
            setr(X, (int)mreg, 4, LM32(ma));
            if (op2 == 0xb4) lk_setseg(&R.fs, &R.fsb, (uint16_t)LM16(ma + 4)); else lk_setseg(&R.gs, &R.gsb, (uint16_t)LM16(ma + 4));
            break;
          }
          case 0xb6: { MODRM(); setr(X, (int)mreg, sz, RM_GET(1)); break; }
          case 0xb7: { MODRM(); setr(X, (int)mreg, sz, RM_GET(2)); break; }
          case 0xbe: { MODRM(); setr(X, (int)mreg, sz, (uint32_t)(int32_t)(int8_t)RM_GET(1)); break; }
          case 0xbf: { MODRM(); setr(X, (int)mreg, sz, (uint32_t)(int32_t)(int16_t)RM_GET(2)); break; }
          case 0xbc: case 0xbd: {
            MODRM(); uint32_t v = RM_GET(sz); X->zf = v == 0;
            if (v) setr(X, (int)mreg, sz, op2 == 0xbc ? (uint32_t)__builtin_ctz(v) : (uint32_t)(31 - __builtin_clz(v)));
            break;
          }
          default: BAD( "unsupported 0f opcode");
        }
        break;
      }
      default: BAD( "unsupported opcode");
    }
  } while (0);
  DISPATCH();
}

/* ---------------------------------------------------------------------------------------------- runtime interface */
void lk_call(uint32_t addr) {
  const special *s = sp_find(addr);
  if (s) { uint32_t r = sp_run(s); if (r == CB_RET) { R.ret = r; return; } addr = r; }
  run(addr);
}
void lk_jmp(uint32_t addr) { lk_call(addr); }
void lk_unwind(uint32_t expected) { (void)expected; }
