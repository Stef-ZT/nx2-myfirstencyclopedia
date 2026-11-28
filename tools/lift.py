#!/usr/bin/env python3
"""Static recompiler: the flat 32-bit Win386 image of ACER.EXE -> portable C.

Model (runtime in src/lk_cpu.h):
  * guest memory is one flat block MEM (DS = SS = ES = flat selector, base 0); es/fs/gs overrides add a selector base
  * registers are the global CPU struct R; arithmetic flags are function-local (cf, zf, sf, of, pfb) and pass
    through R only at call/ret boundaries
  * every guest function becomes `void F_xxxxxx(void)`; call pushes the original return address on the guest stack and
    calls the host function, ret pops it (R.ret) and returns; the caller checks R.ret against its own next address
  * indirect calls/jumps go through lk_call(addr) (table of all lifted entries)
  * Win386 cover functions (mov ebx,imm32 ; call far cs:[gate]) become lk_api(...) calls
  * unsupported instructions become lk_trap(addr, "text") so the build never fails on data decoded as code

usage: lift.py out/acer.bin out/acer.json out/covers_named.json out/gen
"""
import capstone, json, struct, sys, os, re, collections
from capstone import x86_const as X

IMG = open(sys.argv[1], 'rb').read()
RELJ = json.load(open(sys.argv[2]))
COVERS = json.load(open(sys.argv[3]))
OUTD = sys.argv[4]
EXTRA = [int(x, 16) for x in open(sys.argv[5]).read().split()] if len(sys.argv) > 5 and os.path.exists(sys.argv[5]) else []

CODE_END = 0x95600          # first string constant; code is below
IMG_LEN = len(IMG)
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
md.detail = True

RELOCS = [r & 0x7fffffff for r in RELJ['relocs'] if r >> 31]
RELSET = set(RELOCS)


def u32(a):
    return struct.unpack('<I', IMG[a:a + 4])[0]


_dcache = {}


def dis(a):
    if a in _dcache:
        return _dcache[a]
    if not (0 <= a < CODE_END):
        _dcache[a] = None
        return None
    i = next(md.disasm(IMG[a:a + 16], a), None)
    _dcache[a] = i
    return i


COVER_AT = {c['start']: c for c in COVERS}
for c in COVERS:
    after = IMG[c['site'] + 12: c['site'] + 15]
    c['conv'] = 1 if after == b'\x0f\xbf\xc0' else 2 if after == b'\x0f\xb7\xc0' else 0
    nm = IMG[c['site'] + 12: c['site'] + 80]
    # lazily resolved DLL functions: dll index byte + name after the cover's ret
    r = IMG.find(b'\xc2', c['site'] + 12, c['site'] + 24) if c['ret'] else IMG.find(b'\xc3', c['site'] + 12, c['site'] + 24)
    c['lazy'] = None
    if r != -1:
        q = r + (3 if c['ret'] else 1)
        while q < r + 8 and IMG[q] in (0, 0x90): q += 1
        if q < len(IMG) and IMG[q] < 10:
            e = IMG.find(b'\0', q + 1, q + 64)
            name = IMG[q + 1:e]
            if e != -1 and len(name) > 2 and all(32 < ch < 127 for ch in name):
                c['lazy'] = (IMG[q], name.decode())
INTNAMES = {4: 'AppendMenu', 5: 'CreateBitmap', 7: 'CreateDIBitmap', 8: 'Escape', 9: 'GetBitmapBits', 0xc: 'GetMessage',
            0xf: 'PeekMessage', 0x13: 'SetDIBitsToDevice', 0x15: 'StretchDIBits', 0x16: 'WinHelp', 0x18: 'AllocAlias16',
            0x34: 'FreeAlias16', 0x1a: 'w386_GrowHeap', 0x23: 'w386_access', 0x24: 'w386_unlink', 0x25: 'w386_errno'}
# functions replaced by host code: name -> (address, ...)
HLE_FUNCS = {0x909da: 'getproc16', 0x8b6d4: 'getproc16', 0x8b748: 'releaseproc16',
             0x79535: 'vtd_time'}  # VTD VxD time through a stack trampoline

# ------------------------------------------------------------------------------------------------ registers
R32 = {X.X86_REG_EAX: 'eax', X.X86_REG_ECX: 'ecx', X.X86_REG_EDX: 'edx', X.X86_REG_EBX: 'ebx',
       X.X86_REG_ESP: 'esp', X.X86_REG_EBP: 'ebp', X.X86_REG_ESI: 'esi', X.X86_REG_EDI: 'edi'}
R16 = {X.X86_REG_AX: 'eax', X.X86_REG_CX: 'ecx', X.X86_REG_DX: 'edx', X.X86_REG_BX: 'ebx',
       X.X86_REG_SP: 'esp', X.X86_REG_BP: 'ebp', X.X86_REG_SI: 'esi', X.X86_REG_DI: 'edi'}
R8L = {X.X86_REG_AL: 'eax', X.X86_REG_CL: 'ecx', X.X86_REG_DL: 'edx', X.X86_REG_BL: 'ebx'}
R8H = {X.X86_REG_AH: 'eax', X.X86_REG_CH: 'ecx', X.X86_REG_DH: 'edx', X.X86_REG_BH: 'ebx'}
SEG = {X.X86_REG_ES: 'es', X.X86_REG_CS: 'cs', X.X86_REG_SS: 'ss', X.X86_REG_DS: 'ds', X.X86_REG_FS: 'fs',
       X.X86_REG_GS: 'gs'}
MASK = {1: '0xffu', 2: '0xffffu', 4: '0xffffffffu'}
CT = {1: 'uint8_t', 2: 'uint16_t', 4: 'uint32_t'}
ST = {1: 'int8_t', 2: 'int16_t', 4: 'int32_t'}
SIGNBIT = {1: '0x80u', 2: '0x8000u', 4: '0x80000000u'}


class Unsupported(Exception):
    pass


class Fn:
    """One function being lifted."""

    def __init__(self, L, entry):
        self.L, self.entry = L, entry
        self.out = []
        self.labels = set()
        self.tmp = 0
        self.terminated = False
        self.seen = {}

    def t(self):
        self.tmp += 1
        return 't%d' % self.tmp

    def e(self, s):
        self.out.append('  ' + s)


SMC = set()
_smcp = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'smc.txt')
if os.path.exists(_smcp):
    for _l in open(_smcp):
        _n, _a = _l.split(); _a = int(_a, 16)
        for _k in range(int(_n) // 8): SMC.add(_a + _k)

class Lifter:
    def __init__(self):
        self.entries = set()
        self.fn_code = {}
        self.unsup = collections.Counter()
        self.jt_fail = []

    # ------------------------------------------------------------------- operands
    # self-modifying code: immediates/displacements the program patches at run time (tools/smc.txt) are read from memory
    def smc_field(self, ins, off, size):
        if not off: return None
        a = ins.address + off
        if any((a + k) in SMC for k in range(size)): return a
        return None

    def disp_str(self, ins, disp):
        a = self.smc_field(ins, ins.disp_offset, ins.disp_size)
        if a is not None and ins.disp_size == 4: return 'M32(0x%xu)' % a
        return '0x%xu' % (disp & 0xffffffff)

    def imm_str(self, op, ins, size):
        mask = {1: 0xff, 2: 0xffff, 4: 0xffffffff}[size]
        a = self.smc_field(ins, ins.imm_offset, ins.imm_size)
        if a is not None:
            isz = ins.imm_size
            raw = 'M%d(0x%xu)' % (isz * 8, a)
            if isz < size: raw = '(uint32_t)(int32_t)(%s)%s' % ({1: 'int8_t', 2: 'int16_t'}[isz], raw)
            return '((%s) & 0x%xu)' % (raw, mask)
        return '0x%xu' % (op.imm & mask)

    def ea(self, op, ins):
        m = op.mem
        parts = []
        if m.base != 0:
            if m.base == X.X86_REG_EIP:
                raise Unsupported('eip-rel')
            if m.base not in R32:
                raise Unsupported('16-bit addressing')
            parts.append('R.' + R32[m.base])
        if m.index != 0:
            if m.index not in R32:
                raise Unsupported('16-bit addressing')
            parts.append('R.%s*%du' % (R32[m.index], m.scale))
        if m.disp or not parts or self.smc_field(ins, ins.disp_offset, ins.disp_size) is not None:
            parts.append(self.disp_str(ins, m.disp))
        e = '(uint32_t)(' + ' + '.join(parts) + ')'
        seg = m.segment
        if seg in (X.X86_REG_ES, X.X86_REG_FS, X.X86_REG_GS):
            e = '(uint32_t)(R.%sb + %s)' % (SEG[seg], e)
        return e

    def rd(self, op, ins, size=None):
        size = size or op.size
        if op.type == X.X86_OP_REG:
            r = op.reg
            if r in R32: return 'R.' + R32[r]
            if r in R16: return '(R.%s & 0xffffu)' % R16[r]
            if r in R8L: return '(R.%s & 0xffu)' % R8L[r]
            if r in R8H: return '((R.%s >> 8) & 0xffu)' % R8H[r]
            if r in SEG: return '(uint32_t)R.' + SEG[r]
            raise Unsupported('reg %s' % ins.reg_name(r))
        if op.type == X.X86_OP_IMM:
            return self.imm_str(op, ins, size)
        if op.type == X.X86_OP_MEM:
            return 'M%d(%s)' % (size * 8, self.ea(op, ins))
        raise Unsupported('op')

    def wr(self, f, op, ins, val, size=None):
        size = size or op.size
        if op.type == X.X86_OP_REG:
            r = op.reg
            if r in R32: f.e('R.%s = (uint32_t)(%s);' % (R32[r], val)); return
            if r in R16: f.e('R.%s = (R.%s & 0xffff0000u) | ((uint32_t)(%s) & 0xffffu);' % (R16[r], R16[r], val)); return
            if r in R8L: f.e('R.%s = (R.%s & 0xffffff00u) | ((uint32_t)(%s) & 0xffu);' % (R8L[r], R8L[r], val)); return
            if r in R8H: f.e('R.%s = (R.%s & 0xffff00ffu) | (((uint32_t)(%s) & 0xffu) << 8);' % (R8H[r], R8H[r], val)); return
            if r in SEG: f.e('lk_setseg(&R.%s, &R.%sb, (uint16_t)(%s));' % (SEG[r], SEG[r], val)); return
            raise Unsupported('wreg')
        if op.type == X.X86_OP_MEM:
            f.e('W%d(%s, %s);' % (size * 8, self.ea(op, ins), val)); return
        raise Unsupported('wr')

    # ------------------------------------------------------------------- flags helpers
    def flags_logic(self, f, res, size):
        f.e('cf = 0; of = 0; zf = (%s) == 0; sf = ((%s) & %s) != 0; pfb = (uint8_t)(%s);' % (res, res, SIGNBIT[size], res))

    def flags_szp(self, f, res, size):
        f.e('zf = (%s) == 0; sf = ((%s) & %s) != 0; pfb = (uint8_t)(%s);' % (res, res, SIGNBIT[size], res))

    def cond(self, cc):
        return {
            'o': 'of', 'no': '!of', 'b': 'cf', 'ae': '!cf', 'e': 'zf', 'ne': '!zf', 'be': '(cf || zf)', 'a': '(!cf && !zf)',
            's': 'sf', 'ns': '!sf', 'p': 'lk_parity(pfb)', 'np': '!lk_parity(pfb)', 'l': '(sf != of)', 'ge': '(sf == of)',
            'le': '(zf || sf != of)', 'g': '(!zf && sf == of)'}[cc]

    # ------------------------------------------------------------------- control-flow discovery
    def succ(self, ins):
        """(fallthrough?, [direct targets], kind)"""
        m = ins.mnemonic
        nxt = ins.address + ins.size
        ops = ins.operands
        if m == 'jmp':
            if ops[0].type == X.X86_OP_IMM:
                return False, [ops[0].imm & 0xffffffff], 'jmp'
            return False, [], 'ijmp'
        if m.startswith('j') or m.startswith('loop'):
            if ops and ops[0].type == X.X86_OP_IMM:
                return True, [ops[0].imm & 0xffffffff], 'jcc'
        if m == 'call':
            return True, [], 'call'
        if m in ('ret', 'retf', 'iretd', 'iret', 'hlt', 'ud2'):
            return False, [], 'ret'
        return True, [], ''

    def jump_table(self, ins):
        """jmp dword ptr [reg*4 + table] -> list of targets (bounded by relocations / code range)."""
        op = ins.operands[0]
        if op.type != X.X86_OP_MEM or op.mem.index == 0 or op.mem.scale != 4 or op.mem.base != 0:
            return None
        tab = op.mem.disp & 0xffffffff
        out = []
        a = tab
        while a in RELSET and len(out) < 1024:
            v = u32(a)
            if not (0 <= v < CODE_END):
                break
            out.append(v)
            a += 4
        return tab, out

    def body(self, entry):
        """Collect the instructions of the function at entry (intra-procedural closure)."""
        seen = {}
        work = [entry]
        tables = {}
        while work:
            a = work.pop()
            while a not in seen:
                if a != entry and a in self.entries:
                    break                       # tail-call into another function
                ins = dis(a)
                if ins is None:
                    seen[a] = None
                    break
                seen[a] = ins
                ft, tg, kind = self.succ(ins)
                if kind == 'ijmp':
                    jt = self.jump_table(ins)
                    if jt:
                        tables[a] = jt
                        for t in jt[1]:
                            if t not in self.entries:
                                work.append(t)
                for t in tg:
                    if 0 <= t < CODE_END and (t == entry or t not in self.entries):
                        work.append(t)
                if not ft:
                    break
                a = ins.address + ins.size
        return seen, tables

    def discover(self, roots):
        self.entries = set(roots)
        work = list(roots)
        done = set()
        while work:
            e = work.pop()
            if e in done:
                continue
            done.add(e)
            if e in COVER_AT or e in HLE_FUNCS:
                continue
            seen, tables = self.body(e)
            for a, ins in seen.items():
                if ins is None:
                    continue
                if ins.mnemonic == 'call' and ins.operands[0].type == X.X86_OP_IMM:
                    t = ins.operands[0].imm & 0xffffffff
                    if 0 <= t < CODE_END and t not in self.entries:
                        self.entries.add(t); work.append(t)
                if ins.mnemonic == 'jmp' and ins.operands[0].type == X.X86_OP_IMM:
                    pass
        # second pass: jumps that land on entries are tail calls; nothing else to add
        return self.entries

    # ------------------------------------------------------------------- lifting
    def lift_fn(self, entry):
        f = Fn(self, entry)
        if entry in HLE_FUNCS:
            f.e('{ int n_ = lk_hle_%s(); R.ret = POP32(); R.esp += n_; }' % HLE_FUNCS[entry])
            return f
        if entry in COVER_AT:
            c = COVER_AT[entry]
            f.e('lk_api(0x%x, 0x%x, %d, 0x%x, %d);' % (c['hi'], c['lo'], c['ret'], entry, c['conv']))
            f.e('R.ret = POP32(); R.esp += %d;' % c['ret'])
            return f
        seen, tables = self.body(entry)
        addrs = sorted(a for a in seen if seen[a] is not None)
        # labels: every jump target inside the body
        targets = set([entry])
        for a in addrs:
            ins = seen[a]
            ft, tg, kind = self.succ(ins)
            for t in tg:
                targets.add(t)
            if a in tables:
                targets.update(tables[a][1])
        f.labels = targets
        f.seen = seen
        prev_end = None
        if addrs and addrs[0] != entry:
            f.e('goto L_%x;' % entry)
            f.terminated = True
        for a in addrs:
            ins = seen[a]
            if prev_end is not None and prev_end != a and not f.terminated:
                self.emit_goto(f, prev_end)
            f.out.append('L_%x:;' % a)
            f.terminated = False
            try:
                self.lift_ins(f, ins, tables.get(a))
            except Unsupported as ex:
                self.unsup[ins.mnemonic] += 1
                f.e('lk_trap(0x%x, "%s %s");' % (a, ins.mnemonic, ins.op_str.replace('"', "'")))
                f.terminated = True
            prev_end = a + ins.size
            ft, tg, kind = self.succ(ins)
            if not ft:
                f.terminated = True
            elif not f.terminated and seen.get(prev_end) is None:
                self.emit_goto(f, prev_end)
        if not f.terminated and prev_end is not None:
            self.emit_goto(f, prev_end)
        return f

    def emit_goto(self, f, t):
        if t in f.seen and f.seen[t] is not None and (t == f.entry or t not in self.entries):
            f.e('goto L_%x;' % t)
        elif t in self.entries:
            f.e('F_%x(); return;  /* tail */' % t)
        else:
            f.e('lk_jmp(0x%xu); return;' % t)
        f.terminated = True

    def lift_ins(self, f, ins, jtab):
        m = ins.mnemonic
        ops = ins.operands
        a = ins.address
        nxt = a + ins.size
        pre = ins.prefix
        rawpre = set()
        for b in bytes(ins.bytes):
            if b in (0xf2, 0xf3, 0x26, 0x2e, 0x36, 0x3e, 0x64, 0x65, 0x66, 0x67, 0xf0):
                rawpre.add(b)
            else:
                break
        rep = pre[0] in (0xf3, 0xf2) or 0xf2 in rawpre or 0xf3 in rawpre
        repne = pre[0] == 0xf2 or (0xf2 in rawpre and 0xf3 not in rawpre)

        def binop(opch, kind):
            d, s = ops
            sz = d.size
            A, B = self.rd(d, ins), self.rd(s, ins, sz)
            if s.type == X.X86_OP_IMM:
                B = self.imm_str(s, ins, sz)
            ta, tb, tr = f.t(), f.t(), f.t()
            f.e('{ uint32_t %s = %s, %s = %s, %s;' % (ta, A, tb, B, tr))
            msk = MASK[sz]
            if kind == 'add':
                f.e('  %s = (%s + %s) & %s; cf = %s < %s; of = (~(%s ^ %s) & (%s ^ %s) & %s) != 0;' % (tr, ta, tb, msk, tr, ta, ta, tb, ta, tr, SIGNBIT[sz]))
            elif kind == 'adc':
                f.e('  uint32_t c_ = cf; %s = (%s + %s + c_) & %s; cf = c_ ? %s <= %s : %s < %s; of = (~(%s ^ %s) & (%s ^ %s) & %s) != 0;' % (tr, ta, tb, msk, tr, ta, tr, ta, ta, tb, ta, tr, SIGNBIT[sz]))
            elif kind in ('sub', 'cmp'):
                f.e('  %s = (%s - %s) & %s; cf = %s < %s; of = ((%s ^ %s) & (%s ^ %s) & %s) != 0;' % (tr, ta, tb, msk, ta, tb, ta, tb, ta, tr, SIGNBIT[sz]))
            elif kind == 'sbb':
                f.e('  uint32_t c_ = cf; %s = (%s - %s - c_) & %s; cf = c_ ? %s <= %s : %s < %s; of = ((%s ^ %s) & (%s ^ %s) & %s) != 0;' % (tr, ta, tb, msk, ta, tb, ta, tb, ta, tb, ta, tr, SIGNBIT[sz]))
            elif kind in ('and', 'test'):
                f.e('  %s = %s & %s; cf = 0; of = 0;' % (tr, ta, tb))
            elif kind == 'or':
                f.e('  %s = %s | %s; cf = 0; of = 0;' % (tr, ta, tb))
            elif kind == 'xor':
                f.e('  %s = (%s ^ %s) & %s; cf = 0; of = 0;' % (tr, ta, tb, msk))
            f.e('  zf = %s == 0; sf = (%s & %s) != 0; pfb = (uint8_t)%s;' % (tr, tr, SIGNBIT[sz], tr))
            if kind not in ('cmp', 'test'):
                self.wr(f, d, ins, tr)
            f.e('}')

        if m in ('add', 'adc', 'sub', 'sbb', 'and', 'or', 'xor', 'cmp', 'test'):
            # xor r,r fast path
            if m == 'xor' and ops[0].type == X.X86_OP_REG and ops[1].type == X.X86_OP_REG and ops[0].reg == ops[1].reg:
                self.wr(f, ops[0], ins, '0')
                f.e('cf = 0; of = 0; zf = 1; sf = 0; pfb = 0;')
                return
            binop(m, m)
            return
        if m == 'mov':
            d, s = ops
            if d.type == X.X86_OP_REG and d.reg in SEG:
                self.wr(f, d, ins, self.rd(s, ins, 2)); return
            if s.type == X.X86_OP_REG and s.reg in SEG:
                v = '(uint32_t)R.' + SEG[s.reg]
                if d.type == X.X86_OP_MEM:
                    self.wr(f, d, ins, v, 2)
                else:
                    # mov r32, sreg zero-extends on 386+ (P6: upper undefined; Watcom masks)
                    self.wr(f, d, ins, v, d.size)
                return
            self.wr(f, d, ins, self.rd(s, ins, d.size)); return
        if m in ('movzx', 'movsx'):
            d, s = ops
            v = self.rd(s, ins)
            if m == 'movsx':
                v = '(uint32_t)(int32_t)(%s)(%s)' % (ST[s.size], v)
            self.wr(f, d, ins, v); return
        if m == 'lea':
            d, s = ops
            mm = s.mem
            parts = []
            if (mm.base and mm.base not in R32) or (mm.index and mm.index not in R32): raise Unsupported('lea16')
            if mm.base: parts.append('R.' + R32[mm.base])
            if mm.index: parts.append('R.%s*%du' % (R32[mm.index], mm.scale))
            if mm.disp or not parts or self.smc_field(ins, ins.disp_offset, ins.disp_size) is not None: parts.append(self.disp_str(ins, mm.disp))
            self.wr(f, d, ins, '(uint32_t)(%s)' % ' + '.join(parts)); return
        if m in ('inc', 'dec'):
            d = ops[0]; sz = d.size; tr = f.t(); ta = f.t()
            f.e('{ uint32_t %s = %s, %s = (%s %s 1u) & %s;' % (ta, self.rd(d, ins), tr, ta, '+' if m == 'inc' else '-', MASK[sz]))
            if m == 'inc':
                f.e('  of = %s == %s;' % (tr, SIGNBIT[sz]))
            else:
                f.e('  of = %s == %s;' % (ta, SIGNBIT[sz]))
            f.e('  zf = %s == 0; sf = (%s & %s) != 0; pfb = (uint8_t)%s;' % (tr, tr, SIGNBIT[sz], tr))
            self.wr(f, d, ins, tr); f.e('}'); return
        if m == 'neg':
            d = ops[0]; sz = d.size; ta, tr = f.t(), f.t()
            f.e('{ uint32_t %s = %s, %s = (0u - %s) & %s; cf = %s != 0; of = %s == %s;' % (ta, self.rd(d, ins), tr, ta, MASK[sz], ta, ta, SIGNBIT[sz]))
            f.e('  zf = %s == 0; sf = (%s & %s) != 0; pfb = (uint8_t)%s;' % (tr, tr, SIGNBIT[sz], tr))
            self.wr(f, d, ins, tr); f.e('}'); return
        if m == 'not':
            d = ops[0]
            self.wr(f, d, ins, '~%s' % self.rd(d, ins)); return
        if m in ('shl', 'sal', 'shr', 'sar', 'rol', 'ror', 'rcl', 'rcr'):
            d = ops[0]; sz = d.size; bits = sz * 8
            cnt = self.rd(ops[1], ins, 1) if len(ops) > 1 else '1u'
            ta, tc, tr = f.t(), f.t(), f.t()
            f.e('{ uint32_t %s = %s, %s = (%s) & 31u, %s;' % (ta, self.rd(d, ins), tc, cnt, tr))
            f.e('  if (%s) {' % tc)
            if m in ('shl', 'sal'):
                f.e('    %s = (uint32_t)((uint64_t)%s << %s) & %s; cf = %s <= %d ? (%s >> (%d - %s)) & 1u : 0;' % (tr, ta, tc, MASK[sz], tc, bits, ta, bits, tc))
                f.e('    of = (((%s & %s) != 0) ^ cf);' % (tr, SIGNBIT[sz]))
            elif m == 'shr':
                f.e('    %s = (uint32_t)((uint64_t)%s >> %s); cf = (%s >> (%s - 1)) & 1u; of = (%s & %s) != 0;' % (tr, ta, tc, ta, tc, ta, SIGNBIT[sz]))
            elif m == 'sar':
                f.e('    int32_t s_ = (int32_t)(%s)%s; %s = (uint32_t)(s_ >> (%s > %d ? %d : %s)) & %s; cf = (uint32_t)(s_ >> ((%s > %d ? %d : %s) - 1)) & 1u; of = 0;' % (ST[sz], ta, tr, tc, bits - 1, bits - 1, tc, MASK[sz], tc, bits, bits, tc))
            elif m == 'rol':
                f.e('    uint32_t k_ = %s %% %d; %s = k_ ? ((%s << k_) | (%s >> (%d - k_))) & %s : %s; cf = %s & 1u; of = ((%s & %s) != 0) ^ cf;' % (tc, bits, tr, ta, ta, bits, MASK[sz], ta, tr, tr, SIGNBIT[sz]))
            elif m == 'ror':
                f.e('    uint32_t k_ = %s %% %d; %s = k_ ? ((%s >> k_) | (%s << (%d - k_))) & %s : %s; cf = (%s & %s) != 0; of = ((%s ^ (%s << 1)) & %s) != 0;' % (tc, bits, tr, ta, ta, bits, MASK[sz], ta, tr, SIGNBIT[sz], tr, tr, SIGNBIT[sz]))
            elif m in ('rcl', 'rcr'):
                f.e('    uint64_t v_ = %s; uint32_t k_ = %s %% %d;' % (ta, tc, bits + 1))
                if m == 'rcl':
                    f.e('    for (uint32_t i_ = 0; i_ < k_; i_++) { uint32_t nc_ = (uint32_t)(v_ >> %d) & 1u; v_ = ((v_ << 1) | cf) & %s; cf = nc_; }' % (bits - 1, MASK[sz]))
                    f.e('    %s = (uint32_t)v_; of = ((%s & %s) != 0) ^ cf;' % (tr, tr, SIGNBIT[sz]))
                else:
                    f.e('    for (uint32_t i_ = 0; i_ < k_; i_++) { uint32_t nc_ = (uint32_t)v_ & 1u; v_ = (v_ >> 1) | ((uint64_t)cf << %d); cf = nc_; }' % (bits - 1))
                    f.e('    %s = (uint32_t)v_; of = ((%s ^ (%s << 1)) & %s) != 0;' % (tr, tr, tr, SIGNBIT[sz]))
            if m in ('shl', 'sal', 'shr', 'sar'):
                f.e('    zf = %s == 0; sf = (%s & %s) != 0; pfb = (uint8_t)%s;' % (tr, tr, SIGNBIT[sz], tr))
            self.wr(f, d, ins, tr)
            f.e('  } }')
            return
        if m in ('shld', 'shrd'):
            d, s, c = ops; sz = d.size
            if sz != 4: raise Unsupported('shld16')
            ta, tb, tc, tr = f.t(), f.t(), f.t(), f.t()
            f.e('{ uint32_t %s = %s, %s = %s, %s = (%s) & 31u, %s;' % (ta, self.rd(d, ins), tb, self.rd(s, ins), tc, self.rd(c, ins, 1), tr))
            f.e('  if (%s) {' % tc)
            if m == 'shld':
                f.e('    %s = (%s << %s) | (%s >> (32 - %s)); cf = (%s >> (32 - %s)) & 1u;' % (tr, ta, tc, tb, tc, ta, tc))
            else:
                f.e('    %s = (%s >> %s) | (%s << (32 - %s)); cf = (%s >> (%s - 1)) & 1u;' % (tr, ta, tc, tb, tc, ta, tc))
            f.e('    of = ((%s ^ %s) & 0x80000000u) != 0; zf = %s == 0; sf = %s >> 31; pfb = (uint8_t)%s;' % (tr, ta, tr, tr, tr))
            self.wr(f, d, ins, tr)
            f.e('  } }'); return
        if m in ('mul', 'imul') and len(ops) == 1:
            s = ops[0]; sz = s.size; v = self.rd(s, ins)
            if sz == 4:
                if m == 'mul':
                    f.e('{ uint64_t r_ = (uint64_t)R.eax * (uint64_t)(%s); R.eax = (uint32_t)r_; R.edx = (uint32_t)(r_ >> 32); cf = of = R.edx != 0; }' % v)
                else:
                    f.e('{ int64_t r_ = (int64_t)(int32_t)R.eax * (int64_t)(int32_t)(%s); R.eax = (uint32_t)r_; R.edx = (uint32_t)((uint64_t)r_ >> 32); cf = of = r_ != (int64_t)(int32_t)r_; }' % v)
            elif sz == 2:
                if m == 'mul':
                    f.e('{ uint32_t r_ = (R.eax & 0xffffu) * (uint32_t)(%s); R.eax = (R.eax & 0xffff0000u) | (r_ & 0xffffu); R.edx = (R.edx & 0xffff0000u) | (r_ >> 16); cf = of = (r_ >> 16) != 0; }' % v)
                else:
                    f.e('{ int32_t r_ = (int32_t)(int16_t)R.eax * (int32_t)(int16_t)(%s); R.eax = (R.eax & 0xffff0000u) | ((uint32_t)r_ & 0xffffu); R.edx = (R.edx & 0xffff0000u) | (((uint32_t)r_ >> 16) & 0xffffu); cf = of = r_ != (int16_t)r_; }' % v)
            else:
                if m == 'mul':
                    f.e('{ uint32_t r_ = (R.eax & 0xffu) * (uint32_t)(%s); R.eax = (R.eax & 0xffff0000u) | (r_ & 0xffffu); cf = of = (r_ >> 8) != 0; }' % v)
                else:
                    f.e('{ int32_t r_ = (int32_t)(int8_t)R.eax * (int32_t)(int8_t)(%s); R.eax = (R.eax & 0xffff0000u) | ((uint32_t)r_ & 0xffffu); cf = of = r_ != (int8_t)r_; }' % v)
            return
        if m == 'imul':
            if len(ops) == 2:
                d, s = ops; A, B = self.rd(d, ins), self.rd(s, ins)
            else:
                d, s, c = ops; A, B = self.rd(s, ins), '0x%xu' % (c.imm & 0xffffffff)
            sz = d.size
            if sz == 4:
                f.e('{ int64_t r_ = (int64_t)(int32_t)(%s) * (int64_t)(int32_t)(%s); cf = of = r_ != (int64_t)(int32_t)r_;' % (A, B))
            else:
                f.e('{ int32_t r_ = (int32_t)(int16_t)(%s) * (int32_t)(int16_t)(%s); cf = of = r_ != (int16_t)r_;' % (A, B))
            self.wr(f, d, ins, '(uint32_t)r_'); f.e('}'); return
        if m in ('div', 'idiv'):
            s = ops[0]; sz = s.size; v = self.rd(s, ins)
            if sz == 4:
                if m == 'div':
                    f.e('{ uint32_t d_ = %s; if (!d_) lk_divzero(0x%x); uint64_t n_ = ((uint64_t)R.edx << 32) | R.eax; R.eax = (uint32_t)(n_ / d_); R.edx = (uint32_t)(n_ %% d_); }' % (v, a))
                else:
                    f.e('{ int32_t d_ = (int32_t)%s; if (!d_) lk_divzero(0x%x); int64_t n_ = (int64_t)(((uint64_t)R.edx << 32) | R.eax); R.eax = (uint32_t)(int32_t)(n_ / d_); R.edx = (uint32_t)(int32_t)(n_ %% d_); }' % (v, a))
            elif sz == 2:
                if m == 'div':
                    f.e('{ uint32_t d_ = %s; if (!d_) lk_divzero(0x%x); uint32_t n_ = ((R.edx & 0xffffu) << 16) | (R.eax & 0xffffu); R.eax = (R.eax & 0xffff0000u) | ((n_ / d_) & 0xffffu); R.edx = (R.edx & 0xffff0000u) | (n_ %% d_); }' % (v, a))
                else:
                    f.e('{ int32_t d_ = (int16_t)%s; if (!d_) lk_divzero(0x%x); int32_t n_ = (int32_t)(((R.edx & 0xffffu) << 16) | (R.eax & 0xffffu)); R.eax = (R.eax & 0xffff0000u) | ((uint32_t)(n_ / d_) & 0xffffu); R.edx = (R.edx & 0xffff0000u) | ((uint32_t)(n_ %% d_) & 0xffffu); }' % (v, a))
            else:
                if m == 'div':
                    f.e('{ uint32_t d_ = %s; if (!d_) lk_divzero(0x%x); uint32_t n_ = R.eax & 0xffffu; R.eax = (R.eax & 0xffff0000u) | ((n_ %% d_) << 8) | ((n_ / d_) & 0xffu); }' % (v, a))
                else:
                    f.e('{ int32_t d_ = (int8_t)%s; if (!d_) lk_divzero(0x%x); int32_t n_ = (int16_t)R.eax; R.eax = (R.eax & 0xffff0000u) | (((uint32_t)(n_ %% d_) & 0xffu) << 8) | ((uint32_t)(n_ / d_) & 0xffu); }' % (v, a))
            return
        if m == 'push':
            s = ops[0]
            if s.type == X.X86_OP_REG and s.reg in SEG:
                f.e('PUSH32((uint32_t)R.%s);' % SEG[s.reg]); return
            if s.size == 2:
                f.e('PUSH16(%s);' % self.rd(s, ins)); return
            if s.type == X.X86_OP_IMM:
                f.e('PUSH32(0x%xu);' % (s.imm & 0xffffffff)); return
            if s.type == X.X86_OP_REG and s.reg == X.X86_REG_ESP:
                f.e('{ uint32_t v_ = R.esp; PUSH32(v_); }'); return
            f.e('{ uint32_t v_ = %s; PUSH32(v_); }' % self.rd(s, ins)); return
        if m == 'pop':
            d = ops[0]
            if d.type == X.X86_OP_REG and d.reg in SEG:
                f.e('{ uint32_t v_ = POP32(); lk_setseg(&R.%s, &R.%sb, (uint16_t)v_); }' % (SEG[d.reg], SEG[d.reg])); return
            if d.size == 2:
                f.e('{ uint32_t v_ = POP16();' % ()); self.wr(f, d, ins, 'v_'); f.e('}'); return
            f.e('{ uint32_t v_ = POP32();'); self.wr(f, d, ins, 'v_'); f.e('}'); return
        if m in ('pushal', 'pushad'):
            f.e('{ uint32_t s_ = R.esp; PUSH32(R.eax); PUSH32(R.ecx); PUSH32(R.edx); PUSH32(R.ebx); PUSH32(s_); PUSH32(R.ebp); PUSH32(R.esi); PUSH32(R.edi); }'); return
        if m in ('popal', 'popad'):
            f.e('R.edi = POP32(); R.esi = POP32(); R.ebp = POP32(); R.esp += 4; R.ebx = POP32(); R.edx = POP32(); R.ecx = POP32(); R.eax = POP32();'); return
        if m in ('pushfd', 'pushf'):
            f.e('PUSH%d(lk_getflags(cf, zf, sf, of, pfb));' % (32 if m == 'pushfd' else 16)); return
        if m in ('popfd', 'popf'):
            f.e('{ uint32_t v_ = POP%d(); cf = v_ & 1; pfb = (v_ & 4) ? 0 : 1; zf = (v_ >> 6) & 1; sf = (v_ >> 7) & 1; of = (v_ >> 11) & 1; R.df = (v_ >> 10) & 1; }' % (32 if m == 'popfd' else 16)); return
        if m == 'lahf':
            f.e('R.eax = (R.eax & 0xffff00ffu) | ((lk_getflags(cf, zf, sf, of, pfb) & 0xffu) << 8);'); return
        if m == 'sahf':
            f.e('{ uint32_t v_ = (R.eax >> 8) & 0xffu; cf = v_ & 1; pfb = (v_ & 4) ? 0 : 1; zf = (v_ >> 6) & 1; sf = (v_ >> 7) & 1; }'); return
        if m == 'leave':
            f.e('R.esp = R.ebp; R.ebp = POP32();'); return
        if m == 'enter':
            sz = ops[0].imm; lvl = ops[1].imm
            if lvl != 0: raise Unsupported('enter lvl')
            f.e('PUSH32(R.ebp); R.ebp = R.esp; R.esp -= %du;' % sz); return
        if m == 'xchg':
            d, s = ops
            ta = f.t()
            f.e('{ uint32_t %s = %s;' % (ta, self.rd(d, ins)))
            self.wr(f, d, ins, self.rd(s, ins))
            self.wr(f, s, ins, ta)
            f.e('}'); return
        if m == 'cdq': f.e('R.edx = (R.eax & 0x80000000u) ? 0xffffffffu : 0u;'); return
        if m == 'cwd': f.e('R.edx = (R.edx & 0xffff0000u) | ((R.eax & 0x8000u) ? 0xffffu : 0u);'); return
        if m == 'cwde': f.e('R.eax = (uint32_t)(int32_t)(int16_t)R.eax;'); return
        if m == 'cbw': f.e('R.eax = (R.eax & 0xffff0000u) | ((uint32_t)(int16_t)(int8_t)R.eax & 0xffffu);'); return
        if m == 'bswap':
            r = R32[ops[0].reg]; f.e('R.%s = __builtin_bswap32(R.%s);' % (r, r)); return
        if m in ('bt', 'bts', 'btr', 'btc'):
            d, s = ops
            if d.type == X.X86_OP_MEM and s.type == X.X86_OP_REG: raise Unsupported('bt mem,reg')
            bits = d.size * 8
            f.e('{ uint32_t v_ = %s, b_ = (%s) %% %du; cf = (v_ >> b_) & 1u;' % (self.rd(d, ins), self.rd(s, ins), bits))
            if m != 'bt':
                op = {'bts': 'v_ | (1u << b_)', 'btr': 'v_ & ~(1u << b_)', 'btc': 'v_ ^ (1u << b_)'}[m]
                self.wr(f, d, ins, op)
            f.e('}'); return
        if m in ('bsf', 'bsr'):
            d, s = ops
            f.e('{ uint32_t v_ = %s; zf = v_ == 0; if (v_) {' % self.rd(s, ins))
            self.wr(f, d, ins, '__builtin_ctz(v_)' if m == 'bsf' else '(31 - __builtin_clz(v_))')
            f.e('} }'); return
        if m.startswith('set'):
            cc = m[3:]
            cc = {'nae': 'b', 'nb': 'ae', 'z': 'e', 'nz': 'ne', 'na': 'be', 'nbe': 'a', 'pe': 'p', 'po': 'np', 'nge': 'l',
                  'nl': 'ge', 'ng': 'le', 'nle': 'g', 'c': 'b', 'nc': 'ae'}.get(cc, cc)
            self.wr(f, ops[0], ins, '(%s) ? 1u : 0u' % self.cond(cc)); return
        if m.startswith('cmov'):
            cc = m[4:]
            f.e('if (%s) {' % self.cond(cc)); self.wr(f, ops[0], ins, self.rd(ops[1], ins)); f.e('}'); return
        if m in ('clc', 'stc', 'cmc', 'cld', 'std'):
            f.e({'clc': 'cf = 0;', 'stc': 'cf = 1;', 'cmc': 'cf = !cf;', 'cld': 'R.df = 0;', 'std': 'R.df = 1;'}[m]); return
        if m in ('nop', 'wait', 'fwait', 'cli', 'sti'):
            return
        if m == 'xlatb':
            f.e('R.eax = (R.eax & 0xffffff00u) | M8(R.ebx + (R.eax & 0xffu));'); return
        if m in ('les', 'lfs', 'lgs', 'lds', 'lss'):
            d, s = ops
            sg = m[1:3]
            if sg == 'ds' or sg == 'ss':
                raise Unsupported(m)
            ea = self.ea(s, ins)
            ta = f.t()
            f.e('{ uint32_t %s = %s;' % (ta, ea))
            self.wr(f, d, ins, 'M32(%s)' % ta)
            f.e('  lk_setseg(&R.%s, &R.%sb, M16(%s + 4)); }' % (sg, sg, ta)); return
        # ---- string ops
        sm = re.match(r'^(rep |repe |repne |repz |repnz )?(movs|stos|lods|cmps|scas)([bwd])$', m)
        if sm:
            kind = sm.group(2); sz = {'b': 1, 'w': 2, 'd': 4}[sm.group(3)]
            seg_src = 'ds'
            if ins.operands:
                for o in ins.operands:
                    if o.type == X.X86_OP_MEM and o.mem.base in (X.X86_REG_ESI,) and o.mem.segment in (X.X86_REG_ES, X.X86_REG_FS, X.X86_REG_GS):
                        seg_src = SEG[o.mem.segment]
            src = 'R.esi' if seg_src == 'ds' else '(R.%sb + R.esi)' % seg_src
            dst = '(R.esb + R.edi)'
            step = 'R.df ? -%d : %d' % (sz, sz)
            bits = sz * 8
            hasrep = sm.group(1) is not None or rep   # capstone drops f2 on movs/stos/lods ("repne movsd" = rep)
            if kind in ('movs', 'stos', 'lods'):
                body = {'movs': 'W%d(%s, M%d(%s)); R.esi += st_; R.edi += st_;' % (bits, dst, bits, src),
                        'stos': 'W%d(%s, R.eax); R.edi += st_;' % (bits, dst),
                        'lods': ('R.eax = (R.eax & ~%s) | M%d(%s); R.esi += st_;' % (MASK[sz], bits, src)) if sz < 4 else 'R.eax = M32(%s); R.esi += st_;' % src}[kind]
                if hasrep:
                    if kind == 'movs' and sz == 1:
                        f.e('lk_rep_movsb(%s);' % ('0' if seg_src == 'ds' else 'R.%sb' % seg_src)); return
                    if kind == 'movs' and sz == 4:
                        f.e('lk_rep_movsd(%s);' % ('0' if seg_src == 'ds' else 'R.%sb' % seg_src)); return
                    if kind == 'stos' and sz == 1:
                        f.e('lk_rep_stosb();'); return
                    if kind == 'stos' and sz == 4:
                        f.e('lk_rep_stosd();'); return
                    f.e('{ int32_t st_ = %s; while (R.ecx) { %s R.ecx--; } }' % (step, body))
                else:
                    f.e('{ int32_t st_ = %s; %s }' % (step, body))
                return
            # cmps / scas
            if kind == 'cmps':
                cmpx = 'uint32_t a_ = M%d(%s), b_ = M%d(%s); R.esi += st_; R.edi += st_;' % (bits, src, bits, dst)
            else:
                cmpx = 'uint32_t a_ = R.eax & %s, b_ = M%d(%s); R.edi += st_;' % (MASK[sz], bits, dst)
            fl = 'uint32_t r_ = (a_ - b_) & %s; cf = a_ < b_; of = ((a_ ^ b_) & (a_ ^ r_) & %s) != 0; zf = r_ == 0; sf = (r_ & %s) != 0; pfb = (uint8_t)r_;' % (MASK[sz], SIGNBIT[sz], SIGNBIT[sz])
            if hasrep:
                cond = 'zf' if repne else '!zf'
                f.e('{ int32_t st_ = %s; while (R.ecx) { %s %s R.ecx--; if (%s) break; } }' % (step, cmpx, fl, cond))
            else:
                f.e('{ int32_t st_ = %s; %s %s }' % (step, cmpx, fl))
            return
        # ---- control flow
        if m == 'jmp':
            if ops[0].type == X.X86_OP_IMM:
                self.emit_goto(f, ops[0].imm & 0xffffffff); return
            if ops[0].type == X.X86_OP_MEM and ops[0].mem.segment == X.X86_REG_INVALID and False:
                pass
            if ins.bytes[0] == 0xff and (ins.bytes[1] >> 3) & 7 == 5:
                raise Unsupported('ljmp')
            v = self.rd(ops[0], ins, 4)
            if jtab:
                tab, tg = jtab
                f.e('switch (%s) {' % v)
                for t in sorted(set(tg)):
                    if t in f.seen and f.seen[t] is not None and (t == f.entry or t not in self.entries):
                        f.e('  case 0x%xu: goto L_%x;' % (t, t))
                f.e('  default: lk_jmp(%s); return; }' % v)
            else:
                f.e('lk_jmp(%s); return;' % v)
            f.terminated = True
            return
        if m.startswith('j') and ops and ops[0].type == X.X86_OP_IMM:
            t = ops[0].imm & 0xffffffff
            cc = m[1:]
            if m == 'jecxz':
                c = 'R.ecx == 0'
            elif m == 'jcxz':
                c = '(R.ecx & 0xffffu) == 0'
            else:
                cc = {'nae': 'b', 'nb': 'ae', 'z': 'e', 'nz': 'ne', 'na': 'be', 'nbe': 'a', 'pe': 'p', 'po': 'np', 'nge': 'l',
                      'nl': 'ge', 'ng': 'le', 'nle': 'g', 'c': 'b', 'nc': 'ae'}.get(cc, cc)
                c = self.cond(cc)
            f.e('if (%s) {' % c)
            self.emit_goto(f, t)
            f.e('}')
            f.terminated = False
            return
        if m in ('loop', 'loope', 'loopne'):
            t = ops[0].imm & 0xffffffff
            c = {'loop': 'R.ecx', 'loope': 'R.ecx && zf', 'loopne': 'R.ecx && !zf'}[m]
            f.e('R.ecx--; if (%s) {' % c); self.emit_goto(f, t); f.e('}'); f.terminated = False; return
        if m == 'call':
            o = ops[0]
            if ins.bytes[0] == 0x9a or (ins.bytes[0] == 0xff and ((ins.bytes[1] >> 3) & 7) == 3) or \
               (ins.bytes[0] in (0x2e, 0x26, 0x3e, 0x64, 0x65) and ins.bytes[1] == 0xff and ((ins.bytes[2] >> 3) & 7) == 3):
                # far call: only the Win386 gates are expected
                f.e('lk_flags_out(cf, zf, sf, of, pfb); lk_farcall(0x%x, 0x%xu); lk_flags_in(&cf, &zf, &sf, &of, &pfb);' % (a, nxt))
                return
            f.e('lk_flags_out(cf, zf, sf, of, pfb);')
            if o.type == X.X86_OP_IMM:
                f.e('PUSH32(0x%xu);' % nxt)
                f.e('LK_CTRACE(0x%xu);' % (o.imm & 0xffffffff))
                t = o.imm & 0xffffffff
                if t in self.entries:
                    f.e('F_%x();' % t)
                else:
                    f.e('lk_call(0x%xu);' % t)
            else:
                # the target operand is read before the return address is pushed (it may be esp-relative)
                f.e('{ uint32_t t_ = %s; PUSH32(0x%xu); LK_CTRACE(t_); lk_call(t_); }' % (self.rd(o, ins, 4), nxt))
            f.e('if (R.ret != 0x%xu) { lk_unwind(0x%xu); return; }' % (nxt, nxt))
            f.e('lk_flags_in(&cf, &zf, &sf, &of, &pfb);')
            return
        if m == 'ret':
            n = ops[0].imm if ops else 0
            f.e('R.ret = POP32();%s lk_flags_out(cf, zf, sf, of, pfb); return;' % ((' R.esp += %d;' % n) if n else ''))
            f.terminated = True
            return
        if m == 'retf':
            n = ops[0].imm if ops else 0
            f.e('lk_flags_out(cf, zf, sf, of, pfb); lk_retf(0x%x, %d); return;' % (a, n))
            f.terminated = True
            return
        if m == 'int':
            f.e('lk_flags_out(cf, zf, sf, of, pfb); lk_int(0x%x, 0x%x); lk_flags_in(&cf, &zf, &sf, &of, &pfb);' % (ops[0].imm, a)); return
        if m == 'int3':
            f.e('lk_trap(0x%x, "int3");' % a); f.terminated = True; return
        if m == 'hlt':
            f.e('lk_trap(0x%x, "hlt");' % a); f.terminated = True; return
        if m == 'verr' or m == 'verw':
            f.e('zf = 1;'); return
        if m == 'arpl':
            raise Unsupported('arpl')
        # ---- x87
        if m.startswith('f'):
            self.fpu(f, ins); return
        raise Unsupported(m)

    def fpu(self, f, ins):
        m = ins.mnemonic
        ops = ins.operands
        a = ins.address

        def st(i):
            return 'ST(%d)' % i

        def fmem(o):
            ea = self.ea(o, ins)
            if m.startswith('fi'):
                return {2: '(double)(int16_t)M16(%s)', 4: '(double)(int32_t)M32(%s)', 8: '(double)(int64_t)M64(%s)'}[o.size] % ea
            return {4: '(double)MF32(%s)', 8: 'MF64(%s)', 10: 'MF80(%s)'}[o.size] % ea

        def src2():
            """for 2-operand arith: returns (dst index, src expr)"""
            if not ops:
                return 1, 'ST(0)'
            if len(ops) == 1:
                if ops[0].type == X.X86_OP_MEM:
                    return 0, fmem(ops[0])
                return 0, 'ST(%d)' % (ops[0].reg - X.X86_REG_ST0)
            d = ops[0].reg - X.X86_REG_ST0
            s = ops[1].reg - X.X86_REG_ST0
            return d, 'ST(%d)' % s

        if m in ('fld', 'fild'):
            o = ops[0]
            if o.type == X.X86_OP_MEM:
                f.e('{ double v_ = %s; FPUSH(v_); }' % fmem(o))
            else:
                f.e('{ double v_ = ST(%d); FPUSH(v_); }' % (o.reg - X.X86_REG_ST0))
            return
        if m in ('fld1', 'fldz', 'fldpi', 'fldl2e', 'fldln2', 'fldl2t', 'fldlg2'):
            v = {'fld1': '1.0', 'fldz': '0.0', 'fldpi': '3.14159265358979323846', 'fldl2e': '1.4426950408889634074',
                 'fldln2': '0.69314718055994530942', 'fldl2t': '3.3219280948873623479', 'fldlg2': '0.30102999566398119521'}[m]
            f.e('FPUSH(%s);' % v); return
        if m in ('fst', 'fstp', 'fist', 'fistp', 'fisttp'):
            o = ops[0]
            if o.type == X.X86_OP_MEM:
                ea = self.ea(o, ins)
                if m.startswith('fi'):
                    conv = 'lk_fround(ST(0))' if m != 'fisttp' else 'trunc(ST(0))'
                    w = {2: 'W16(%s, (uint32_t)(int32_t)lk_fsat16(%s));', 4: 'W32(%s, (uint32_t)lk_fsat32(%s));', 8: 'W64(%s, (uint64_t)(int64_t)(%s));'}[o.size] % (ea, conv)
                    f.e(w)
                else:
                    f.e({4: 'WF32(%s, (float)ST(0));', 8: 'WF64(%s, ST(0));', 10: 'WF80(%s, ST(0));'}[o.size] % ea)
            else:
                f.e('ST(%d) = ST(0);' % (o.reg - X.X86_REG_ST0))
            if m.endswith('p'):
                f.e('FPOP();')
            return
        if m in ('fadd', 'faddp', 'fsub', 'fsubp', 'fsubr', 'fsubrp', 'fmul', 'fmulp', 'fdiv', 'fdivp', 'fdivr', 'fdivrp',
                 'fiadd', 'fisub', 'fisubr', 'fimul', 'fidiv', 'fidivr'):
            base = m.rstrip('p') if m.endswith('p') and m not in ('fsubp',) else m
            base = m[:-1] if m.endswith('p') else m
            base = base.replace('fi', 'f', 1) if base.startswith('fi') else base
            pop = m.endswith('p')
            if pop and not ops:
                d, s = 1, 'ST(0)'
            elif pop:
                d, s = ops[0].reg - X.X86_REG_ST0, 'ST(0)'
            else:
                d, s = src2()
            D = 'ST(%d)' % d
            expr = {'fadd': '%s + %s' % (D, s), 'fsub': '%s - %s' % (D, s), 'fsubr': '%s - %s' % (s, D),
                    'fmul': '%s * %s' % (D, s), 'fdiv': '%s / %s' % (D, s), 'fdivr': '%s / %s' % (s, D)}[base]
            f.e('%s = %s;' % (D, expr))
            if pop:
                f.e('FPOP();')
            return
        if m in ('fcom', 'fcomp', 'fcompp', 'fucom', 'fucomp', 'fucompp', 'ficom', 'ficomp', 'ftst'):
            if m == 'ftst':
                s = '0.0'
            elif not ops:
                s = 'ST(1)'
            elif ops[0].type == X.X86_OP_MEM:
                s = fmem(ops[0])
            else:
                s = 'ST(%d)' % (ops[0].reg - X.X86_REG_ST0)
            f.e('lk_fcom(ST(0), %s);' % s)
            if m.endswith('pp'):
                f.e('FPOP(); FPOP();')
            elif m.endswith('p'):
                f.e('FPOP();')
            return
        if m == 'fnstsw' or m == 'fstsw':
            o = ops[0]
            if o.type == X.X86_OP_REG:
                f.e('R.eax = (R.eax & 0xffff0000u) | lk_fsw();')
            else:
                f.e('W16(%s, lk_fsw());' % self.ea(o, ins))
            return
        if m in ('fnstcw', 'fstcw'):
            f.e('W16(%s, R.fcw);' % self.ea(ops[0], ins)); return
        if m == 'fldcw':
            f.e('R.fcw = M16(%s);' % self.ea(ops[0], ins)); return
        if m in ('fninit', 'finit'):
            f.e('lk_finit();'); return
        if m in ('fnclex', 'fclex'):
            return
        if m == 'fchs': f.e('ST(0) = -ST(0);'); return
        if m == 'fabs': f.e('ST(0) = fabs(ST(0));'); return
        if m == 'fsqrt': f.e('ST(0) = sqrt(ST(0));'); return
        if m == 'fsin': f.e('ST(0) = sin(ST(0));'); return
        if m == 'fcos': f.e('ST(0) = cos(ST(0));'); return
        if m == 'frndint': f.e('ST(0) = lk_fround(ST(0));'); return
        if m == 'fxch':
            i = ops[0].reg - X.X86_REG_ST0 if ops else 1
            f.e('{ double v_ = ST(0); ST(0) = ST(%d); ST(%d) = v_; }' % (i, i)); return
        if m == 'fptan': f.e('ST(0) = tan(ST(0)); FPUSH(1.0);'); return
        if m == 'fpatan': f.e('ST(1) = atan2(ST(1), ST(0)); FPOP();'); return
        if m == 'fyl2x': f.e('ST(1) = ST(1) * log2(ST(0)); FPOP();'); return
        if m == 'f2xm1': f.e('ST(0) = exp2(ST(0)) - 1.0;'); return
        if m == 'fscale': f.e('ST(0) = ldexp(ST(0), (int)trunc(ST(1)));'); return
        if m == 'fprem': f.e('ST(0) = fmod(ST(0), ST(1)); R.fsw &= ~0x400u;'); return
        if m == 'ffree': return
        if m in ('fnstenv', 'fldenv', 'fnsave', 'frstor'):
            raise Unsupported(m)
        raise Unsupported(m)


def main():
    L = Lifter()
    roots = set([0x85912])
    # relocation-derived code pointers: fixups located in data (>= CODE_END) pointing into code
    for o in RELOCS:
        v = u32(o)
        if not (0 <= v < CODE_END):
            continue
        roots.add(v)   # every relocated pointer into code is a possible entry (a wrong guess only splits a function)
    for c in COVERS:
        roots.add(c['start'])
    roots.update(EXTRA)
    # validate roots: must decode
    roots = set(r for r in roots if dis(r) is not None)
    ents = L.discover(roots)
    print('entries', len(ents), file=sys.stderr)
    os.makedirs(OUTD, exist_ok=True)
    fns = sorted(ents)
    NSH = 16
    shards = [[] for _ in range(NSH)]
    for k, e in enumerate(fns):
        shards[k * NSH // len(fns)].append(e)
    decl = ['#pragma once', '#include "lk_cpu.h"']
    for e in fns:
        decl.append('void F_%x(void);' % e)
    open(os.path.join(OUTD, 'lk_gen.h'), 'w').write('\n'.join(decl) + '\n')
    nins = 0
    for si, sh in enumerate(shards):
        out = ['#include "lk_gen.h"', '#include <math.h>', '#pragma GCC diagnostic ignored "-Wunused-label"',
               '#pragma GCC diagnostic ignored "-Wunused-variable"', '#pragma GCC diagnostic ignored "-Wunused-but-set-variable"']
        for e in sh:
            fn = L.lift_fn(e)
            out.append('void F_%x(void) {' % e)
            out.append('  uint32_t cf = R.cf, zf = R.zf, sf = R.sf, of = R.of; uint8_t pfb = R.pfb;')
            out.extend(fn.out)
            out.append('}')
            nins += len(fn.out)
        open(os.path.join(OUTD, 'lk_gen_%02d.c' % si), 'w').write('\n'.join(out) + '\n')
    api = ['#include "lk_gen.h"', 'const lk_apient lk_apitab[] = {']
    for c in sorted(COVERS, key=lambda c: c['start']):
        nm = c['lazy'][1] if c['lazy'] else c['name']
        if nm.startswith('INT:'):
            o = int(re.search(r'off (\w+)', nm).group(1), 16)
            nm = INTNAMES.get(o, 'w386_%x' % o)
        mod = ('dll%d' % c['lazy'][0]) if c['lazy'] else str(c['mod'])
        api.append('  {0x%xu, 0x%xu, "%s", "%s", %d},' % (c['start'], c['hi'], mod, nm.replace('"', ''), c['ret']))
    api.append('};')
    api.append('const unsigned lk_apitab_n = %d;' % len(COVERS))
    open(os.path.join(OUTD, 'lk_gen_api.c'), 'w').write('\n'.join(api) + '\n')
    tab = ['#include "lk_gen.h"', 'const lk_fnent lk_fntab[] = {']
    for e in fns:
        tab.append('  {0x%xu, F_%x},' % (e, e))
    tab.append('};')
    tab.append('const unsigned lk_fntab_n = %d;' % len(fns))
    open(os.path.join(OUTD, 'lk_gen_tab.c'), 'w').write('\n'.join(tab) + '\n')
    print('lines', nins, 'unsupported', dict(L.unsup), file=sys.stderr)


if __name__ == '__main__':
    main()
