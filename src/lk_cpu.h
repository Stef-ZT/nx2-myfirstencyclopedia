/* LexiKIDS port: CPU state and guest memory for the recompiled Win386 image (tools/lift.py output). */
#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
  uint32_t ret;                 /* return address popped by the last ret */
  uint32_t cf, zf, sf, of;      /* flags across call boundaries */
  uint8_t pfb;                  /* low result byte, parity computed on demand */
  uint32_t df;
  uint16_t es, cs, ss, ds, fs, gs;
  uint32_t esb, csb, ssb, dsb, fsb, gsb;  /* selector bases */
  double st[8];
  uint32_t ftop;
  uint32_t fsw, fcw;
} lk_cpu;

extern lk_cpu R;
extern uint8_t *MEM;           /* flat guest memory */
#define LK_MEM_SIZE (64u << 20)

static inline uint32_t M8(uint32_t a) { return MEM[a]; }
static inline uint32_t M16(uint32_t a) { uint16_t v; memcpy(&v, MEM + a, 2); return v; }
static inline uint32_t M32(uint32_t a) { uint32_t v; memcpy(&v, MEM + a, 4); return v; }
static inline uint64_t M64(uint32_t a) { uint64_t v; memcpy(&v, MEM + a, 8); return v; }
static inline void W8(uint32_t a, uint32_t v) { MEM[a] = (uint8_t)v; }
static inline void W16(uint32_t a, uint32_t v) { uint16_t x = (uint16_t)v; memcpy(MEM + a, &x, 2); }
static inline void W32(uint32_t a, uint32_t v) { memcpy(MEM + a, &v, 4); }
static inline void W64(uint32_t a, uint64_t v) { memcpy(MEM + a, &v, 8); }
static inline float MF32(uint32_t a) { float v; memcpy(&v, MEM + a, 4); return v; }
static inline double MF64(uint32_t a) { double v; memcpy(&v, MEM + a, 8); return v; }
static inline void WF32(uint32_t a, float v) { memcpy(MEM + a, &v, 4); }
static inline void WF64(uint32_t a, double v) { memcpy(MEM + a, &v, 8); }
double MF80(uint32_t a);
void WF80(uint32_t a, double v);

static inline void PUSH32(uint32_t v) { R.esp -= 4; W32(R.esp, v); }
static inline void PUSH16(uint32_t v) { R.esp -= 2; W16(R.esp, v); }
static inline uint32_t POP32(void) { uint32_t v = M32(R.esp); R.esp += 4; return v; }
static inline uint32_t POP16(void) { uint32_t v = M16(R.esp); R.esp += 2; return v; }

static inline int lk_parity(uint8_t b) { return !__builtin_parity(b); }
static inline uint32_t lk_getflags(uint32_t cf, uint32_t zf, uint32_t sf, uint32_t of, uint8_t pfb) {
  return 0x202u | (cf & 1) | (lk_parity(pfb) ? 4u : 0u) | ((zf & 1) << 6) | ((sf & 1) << 7) | ((R.df & 1) << 10) | ((of & 1) << 11);
}
static inline void lk_flags_out(uint32_t cf, uint32_t zf, uint32_t sf, uint32_t of, uint8_t pfb) {
  R.cf = cf; R.zf = zf; R.sf = sf; R.of = of; R.pfb = pfb;
}
static inline void lk_flags_in(uint32_t *cf, uint32_t *zf, uint32_t *sf, uint32_t *of, uint8_t *pfb) {
  *cf = R.cf; *zf = R.zf; *sf = R.sf; *of = R.of; *pfb = R.pfb;
}

/* x87 */
#define ST(i) R.st[(R.ftop + (i)) & 7]
static inline void FPUSH(double v) { R.ftop = (R.ftop - 1) & 7; R.st[R.ftop] = v; }
static inline void FPOP(void) { R.ftop = (R.ftop + 1) & 7; }
void lk_fcom(double a, double b);
uint32_t lk_fsw(void);
void lk_finit(void);
double lk_fround(double v);
int32_t lk_fsat32(double v);
int32_t lk_fsat16(double v);

/* segments */
void lk_setseg(uint16_t *sel, uint32_t *base, uint16_t v);

/* string helpers */
void lk_rep_movsb(uint32_t srcbase);
void lk_rep_movsd(uint32_t srcbase);
void lk_rep_stosb(void);
void lk_rep_stosd(void);

/* control transfer */
typedef void (*lk_fn)(void);
typedef struct { uint32_t addr; lk_fn fn; } lk_fnent;
extern const lk_fnent lk_fntab[];
extern const unsigned lk_fntab_n;
lk_fn lk_lookup(uint32_t addr);
void lk_call(uint32_t addr);      /* return address already pushed */
void lk_jmp(uint32_t addr);       /* tail jump */
void lk_unwind(uint32_t expected);
void lk_farcall(uint32_t site, uint32_t next);
void lk_retf(uint32_t site, int n);
void lk_int(int n, uint32_t site);
void lk_api(uint32_t slot, uint32_t thunk, int retbytes, uint32_t cover, int conv);
typedef struct { uint32_t cover, slot; const char *mod, *name; int ret; } lk_apient;
extern const lk_apient lk_apitab[];
extern const unsigned lk_apitab_n;
const lk_apient *lk_api_table(unsigned *n);   /* generated table, or the one lk_acer.c builds */
int lk_hle_getproc16(void);
int lk_hle_releaseproc16(void);
int lk_hle_vtd_time(void);
_Noreturn void lk_trap(uint32_t addr, const char *what);
/* test aid: LK_CTRACE=<first>[,<count>] logs guest call instructions (target + registers) in both builds */
extern uint64_t lk_ct_n, lk_ct_from, lk_ct_to;
void lk_ctrace_log(uint32_t target);
#define LK_CTRACE(t) do { if (++lk_ct_n >= lk_ct_from && lk_ct_n < lk_ct_to) lk_ctrace_log(t); } while (0)
_Noreturn void lk_divzero(uint32_t addr);

#ifdef __cplusplus
}
#endif
