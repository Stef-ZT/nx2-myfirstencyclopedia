/* LexiKIDS port: a small 16-bit protected-mode x86 interpreter (8086/286 plus the 386 extras Borland C++ emits) for
 * the Win16 Paint program. Segments are selectors of the runtime's table (sel_base); memory is the flat guest MEM.
 * Far calls into the import thunk selector and int instructions go to hooks in lk_paint.c. */
#include "lk_cpu16.h"
#include "lk_host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

cpu16 C;
c16_hooks C16H;

enum { ES_ = 0, CS_ = 1, SS_ = 2, DS_ = 3, FS_ = 4, GS_ = 5 };
#define FCF 0x0001u
#define FPF 0x0004u
#define FAF 0x0010u
#define FZF 0x0040u
#define FSF 0x0080u
#define FTF 0x0100u
#define FIF 0x0200u
#define FDF 0x0400u
#define FOF 0x0800u

void c16_setseg(int s, uint16_t sel) {
  C.sreg[s] = sel;
  C.sbase[s] = sel ? sel_base(sel) : 0;
}

/* ---- memory */
static inline uint32_t chk(uint32_t a, uint32_t n) {
  if (a + n > LK_MEM_SIZE || a + n < a) lk_fatal("cpu16: access %08x out of memory at %04x:%04x", a, C.sreg[CS_], C.ip);
  return a;
}
static inline uint32_t rd8(uint32_t a) { return MEM[chk(a, 1)]; }
static inline uint32_t rd16(uint32_t a) { return M16(chk(a, 2)); }
static inline uint32_t rd32(uint32_t a) { return M32(chk(a, 4)); }
static inline void wr8(uint32_t a, uint32_t v) { MEM[chk(a, 1)] = (uint8_t)v; }
static inline void wr16(uint32_t a, uint32_t v) { W16(chk(a, 2), v); }
static inline void wr32(uint32_t a, uint32_t v) { W32(chk(a, 4), v); }

/* ---- decode state */
static int seg_ovr, opsz32, adsz32, rep;   /* rep: 0, 0xf2, 0xf3 */
static uint32_t ip_start;

static inline uint32_t fetch8(void) { uint32_t v = rd8(C.sbase[CS_] + (C.ip & 0xffff)); C.ip = (C.ip + 1) & 0xffff; return v; }
static inline uint32_t fetch16(void) { uint32_t v = fetch8(); return v | (fetch8() << 8); }
static inline uint32_t fetch32(void) { uint32_t v = fetch16(); return v | (fetch16() << 16); }

/* registers */
#define AX (C.r[0])
#define CX (C.r[1])
#define DX (C.r[2])
#define BX (C.r[3])
#define SP (C.r[4])
#define BP (C.r[5])
#define SI (C.r[6])
#define DI (C.r[7])
static inline uint32_t getr8(int n) { return n < 4 ? C.r[n] & 0xff : (C.r[n - 4] >> 8) & 0xff; }
static inline void setr8(int n, uint32_t v) {
  if (n < 4) C.r[n] = (C.r[n] & ~0xffu) | (v & 0xff);
  else C.r[n - 4] = (C.r[n - 4] & ~0xff00u) | ((v & 0xff) << 8);
}
static inline uint32_t getr(int n, int sz) { return sz == 1 ? getr8(n) : sz == 2 ? C.r[n] & 0xffff : C.r[n]; }
static inline void setr(int n, int sz, uint32_t v) {
  if (sz == 1) setr8(n, v);
  else if (sz == 2) C.r[n] = (C.r[n] & 0xffff0000u) | (v & 0xffff);
  else C.r[n] = v;
}

/* stack (16-bit SS:SP) */
static inline uint32_t ssa(void) { return C.sbase[SS_] + (SP & 0xffff); }
void c16_push16(uint32_t v) { SP = (SP & 0xffff0000u) | ((SP - 2) & 0xffff); wr16(ssa(), v); }
void c16_push32(uint32_t v) { SP = (SP & 0xffff0000u) | ((SP - 4) & 0xffff); wr32(ssa(), v); }
uint32_t c16_pop16(void) { uint32_t v = rd16(ssa()); SP = (SP & 0xffff0000u) | ((SP + 2) & 0xffff); return v; }
uint32_t c16_pop32(void) { uint32_t v = rd32(ssa()); SP = (SP & 0xffff0000u) | ((SP + 4) & 0xffff); return v; }
static inline void push(int sz, uint32_t v) { if (sz == 4) c16_push32(v); else c16_push16(v); }
static inline uint32_t pop(int sz) { return sz == 4 ? c16_pop32() : c16_pop16(); }

/* ---- modrm */
typedef struct { int mod, reg, rm; int isreg; uint32_t lin; uint32_t off; } modrm_t;
static modrm_t M;
static void decode_modrm(void) {
  uint32_t b = fetch8();
  M.mod = (int)(b >> 6); M.reg = (int)((b >> 3) & 7); M.rm = (int)(b & 7);
  M.isreg = M.mod == 3;
  if (M.isreg) return;
  int dseg = DS_;
  uint32_t off = 0;
  if (!adsz32) {
    switch (M.rm) {
      case 0: off = BX + SI; break;
      case 1: off = BX + DI; break;
      case 2: off = BP + SI; dseg = SS_; break;
      case 3: off = BP + DI; dseg = SS_; break;
      case 4: off = SI; break;
      case 5: off = DI; break;
      case 6: if (M.mod == 0) off = fetch16(); else { off = BP; dseg = SS_; } break;
      case 7: off = BX; break;
    }
    if (M.mod == 1) off += (uint32_t)(int32_t)(int8_t)fetch8();
    else if (M.mod == 2) off += fetch16();
    off &= 0xffff;
  } else {
    int rm = M.rm;
    if (rm == 4) {
      uint32_t sib = fetch8();
      int sc = (int)(sib >> 6), ix = (int)((sib >> 3) & 7), bs = (int)(sib & 7);
      if (bs == 5 && M.mod == 0) off = fetch32();
      else { off = C.r[bs]; if (bs == 4 || bs == 5) dseg = SS_; }
      if (ix != 4) off += C.r[ix] << sc;
    } else if (rm == 5 && M.mod == 0) off = fetch32();
    else { off = C.r[rm]; if (rm == 5) dseg = SS_; }
    if (M.mod == 1) off += (uint32_t)(int32_t)(int8_t)fetch8();
    else if (M.mod == 2) off += fetch32();
  }
  int s = seg_ovr >= 0 ? seg_ovr : dseg;
  M.off = off;
  M.lin = C.sbase[s] + off;
}
static inline uint32_t rm_get(int sz) {
  if (M.isreg) return getr(M.rm, sz);
  return sz == 1 ? rd8(M.lin) : sz == 2 ? rd16(M.lin) : rd32(M.lin);
}
static inline void rm_set(int sz, uint32_t v) {
  if (M.isreg) { setr(M.rm, sz, v); return; }
  if (sz == 1) wr8(M.lin, v); else if (sz == 2) wr16(M.lin, v); else wr32(M.lin, v);
}

/* ---- flags */
static inline uint32_t mask(int sz) { return sz == 1 ? 0xffu : sz == 2 ? 0xffffu : 0xffffffffu; }
static inline uint32_t sbit(int sz) { return sz == 1 ? 0x80u : sz == 2 ? 0x8000u : 0x80000000u; }
static inline void setf(uint32_t f, int on) { if (on) C.flags |= f; else C.flags &= ~f; }
static inline void szp(uint32_t r, int sz) {
  r &= mask(sz);
  setf(FZF, r == 0);
  setf(FSF, (r & sbit(sz)) != 0);
  setf(FPF, !__builtin_parity(r & 0xff));
}
static uint32_t alu(int op, uint32_t a, uint32_t b, int sz) {
  uint32_t m = mask(sz), r = 0, c = C.flags & FCF;
  a &= m; b &= m;
  switch (op) {
    case 0: case 2: { /* add, adc */
      uint64_t t = (uint64_t)a + b + (op == 2 ? c : 0);
      r = (uint32_t)t & m;
      setf(FCF, (t >> (sz * 8)) & 1);
      setf(FOF, ((a ^ r) & (b ^ r) & sbit(sz)) != 0);
      setf(FAF, ((a ^ b ^ r) & 0x10) != 0);
      break;
    }
    case 5: case 3: case 7: { /* sub, sbb, cmp */
      uint64_t t = (uint64_t)a - b - (op == 3 ? c : 0);
      r = (uint32_t)t & m;
      setf(FCF, (t >> 63) & 1);
      setf(FOF, ((a ^ b) & (a ^ r) & sbit(sz)) != 0);
      setf(FAF, ((a ^ b ^ r) & 0x10) != 0);
      break;
    }
    case 1: r = a | b; C.flags &= ~(FCF | FOF); break;
    case 4: r = a & b; C.flags &= ~(FCF | FOF); break;
    case 6: r = a ^ b; C.flags &= ~(FCF | FOF); break;
  }
  szp(r, sz);
  return r;
}
static uint32_t incdec(uint32_t a, int dec, int sz) {
  uint32_t cf = C.flags & FCF;
  uint32_t r = alu(dec ? 5 : 0, a, 1, sz);
  C.flags = (C.flags & ~FCF) | cf;
  return r;
}
static uint32_t shift(int op, uint32_t v, uint32_t cnt, int sz) {
  int bits = sz * 8;
  uint32_t m = mask(sz);
  cnt &= 0x1f;
  if (!cnt) return v & m;
  v &= m;
  uint32_t r = v;
  switch (op) {
    case 0: /* rol */
      cnt %= (uint32_t)bits;
      r = cnt ? ((v << cnt) | (v >> (bits - cnt))) & m : v;
      setf(FCF, r & 1);
      setf(FOF, ((r >> (bits - 1)) ^ r) & 1);
      return r;
    case 1: /* ror */
      cnt %= (uint32_t)bits;
      r = cnt ? ((v >> cnt) | (v << (bits - cnt))) & m : v;
      setf(FCF, (r >> (bits - 1)) & 1);
      setf(FOF, ((r >> (bits - 1)) ^ (r >> (bits - 2))) & 1);
      return r;
    case 2: { /* rcl */
      uint64_t x = v, cf = C.flags & FCF;
      for (uint32_t i = 0; i < cnt; i++) { uint64_t nc = (x >> (bits - 1)) & 1; x = ((x << 1) | cf) & m; cf = nc; }
      setf(FCF, (int)cf);
      setf(FOF, (((x >> (bits - 1)) & 1) ^ cf) != 0);
      return (uint32_t)x;
    }
    case 3: { /* rcr */
      uint64_t x = v, cf = C.flags & FCF;
      setf(FOF, (((x >> (bits - 1)) & 1) ^ cf) != 0);
      for (uint32_t i = 0; i < cnt; i++) { uint64_t nc = x & 1; x = (x >> 1) | (cf << (bits - 1)); cf = nc; }
      setf(FCF, (int)cf);
      return (uint32_t)x;
    }
    case 4: case 6: /* shl */
      r = (uint32_t)(((uint64_t)v << cnt) & m);
      setf(FCF, cnt <= (uint32_t)bits ? (int)((v >> (bits - cnt)) & 1) : 0);
      setf(FOF, ((r >> (bits - 1)) & 1) ^ (C.flags & FCF));
      szp(r, sz);
      return r;
    case 5: /* shr */
      r = cnt < 32 ? v >> cnt : 0;
      setf(FCF, (v >> (cnt - 1)) & 1);
      setf(FOF, (v >> (bits - 1)) & 1);
      szp(r, sz);
      return r;
    case 7: { /* sar */
      int32_t sv = sz == 1 ? (int8_t)v : sz == 2 ? (int16_t)v : (int32_t)v;
      uint32_t c2 = cnt > 31 ? 31 : cnt;
      r = (uint32_t)(sv >> c2) & m;
      setf(FCF, (sv >> (c2 - 1)) & 1);
      C.flags &= ~FOF;
      szp(r, sz);
      return r;
    }
  }
  return r;
}
static int cond(int cc) {
  uint32_t f = C.flags;
  int r;
  switch (cc >> 1) {
    case 0: r = (f & FOF) != 0; break;
    case 1: r = (f & FCF) != 0; break;
    case 2: r = (f & FZF) != 0; break;
    case 3: r = (f & (FCF | FZF)) != 0; break;
    case 4: r = (f & FSF) != 0; break;
    case 5: r = (f & FPF) != 0; break;
    case 6: r = ((f & FSF) != 0) != ((f & FOF) != 0); break;
    default: r = (f & FZF) || (((f & FSF) != 0) != ((f & FOF) != 0)); break;
  }
  return (cc & 1) ? !r : r;
}

/* ---- control transfer */
static void jmp_far(uint16_t sel, uint32_t off) {
  c16_setseg(CS_, sel);
  C.ip = off & 0xffff;
}
static void call_far(uint16_t sel, uint32_t off, int sz) {
  push(sz, C.sreg[CS_]);
  push(sz, C.ip);
  if (C16H.farcall && C16H.farcall(sel, (uint16_t)off)) return;   /* an import thunk: handled, returned */
  jmp_far(sel, off);
}
static void do_int(int n) {
  if (C16H.intr && C16H.intr(n)) return;
  lk_log("cpu16: int %02x (ax=%04x) not handled at %04x:%04x", n, AX & 0xffff, C.sreg[CS_], ip_start);
}

/* string ops */
static inline uint32_t si_lin(void) { return C.sbase[seg_ovr >= 0 ? seg_ovr : DS_] + (adsz32 ? SI : (SI & 0xffff)); }
static inline uint32_t di_lin(void) { return C.sbase[ES_] + (adsz32 ? DI : (DI & 0xffff)); }
static inline void adv(int ri, int sz) {
  int d = (C.flags & FDF) ? -sz : sz;
  if (adsz32) C.r[ri] += (uint32_t)d;
  else C.r[ri] = (C.r[ri] & 0xffff0000u) | ((C.r[ri] + (uint32_t)d) & 0xffff);
}
static inline uint32_t cnt_get(void) { return adsz32 ? CX : CX & 0xffff; }
static inline void cnt_set(uint32_t v) { if (adsz32) CX = v; else CX = (CX & 0xffff0000u) | (v & 0xffff); }
static void string_op(int op, int sz) {
  /* op: 0 movs, 1 cmps, 2 stos, 3 lods, 4 scas */
  for (;;) {
    if (rep && !cnt_get()) return;
    switch (op) {
      case 0: { uint32_t v = sz == 1 ? rd8(si_lin()) : sz == 2 ? rd16(si_lin()) : rd32(si_lin());
                if (sz == 1) wr8(di_lin(), v); else if (sz == 2) wr16(di_lin(), v); else wr32(di_lin(), v);
                adv(6, sz); adv(7, sz); break; }
      case 1: { uint32_t a = sz == 1 ? rd8(si_lin()) : sz == 2 ? rd16(si_lin()) : rd32(si_lin());
                uint32_t b = sz == 1 ? rd8(di_lin()) : sz == 2 ? rd16(di_lin()) : rd32(di_lin());
                alu(7, a, b, sz); adv(6, sz); adv(7, sz); break; }
      case 2: { uint32_t v = getr(0, sz); if (sz == 1) wr8(di_lin(), v); else if (sz == 2) wr16(di_lin(), v); else wr32(di_lin(), v);
                adv(7, sz); break; }
      case 3: { uint32_t v = sz == 1 ? rd8(si_lin()) : sz == 2 ? rd16(si_lin()) : rd32(si_lin()); setr(0, sz, v); adv(6, sz); break; }
      case 4: { uint32_t b = sz == 1 ? rd8(di_lin()) : sz == 2 ? rd16(di_lin()) : rd32(di_lin()); alu(7, getr(0, sz), b, sz); adv(7, sz); break; }
    }
    if (!rep) return;
    cnt_set(cnt_get() - 1);
    if (op == 1 || op == 4) {
      int z = (C.flags & FZF) != 0;
      if (rep == 0xf3 && !z) return;
      if (rep == 0xf2 && z) return;
    }
  }
}

static void mul_div(int op, int sz) {
  uint32_t v = rm_get(sz);
  switch (op) {
    case 4: { /* mul */
      if (sz == 1) { uint32_t r = (AX & 0xff) * v; setr(0, 2, r); setf(FCF | FOF, (r >> 8) != 0); }
      else if (sz == 2) { uint32_t r = (AX & 0xffff) * v; setr(0, 2, r); setr(2, 2, r >> 16); setf(FCF | FOF, (r >> 16) != 0); }
      else { uint64_t r = (uint64_t)AX * v; AX = (uint32_t)r; DX = (uint32_t)(r >> 32); setf(FCF | FOF, DX != 0); }
      break;
    }
    case 5: { /* imul */
      if (sz == 1) { int32_t r = (int8_t)AX * (int8_t)v; setr(0, 2, (uint32_t)r); setf(FCF | FOF, r != (int8_t)r); }
      else if (sz == 2) { int32_t r = (int16_t)AX * (int16_t)v; setr(0, 2, (uint32_t)r); setr(2, 2, (uint32_t)r >> 16); setf(FCF | FOF, r != (int16_t)r); }
      else { int64_t r = (int64_t)(int32_t)AX * (int32_t)v; AX = (uint32_t)r; DX = (uint32_t)((uint64_t)r >> 32); setf(FCF | FOF, r != (int32_t)r); }
      break;
    }
    case 6: { /* div */
      if (!v) { lk_log("cpu16: divide by zero at %04x:%04x", C.sreg[CS_], ip_start); do_int(0); return; }
      if (sz == 1) { uint32_t n = AX & 0xffff; setr8(0, n / v); setr8(4, n % v); }
      else if (sz == 2) { uint32_t n = ((DX & 0xffff) << 16) | (AX & 0xffff); setr(0, 2, n / v); setr(2, 2, n % v); }
      else { uint64_t n = ((uint64_t)DX << 32) | AX; AX = (uint32_t)(n / v); DX = (uint32_t)(n % v); }
      break;
    }
    case 7: { /* idiv */
      if (!v) { lk_log("cpu16: divide by zero at %04x:%04x", C.sreg[CS_], ip_start); do_int(0); return; }
      if (sz == 1) { int32_t n = (int16_t)AX, d = (int8_t)v; setr8(0, (uint32_t)(n / d)); setr8(4, (uint32_t)(n % d)); }
      else if (sz == 2) { int32_t n = (int32_t)(((DX & 0xffff) << 16) | (AX & 0xffff)), d = (int16_t)v; setr(0, 2, (uint32_t)(n / d)); setr(2, 2, (uint32_t)(n % d)); }
      else { int64_t n = (int64_t)(((uint64_t)DX << 32) | AX), d = (int32_t)v; AX = (uint32_t)(n / d); DX = (uint32_t)(n % d); }
      break;
    }
  }
}

static void bad(uint32_t op) {
  lk_fatal("cpu16: unknown opcode %02x at %04x:%04x", op, C.sreg[CS_], ip_start);
}

static void step0f(int os) {
  uint32_t op = fetch8();
  if (op >= 0x80 && op <= 0x8f) {
    int32_t d = os == 4 ? (int32_t)fetch32() : (int16_t)fetch16();
    if (cond((int)(op & 15))) C.ip = (C.ip + (uint32_t)d) & 0xffff;
    return;
  }
  if (op >= 0x90 && op <= 0x9f) { decode_modrm(); rm_set(1, cond((int)(op & 15))); return; }
  switch (op) {
    case 0xa0: push(os, C.sreg[FS_]); return;
    case 0xa1: c16_setseg(FS_, (uint16_t)pop(os)); return;
    case 0xa8: push(os, C.sreg[GS_]); return;
    case 0xa9: c16_setseg(GS_, (uint16_t)pop(os)); return;
    case 0xaf: { decode_modrm(); int32_t a = os == 2 ? (int16_t)getr(M.reg, 2) : (int32_t)C.r[M.reg];
                 int32_t b = os == 2 ? (int16_t)rm_get(2) : (int32_t)rm_get(4);
                 int64_t r = (int64_t)a * b; setr(M.reg, os, (uint32_t)r);
                 setf(FCF | FOF, os == 2 ? r != (int16_t)r : r != (int32_t)r); return; }
    case 0xb6: decode_modrm(); setr(M.reg, os, rm_get(1)); return;
    case 0xb7: decode_modrm(); setr(M.reg, os, rm_get(2)); return;
    case 0xbe: decode_modrm(); setr(M.reg, os, (uint32_t)(int32_t)(int8_t)rm_get(1)); return;
    case 0xbf: decode_modrm(); setr(M.reg, os, (uint32_t)(int32_t)(int16_t)rm_get(2)); return;
    case 0xa4: case 0xac: case 0xa5: case 0xad: { /* shld / shrd */
      decode_modrm();
      uint32_t cnt = (op & 1) ? (CX & 31) : (fetch8() & 31);
      if (!cnt) return;
      int bits = os * 8;
      uint64_t d = rm_get(os), s = getr(M.reg, os), r;
      if (op == 0xa4 || op == 0xa5) { r = ((d << cnt) | (s >> (bits - cnt))) & mask(os); setf(FCF, (d >> (bits - cnt)) & 1); }
      else { r = ((d >> cnt) | (s << (bits - cnt))) & mask(os); setf(FCF, (d >> (cnt - 1)) & 1); }
      rm_set(os, (uint32_t)r); szp((uint32_t)r, os);
      return;
    }
    case 0xa3: case 0xab: case 0xb3: case 0xbb: case 0xba: {
      decode_modrm();
      int sub;
      uint32_t bit;
      if (op == 0xba) { sub = M.reg - 4; bit = fetch8(); }
      else { sub = op == 0xa3 ? 0 : op == 0xab ? 1 : op == 0xb3 ? 2 : 3; bit = getr(M.reg, os); }
      bit &= (uint32_t)(os * 8 - 1);
      uint32_t v = rm_get(os);
      setf(FCF, (v >> bit) & 1);
      if (sub == 1) rm_set(os, v | (1u << bit));
      else if (sub == 2) rm_set(os, v & ~(1u << bit));
      else if (sub == 3) rm_set(os, v ^ (1u << bit));
      return;
    }
    case 0xb2: case 0xb4: case 0xb5: {
      decode_modrm();
      uint32_t off = os == 4 ? rd32(M.lin) : rd16(M.lin);
      uint16_t sel = (uint16_t)rd16(M.lin + (uint32_t)os);
      setr(M.reg, os, off);
      c16_setseg(op == 0xb2 ? SS_ : op == 0xb4 ? FS_ : GS_, sel);
      return;
    }
  }
  bad(0x0f00 | op);
}

void c16_step(void) {
  seg_ovr = -1; opsz32 = 0; adsz32 = 0; rep = 0;
  ip_start = C.ip;
  uint32_t op;
  for (;;) {
    op = fetch8();
    switch (op) {
      case 0x26: seg_ovr = ES_; continue;
      case 0x2e: seg_ovr = CS_; continue;
      case 0x36: seg_ovr = SS_; continue;
      case 0x3e: seg_ovr = DS_; continue;
      case 0x64: seg_ovr = FS_; continue;
      case 0x65: seg_ovr = GS_; continue;
      case 0x66: opsz32 = 1; continue;
      case 0x67: adsz32 = 1; continue;
      case 0xf0: continue;
      case 0xf2: case 0xf3: rep = (int)op; continue;
    }
    break;
  }
  int os = opsz32 ? 4 : 2;
  if (op < 0x40 && (op & 7) < 6) {
    int aop = (int)(op >> 3);
    int sz = (op & 1) ? os : 1;
    uint32_t r;
    switch (op & 7) {
      case 0: case 1: decode_modrm(); r = alu(aop, rm_get(sz), getr(M.reg, sz), sz); if (aop != 7) rm_set(sz, r); return;
      case 2: case 3: decode_modrm(); r = alu(aop, getr(M.reg, sz), rm_get(sz), sz); if (aop != 7) setr(M.reg, sz, r); return;
      case 4: r = alu(aop, getr(0, 1), fetch8(), 1); if (aop != 7) setr(0, 1, r); return;
      case 5: { uint32_t imm = os == 4 ? fetch32() : fetch16(); r = alu(aop, getr(0, os), imm, os); if (aop != 7) setr(0, os, r); return; }
    }
  }
  switch (op) {
    case 0x06: push(os, C.sreg[ES_]); return;
    case 0x07: c16_setseg(ES_, (uint16_t)pop(os)); return;
    case 0x0e: push(os, C.sreg[CS_]); return;
    case 0x0f: step0f(os); return;
    case 0x16: push(os, C.sreg[SS_]); return;
    case 0x17: c16_setseg(SS_, (uint16_t)pop(os)); return;
    case 0x1e: push(os, C.sreg[DS_]); return;
    case 0x1f: c16_setseg(DS_, (uint16_t)pop(os)); return;
    case 0x27: case 0x2f: { /* daa / das */
      uint32_t al = AX & 0xff, cf = C.flags & FCF, oal = al;
      if ((al & 15) > 9 || (C.flags & FAF)) { al = op == 0x27 ? al + 6 : al - 6; C.flags |= FAF; } else C.flags &= ~FAF;
      if (oal > 0x99 || cf) { al = op == 0x27 ? al + 0x60 : al - 0x60; C.flags |= FCF; } else C.flags &= ~FCF;
      setr8(0, al); szp(al, 1); return;
    }
    case 0x37: case 0x3f: { /* aaa / aas */
      if ((AX & 15) > 9 || (C.flags & FAF)) {
        uint32_t ax = AX & 0xffff;
        ax = op == 0x37 ? ax + 0x106 : ax - 0x106;
        setr(0, 2, ax); C.flags |= FAF | FCF;
      } else C.flags &= ~(FAF | FCF);
      setr8(0, AX & 15); return;
    }
  }
  if (op >= 0x40 && op <= 0x47) { setr((int)(op & 7), os, incdec(getr((int)(op & 7), os), 0, os)); return; }
  if (op >= 0x48 && op <= 0x4f) { setr((int)(op & 7), os, incdec(getr((int)(op & 7), os), 1, os)); return; }
  if (op >= 0x50 && op <= 0x57) { push(os, getr((int)(op & 7), os)); return; }
  if (op >= 0x58 && op <= 0x5f) { uint32_t v = pop(os); setr((int)(op & 7), os, v); return; }
  if (op >= 0x70 && op <= 0x7f) { int8_t d = (int8_t)fetch8(); if (cond((int)(op & 15))) C.ip = (C.ip + (uint32_t)(int32_t)d) & 0xffff; return; }
  if (op >= 0x91 && op <= 0x97) { uint32_t t = getr(0, os); setr(0, os, getr((int)(op & 7), os)); setr((int)(op & 7), os, t); return; }
  if (op >= 0xb0 && op <= 0xb7) { setr8((int)(op & 7), fetch8()); return; }
  if (op >= 0xb8 && op <= 0xbf) { setr((int)(op & 7), os, os == 4 ? fetch32() : fetch16()); return; }
  switch (op) {
    case 0x60: { uint32_t sp = getr(4, os); for (int i = 0; i < 8; i++) push(os, i == 4 ? sp : getr(i, os)); return; }
    case 0x61: { for (int i = 7; i >= 0; i--) { uint32_t v = pop(os); if (i != 4) setr(i, os, v); } return; }
    case 0x68: push(os, os == 4 ? fetch32() : fetch16()); return;
    case 0x6a: push(os, (uint32_t)(int32_t)(int8_t)fetch8()); return;
    case 0x69: case 0x6b: {
      decode_modrm();
      int32_t a = os == 2 ? (int16_t)rm_get(2) : (int32_t)rm_get(4);
      int32_t b = op == 0x6b ? (int8_t)fetch8() : os == 2 ? (int16_t)fetch16() : (int32_t)fetch32();
      int64_t r = (int64_t)a * b;
      setr(M.reg, os, (uint32_t)r);
      setf(FCF | FOF, os == 2 ? r != (int16_t)r : r != (int32_t)r);
      return;
    }
    case 0x80: case 0x81: case 0x82: case 0x83: {
      int sz = (op & 1) ? os : 1;
      decode_modrm();
      uint32_t imm = op == 0x81 ? (os == 4 ? fetch32() : fetch16()) : op == 0x83 ? (uint32_t)(int32_t)(int8_t)fetch8() : fetch8();
      uint32_t r = alu(M.reg, rm_get(sz), imm, sz);
      if (M.reg != 7) rm_set(sz, r);
      return;
    }
    case 0x84: case 0x85: { int sz = (op & 1) ? os : 1; decode_modrm(); alu(4, rm_get(sz), getr(M.reg, sz), sz); return; }
    case 0x86: case 0x87: { int sz = (op & 1) ? os : 1; decode_modrm(); uint32_t t = rm_get(sz); rm_set(sz, getr(M.reg, sz)); setr(M.reg, sz, t); return; }
    case 0x88: decode_modrm(); rm_set(1, getr(M.reg, 1)); return;
    case 0x89: decode_modrm(); rm_set(os, getr(M.reg, os)); return;
    case 0x8a: decode_modrm(); setr(M.reg, 1, rm_get(1)); return;
    case 0x8b: decode_modrm(); setr(M.reg, os, rm_get(os)); return;
    case 0x8c: decode_modrm(); if (M.isreg) setr(M.rm, os, C.sreg[M.reg]); else wr16(M.lin, C.sreg[M.reg]); return;
    case 0x8d: decode_modrm(); setr(M.reg, os, M.off); return;
    case 0x8e: decode_modrm(); c16_setseg(M.reg, (uint16_t)rm_get(2)); return;
    case 0x8f: { uint32_t v = pop(os); decode_modrm(); rm_set(os, v); return; }
    case 0x90: return;
    case 0x98: if (os == 4) AX = (uint32_t)(int32_t)(int16_t)AX; else setr(0, 2, (uint32_t)(int32_t)(int8_t)AX); return;
    case 0x99: if (os == 4) DX = (AX & 0x80000000u) ? 0xffffffffu : 0; else setr(2, 2, (AX & 0x8000) ? 0xffff : 0); return;
    case 0x9a: { uint32_t off = os == 4 ? fetch32() : fetch16(); uint16_t sel = (uint16_t)fetch16(); call_far(sel, off, os); return; }
    case 0x9b: return;
    case 0x9c: push(os, (C.flags & 0x0fd5u) | 0x0002u); return;
    case 0x9d: C.flags = (pop(os) & 0x0fd5u) | 0x0002u; return;
    case 0x9e: C.flags = (C.flags & ~0xd5u) | ((AX >> 8) & 0xd5u); return;
    case 0x9f: setr8(4, (C.flags & 0xd5u) | 2u); return;
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
      int sz = (op & 1) ? os : 1;
      uint32_t off = adsz32 ? fetch32() : fetch16();
      uint32_t lin = C.sbase[seg_ovr >= 0 ? seg_ovr : DS_] + off;
      if (op < 0xa2) setr(0, sz, sz == 1 ? rd8(lin) : sz == 2 ? rd16(lin) : rd32(lin));
      else { if (sz == 1) wr8(lin, AX); else if (sz == 2) wr16(lin, AX); else wr32(lin, AX); }
      return;
    }
    case 0xa4: string_op(0, 1); return;
    case 0xa5: string_op(0, os); return;
    case 0xa6: string_op(1, 1); return;
    case 0xa7: string_op(1, os); return;
    case 0xa8: alu(4, AX, fetch8(), 1); return;
    case 0xa9: alu(4, AX, os == 4 ? fetch32() : fetch16(), os); return;
    case 0xaa: string_op(2, 1); return;
    case 0xab: string_op(2, os); return;
    case 0xac: string_op(3, 1); return;
    case 0xad: string_op(3, os); return;
    case 0xae: string_op(4, 1); return;
    case 0xaf: string_op(4, os); return;
    case 0xc0: case 0xc1: case 0xd0: case 0xd1: case 0xd2: case 0xd3: {
      int sz = (op & 1) ? os : 1;
      decode_modrm();
      uint32_t cnt = (op <= 0xc1) ? fetch8() : (op <= 0xd1) ? 1 : (CX & 0xff);
      rm_set(sz, shift(M.reg, rm_get(sz), cnt, sz));
      return;
    }
    case 0xc2: { uint32_t n = fetch16(); C.ip = pop(os) & 0xffff; SP = (SP & 0xffff0000u) | ((SP + n) & 0xffff); return; }
    case 0xc3: C.ip = pop(os) & 0xffff; return;
    case 0xc4: case 0xc5: {
      decode_modrm();
      uint32_t off = os == 4 ? rd32(M.lin) : rd16(M.lin);
      uint16_t sel = (uint16_t)rd16(M.lin + (uint32_t)os);
      setr(M.reg, os, off);
      c16_setseg(op == 0xc4 ? ES_ : DS_, sel);
      return;
    }
    case 0xc6: decode_modrm(); rm_set(1, fetch8()); return;
    case 0xc7: decode_modrm(); rm_set(os, os == 4 ? fetch32() : fetch16()); return;
    case 0xc8: {
      uint32_t sz = fetch16(), lvl = fetch8() & 31;
      push(os, getr(5, os));
      uint32_t fp = SP & 0xffff;
      for (uint32_t i = 1; i < lvl; i++) { BP = (BP & 0xffff0000u) | ((BP - (uint32_t)os) & 0xffff); push(os, os == 4 ? rd32(C.sbase[SS_] + (BP & 0xffff)) : rd16(C.sbase[SS_] + (BP & 0xffff))); }
      if (lvl) push(os, fp);
      setr(5, 2, fp);
      SP = (SP & 0xffff0000u) | ((SP - sz) & 0xffff);
      return;
    }
    case 0xc9: SP = (SP & 0xffff0000u) | (BP & 0xffff); setr(5, os, pop(os)); return;
    case 0xca: case 0xcb: {
      uint32_t n = op == 0xca ? fetch16() : 0;
      uint32_t off = pop(os);
      uint16_t sel = (uint16_t)pop(os);
      SP = (SP & 0xffff0000u) | ((SP + n) & 0xffff);
      jmp_far(sel, off);
      return;
    }
    case 0xcc: do_int(3); return;
    case 0xcd: do_int((int)fetch8()); return;
    case 0xcf: { uint32_t off = pop(os); uint16_t sel = (uint16_t)pop(os); C.flags = (pop(os) & 0x0fd5u) | 2u; jmp_far(sel, off); return; }
    case 0xd4: { uint32_t b = fetch8(); if (!b) { do_int(0); return; } uint32_t al = AX & 0xff; setr8(4, al / b); setr8(0, al % b); szp(AX & 0xff, 1); return; }
    case 0xd5: { uint32_t b = fetch8(); uint32_t al = ((AX >> 8) & 0xff) * b + (AX & 0xff); setr(0, 2, al & 0xff); szp(al & 0xff, 1); return; }
    case 0xd7: setr8(0, rd8(C.sbase[seg_ovr >= 0 ? seg_ovr : DS_] + ((BX + (AX & 0xff)) & 0xffff))); return;
    case 0xe0: case 0xe1: case 0xe2: {
      int8_t d = (int8_t)fetch8();
      uint32_t c = cnt_get() - 1;
      cnt_set(c);
      c &= adsz32 ? 0xffffffffu : 0xffffu;
      int z = (C.flags & FZF) != 0;
      int go = c != 0 && (op == 0xe2 || (op == 0xe1 && z) || (op == 0xe0 && !z));
      if (go) C.ip = (C.ip + (uint32_t)(int32_t)d) & 0xffff;
      return;
    }
    case 0xe3: { int8_t d = (int8_t)fetch8(); if (!cnt_get()) C.ip = (C.ip + (uint32_t)(int32_t)d) & 0xffff; return; }
    case 0xe4: fetch8(); setr8(0, 0xff); return;
    case 0xe5: fetch8(); setr(0, os, 0xffffffffu); return;
    case 0xe6: case 0xe7: fetch8(); return;
    case 0xec: setr8(0, 0xff); return;
    case 0xed: setr(0, os, 0xffffffffu); return;
    case 0xee: case 0xef: return;
    case 0xe8: { int32_t d = os == 4 ? (int32_t)fetch32() : (int16_t)fetch16(); push(os, C.ip); C.ip = (C.ip + (uint32_t)d) & 0xffff; return; }
    case 0xe9: { int32_t d = os == 4 ? (int32_t)fetch32() : (int16_t)fetch16(); C.ip = (C.ip + (uint32_t)d) & 0xffff; return; }
    case 0xea: { uint32_t off = os == 4 ? fetch32() : fetch16(); uint16_t sel = (uint16_t)fetch16(); jmp_far(sel, off); return; }
    case 0xeb: { int8_t d = (int8_t)fetch8(); C.ip = (C.ip + (uint32_t)(int32_t)d) & 0xffff; return; }
    case 0xf4: lk_fatal("cpu16: hlt at %04x:%04x", C.sreg[CS_], ip_start);
    case 0xf5: C.flags ^= FCF; return;
    case 0xf6: case 0xf7: {
      int sz = (op & 1) ? os : 1;
      decode_modrm();
      switch (M.reg) {
        case 0: case 1: { uint32_t imm = sz == 1 ? fetch8() : sz == 2 ? fetch16() : fetch32(); alu(4, rm_get(sz), imm, sz); return; }
        case 2: rm_set(sz, ~rm_get(sz)); return;
        case 3: { uint32_t v = rm_get(sz); uint32_t r = alu(5, 0, v, sz); rm_set(sz, r); setf(FCF, (v & mask(sz)) != 0); return; }
        default: mul_div(M.reg, sz); return;
      }
    }
    case 0xf8: C.flags &= ~FCF; return;
    case 0xf9: C.flags |= FCF; return;
    case 0xfa: C.flags &= ~FIF; return;
    case 0xfb: C.flags |= FIF; return;
    case 0xfc: C.flags &= ~FDF; return;
    case 0xfd: C.flags |= FDF; return;
    case 0xfe: decode_modrm(); if (M.reg > 1) bad(0xfe); rm_set(1, incdec(rm_get(1), M.reg, 1)); return;
    case 0xff: {
      decode_modrm();
      switch (M.reg) {
        case 0: case 1: rm_set(os, incdec(rm_get(os), M.reg, os)); return;
        case 2: { uint32_t t = rm_get(os); push(os, C.ip); C.ip = t & 0xffff; return; }
        case 3: { uint32_t off = os == 4 ? rd32(M.lin) : rd16(M.lin); uint16_t sel = (uint16_t)rd16(M.lin + (uint32_t)os); call_far(sel, off, os); return; }
        case 4: C.ip = rm_get(os) & 0xffff; return;
        case 5: { uint32_t off = os == 4 ? rd32(M.lin) : rd16(M.lin); uint16_t sel = (uint16_t)rd16(M.lin + (uint32_t)os); jmp_far(sel, off); return; }
        case 6: push(os, rm_get(os)); return;
      }
      bad(0xff);
    }
  }
  if (op >= 0xd8 && op <= 0xdf) lk_fatal("cpu16: FPU instruction at %04x:%04x", C.sreg[CS_], ip_start);
  bad(op);
}

/* run until the far return to (ret_sel:depth) of a c16_call */
static int g_depth;
uint32_t c16_call(uint16_t sel, uint16_t off, uint16_t ds) {
  uint16_t save_cs = C.sreg[CS_];
  uint32_t save_ip = C.ip;
  uint16_t save_ds = C.sreg[DS_], save_es = C.sreg[ES_];
  int d = ++g_depth;
  c16_push16(C16H.ret_sel);
  c16_push16((uint32_t)d);
  c16_setseg(DS_, ds);
  AX = (AX & 0xffff0000u) | ds;
  jmp_far(sel, off);
  while (!(C.sreg[CS_] == C16H.ret_sel && C.ip == (uint32_t)d)) c16_step();
  g_depth--;
  uint32_t r = (AX & 0xffff) | ((DX & 0xffff) << 16);
  c16_setseg(CS_, save_cs);
  C.ip = save_ip;
  c16_setseg(DS_, save_ds);
  c16_setseg(ES_, save_es);
  return r;
}
void c16_reset(void) { memset(&C, 0, sizeof C); g_depth = 0; }
