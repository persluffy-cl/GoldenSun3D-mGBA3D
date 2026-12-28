#!/usr/bin/env python3
"""gen_fx.py: block-at-a-time natives for a game's Thumb loops in the ROM.

For The Lost Age's battle effects: each summon / Psynergy has its own loops
in the cartridge (glow discs, column wipes, pixel mixes), too many to write
by hand. Unlike gen_native.py's threaded natives (an event check and flags
per instruction), a basic block here runs whole when its worst-case cycles
end before the next event, so the compiler sees plain C: registers in locals,
only the flags somebody reads, the cycles added up. When a block doesn't fit,
a second copy of it with the interpreter's event check before every
instruction takes it up to the event, and the next run comes back in at that
same instruction. State at every exit is the interpreter's at that PC.

Units (one C function each, about a game function) are position independent:
the code is found by its signature (gs_sig.h) at any of the unit's addresses
(Spain, English, Reloaded 2), literals are read from the ROM as it runs.
bl, bx, push / pop, ldm / stm, swi, writes to pc and accesses outside
EWRAM / IWRAM / ROM are the interpreter's.

Usage: gen_fx.py spec.json --rom <the ROM the spec's addresses are in>
                 [--also <other ROM> ...]
Spec: name, out, units: [{name, ranges: [[start, end), ...]}] (addresses of
the instructions to cover). Timing is fixed (WAITCNT as the game sets it) and
checked at run time (gs_fx.c, fxUsable).
"""
import json
import os
import struct
import sys

ROM = 0x08000000
S16, N16 = 1, 3  # WAITCNT 0x4017: WS0 3,1 with prefetch
P = 1 + S16
NS = N16 - S16
BRANCH = 2 + N16 + S16
ROM32 = P + NS + (N16 + 1 + S16) + 2
ROM16 = P + NS + N16 + 2
SEED = 0x811C9DC5
NOLAST = 0x40000000


def stall(idx, wait):
    prev, mx = idx, 8 - idx
    st, loads = S16 + 1, 1
    while st < wait and loads < mx:
        st += S16
        loads += 1
    adv = 2 * (loads + prev - 1)
    return max(wait, st) - NS - st, adv


# Load / store / multiply waits: name -> base wait.
KINDS = {'IwL': 2, 'E16L': 4, 'E32L': 7, 'IwS': 1, 'E16S': 3, 'E32S': 6, 'Mul1': 1, 'Mul2': 2, 'Mul3': 3, 'Mul4': 4}


def table(kind):
    out = []
    for i in range(8):
        c, adv = stall(i, KINDS[kind])
        c += P + NS
        assert 0 <= c < 256
        out.append((c, adv))
    return out


def worst(*kinds):
    return max(c for k in kinds for c, _ in table(k))


W_LOAD32 = max(worst('IwL', 'E32L'), ROM32)
W_LOAD16 = max(worst('IwL', 'E16L'), ROM16)
W_STORE32 = worst('IwS', 'E32S')
W_STORE16 = worst('IwS', 'E16S')
W_MUL = worst('Mul1', 'Mul2', 'Mul3', 'Mul4')


def sig16(words):
    h = SEED
    for w in words:
        h = w ^ (((h << 5) | (h >> 27)) & 0xFFFFFFFF)
    return h


def sx(v, bits):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v


COND = ['eq', 'ne', 'cs', 'cc', 'mi', 'pl', 'vs', 'vc', 'hi', 'ls', 'ge', 'lt', 'gt', 'le']


def decode(op, a):
    """(kind, args): kind 'stop' for the interpreter's own."""
    top = op >> 13
    if top == 0:
        if (op >> 11) == 3:
            rn = (op >> 6) & 7
            src = ('i', rn) if op & 0x400 else ('r', rn)
            return ('sub' if op & 0x200 else 'add', (op & 7, (op >> 3) & 7, src))
        return (['lsl', 'lsr', 'asr'][op >> 11], (op & 7, (op >> 3) & 7, (op >> 6) & 31))
    if top == 1:
        rd, imm = (op >> 8) & 7, op & 0xFF
        k = (op >> 11) & 3
        if k == 0:
            return ('movi', (rd, imm))
        if k == 1:
            return ('cmp', (rd, ('i', imm)))
        return ('add' if k == 2 else 'sub', (rd, rd, ('i', imm)))
    if (op >> 10) == 0x10:
        return ('alu', ((op >> 6) & 15, op & 7, (op >> 3) & 7))
    if (op >> 10) == 0x11:
        k = (op >> 8) & 3
        rd, rs = (op & 7) | ((op >> 4) & 8), (op >> 3) & 15
        if k == 3 or (k != 1 and rd == 15):
            return ('stop', ())
        return (['addh', 'cmp', 'movh'][k], (rd, rs) if k != 1 else (rd, ('r', rs)))
    if (op >> 11) == 9:
        return ('lit', ((op >> 8) & 7, ((a + 4) & ~3) + (op & 0xFF) * 4))
    if (op >> 12) == 5:
        k = (op >> 9) & 7
        ad = (('r', (op >> 3) & 7), ('r', (op >> 6) & 7))
        name, size, sg = [('st', 4, 0), ('st', 2, 0), ('st', 1, 0), ('ld', 1, 1), ('ld', 4, 0), ('ld', 2, 0), ('ld', 1, 0), ('ld', 2, 1)][k]
        return (name, (op & 7, ad, size, sg))
    if top == 3:
        size = 1 if op & 0x1000 else 4
        ad = (('r', (op >> 3) & 7), ('i', ((op >> 6) & 31) * size))
        return ('ld' if op & 0x800 else 'st', (op & 7, ad, size, 0))
    if (op >> 12) == 8:
        ad = (('r', (op >> 3) & 7), ('i', ((op >> 6) & 31) * 2))
        return ('ld' if op & 0x800 else 'st', (op & 7, ad, 2, 0))
    if (op >> 12) == 9:
        ad = (('r', 13), ('i', (op & 0xFF) * 4))
        return ('ld' if op & 0x800 else 'st', ((op >> 8) & 7, ad, 4, 0))
    if (op >> 12) == 10:
        rd, imm = (op >> 8) & 7, (op & 0xFF) * 4
        return ('addsp', (rd, 13, imm)) if op & 0x800 else ('addpc', (rd, ((a + 4) & ~3) + imm))
    if (op >> 8) == 0xB0:
        imm = (op & 0x7F) * 4
        return ('addsp', (13, 13, -imm if op & 0x80 else imm))
    if (op >> 12) == 13 and ((op >> 8) & 15) < 14:
        return ('bcc', (COND[(op >> 8) & 15], a + 4 + sx(op, 8) * 2))
    if (op >> 11) == 28:
        return ('b', (a + 4 + sx(op, 11) * 2,))
    return ('stop', ())


class Flags:
    """N/Z, C and V as C expressions over block temporaries (or the
    variables themselves); cmp = (a, b) when they come from a subtraction."""

    def __init__(self):
        self.nz, self.c, self.vx, self.cmp = 'nz', 'c', 'vx', None

    def sync(self):
        out = ''
        for var in ('nz', 'c', 'vx'):
            e = getattr(self, var)
            if e != var:
                out += '%s = %s; ' % (var, e)
        return out

    def cond(self, cc):
        n = '(int32_t) (%s)' % self.nz
        if self.cmp:
            a, b = self.cmp
            sa, sb = '(int32_t) %s' % a, '(int32_t) %s' % b
            e = {'eq': '%s == %s' % (a, b), 'ne': '%s != %s' % (a, b), 'cs': '%s >= %s' % (a, b), 'cc': '%s < %s' % (a, b),
                 'hi': '%s > %s' % (a, b), 'ls': '%s <= %s' % (a, b), 'ge': '%s >= %s' % (sa, sb), 'lt': '%s < %s' % (sa, sb),
                 'gt': '%s > %s' % (sa, sb), 'le': '%s <= %s' % (sa, sb)}.get(cc)
            if e:
                return e
        nv = '(int32_t) ((%s) ^ (%s))' % (self.nz, self.vx)
        return {'eq': '(%s) == 0' % self.nz, 'ne': '(%s) != 0' % self.nz, 'cs': '(%s)' % self.c, 'cc': '!(%s)' % self.c,
                'mi': '%s < 0' % n, 'pl': '%s >= 0' % n, 'vs': '(int32_t) (%s) < 0' % self.vx, 'vc': '(int32_t) (%s) >= 0' % self.vx,
                'hi': '(%s) && (%s)' % (self.c, self.nz), 'ls': '!(%s) || !(%s)' % (self.c, self.nz),
                'ge': '%s >= 0' % nv, 'lt': '%s < 0' % nv, 'gt': '(%s) && %s >= 0' % (self.nz, nv),
                'le': '!(%s) || %s < 0' % (self.nz, nv)}[cc]


class Unit:
    def __init__(self, rom, spec):
        self.rom, self.name = rom, spec['name']
        rs = [(int(str(a), 0), int(str(b), 0)) for a, b in spec['ranges']]
        self.base = min(a for a, _ in rs) & ~3
        self.ins = {}
        for a, b in rs:
            for p in range(a, b, 2):
                d = decode(self.u16(p), p)
                if d[0] != 'stop':
                    self.ins[p] = d
        self.end = max(self.ins) + 2
        self.blocks()
        self.tmp = 0

    def u16(self, a):
        return struct.unpack_from('<H', self.rom, a - ROM)[0]

    def blocks(self):
        lead = set()
        for a, (k, x) in self.ins.items():
            if k in ('b', 'bcc'):
                t = x[-1]
                if t in self.ins:
                    lead.add(t)
                if k == 'bcc' and a + 2 in self.ins:
                    lead.add(a + 2)
            if a - 2 not in self.ins:
                lead.add(a)
        self.lead = sorted(lead)
        self.block = {}
        for l in self.lead:
            b, a = [], l
            while True:
                b.append(a)
                if self.ins[a][0] in ('b', 'bcc') or a + 2 not in self.ins or a + 2 in lead:
                    break
                a += 2
            self.block[l] = b
        # Entered by the interpreter's hook: the heads of loops, and where the
        # code goes on after something of the interpreter's.
        self.marks = set(l for l in self.lead if l - 2 not in self.ins)
        for a, (k, x) in self.ins.items():
            if k in ('b', 'bcc') and x[-1] <= a and x[-1] in self.ins:
                self.marks.add(x[-1])

    def cost(self, a):
        k, x = self.ins[a]
        if k == 'lit':
            return ROM32
        if k == 'ld':
            return W_LOAD32 if x[2] == 4 else W_LOAD16
        if k == 'st':
            return W_STORE32 if x[2] == 4 else W_STORE16
        if k == 'alu' and x[0] == 13:
            return W_MUL
        return P + (k == 'alu' and x[0] in (2, 3, 4, 7)) + (BRANCH if k in ('b', 'bcc') else 0)

    # Worst cycles of a block up to its last instruction's own check.
    def worst(self, l):
        return sum(self.cost(a) for a in self.block[l][:-1])

    def reg(self, i, a):
        return 'r%d' % i if i < 15 else '(base + 0x%Xu)' % (a + 4 - self.base)

    def val(self, v, a):
        return self.reg(v[1], a) if v[0] == 'r' else '%du' % v[1]

    def t(self, e):
        self.tmp += 1
        self.w('const uint32_t t%d = %s;' % (self.tmp, e))
        return 't%d' % self.tmp

    def w(self, s):
        self.out.append('\t\t' + s)

    def cyc(self, n):
        self.pend += n

    def flush(self):
        if self.pend:
            self.w('cyc += %d;' % self.pend)
            self.pend = 0

    def fail(self, fl, a, first):
        """The exit before instruction `a` (nothing of it done)."""
        return '{ %s%spo = 0x%X; goto out; }' % (fl.sync(), '' if first else 'taken = false; ', a - self.base)

    def edge(self, fl, t, taken, slow):
        o = (t - self.base) & 0xFFFFFFFF
        s = 'taken = %s; ' % ('true' if taken else 'false')
        if taken:
            s += 'jump = 0x%X; last = FX_NOLAST; ' % o
        if t not in self.ins:
            return '%s%spo = 0x%X; goto out;' % (fl.sync(), s, o)
        if t in self.block:
            return '%s%sif (cyc + %d < ne) { goto F_%X; } goto S_%X;' % (fl.sync(), s, self.worst(t), o, o)
        return '%s%sgoto S_%X;' % (fl.sync(), s, o)

    def emit(self, a, fl, first):
        """One instruction; True when it ended the block (branch)."""
        k, x = self.ins[a]
        R = lambda i: self.reg(i, a)
        if k in ('add', 'sub'):
            rd, rs, src = x
            m, n = self.t(R(rs)), self.t(self.val(src, a))
            d = self.t('%s %s %s' % (m, '+' if k == 'add' else '-', n))
            fl.nz = d
            if k == 'add':
                fl.c, fl.vx, fl.cmp = '(%s < %s)' % (d, m), '(~(%s ^ %s) & (%s ^ %s))' % (m, n, m, d), None
            else:
                fl.c, fl.vx, fl.cmp = '(%s >= %s)' % (m, n), '((%s ^ %s) & (%s ^ %s))' % (m, n, m, d), (m, n)
            self.w('r%d = %s;' % (rd, d))
            self.cyc(P)
        elif k == 'cmp':
            m, n = self.t(R(x[0])), self.t(self.val(x[1], a))
            d = self.t('%s - %s' % (m, n))
            fl.nz, fl.c, fl.cmp = d, '(%s >= %s)' % (m, n), (m, n)
            fl.vx = '((%s ^ %s) & (%s ^ %s))' % (m, n, m, d)
            self.cyc(P)
        elif k in ('lsl', 'lsr', 'asr'):
            rd, rs, imm = x
            m = self.t(R(rs))
            if k == 'lsl':
                d = self.t('%s << %d' % (m, imm))
                if imm:
                    fl.c = '((%s >> %d) & 1)' % (m, 32 - imm)
            else:
                imm = imm or 32
                fl.c = '((%s >> %d) & 1)' % (m, imm - 1)
                if k == 'lsr':
                    d = self.t('%s >> %d' % (m, imm) if imm < 32 else '0')
                else:
                    d = self.t('(uint32_t) ((int32_t) %s >> %d)' % (m, min(imm, 31)))
            fl.nz, fl.cmp = d, None
            self.w('r%d = %s;' % (rd, d))
            self.cyc(P)
        elif k == 'movi':
            fl.nz, fl.cmp = '%du' % x[1], None
            self.w('r%d = %du;' % x)
            self.cyc(P)
        elif k in ('movh', 'addh'):
            self.w('r%d %s= %s;' % (x[0], '+' if k == 'addh' else '', R(x[1])))
            self.cyc(P)
        elif k == 'addsp':
            self.w('r%d = r%d + %du;' % (x[0], x[1], x[2] & 0xFFFFFFFF))
            self.cyc(P)
        elif k == 'addpc':
            self.w('r%d = base + 0x%Xu;' % (x[0], x[1] - self.base))
            self.cyc(P)
        elif k == 'alu':
            self.alu(a, fl, x)
        elif k == 'lit':
            self.w('r%d = FX_LIT(0x%X);' % (x[0], x[1] - self.base))
            self.cyc(ROM32)
        elif k in ('ld', 'st'):
            rd, (b, i), size, sg = x
            self.flush()
            ad = '%s + %s' % (self.val(b, a), self.val(i, a))
            pc4 = a + 4 - self.base
            if k == 'ld':
                self.w('if (UNLIKELY(!_fxLoad(&x, %s, %d, 0x%X, &cyc, &last, &v))) %s' % (ad, size, pc4, self.fail(fl, a, first)))
                self.w('r%d = %s;' % (rd, ('(uint32_t) (int32_t) (int%d_t) v' % (size * 8)) if sg else 'v'))
            else:
                self.w('if (UNLIKELY(!_fxStore(&x, %s, %s, %d, 0x%X, &cyc, &last))) %s' % (ad, R(rd), size, pc4, self.fail(fl, a, first)))
        elif k == 'b':
            self.cyc(P + BRANCH)
            self.flush()
            self.w(self.edge(fl, x[0], True, False))
            return True
        elif k == 'bcc':
            self.cyc(P)
            self.flush()
            self.w('if (%s) { cyc += %d; %s }' % (fl.cond(x[0]), BRANCH, self.edge(fl, x[1], True, False)))
            self.w(self.edge(fl, a + 2, False, False))
            return True
        return False

    def alu(self, a, fl, x):
        o, rd, rs = x
        m, n = self.t('r%d' % rd), self.t('r%d' % rs)
        fl.cmp = None if o != 10 else fl.cmp
        if o in (0, 1, 12, 14, 15, 8):  # and eor orr bic mvn tst
            e = {0: '%s & %s', 1: '%s ^ %s', 12: '%s | %s', 14: '%s & ~%s', 8: '%s & %s'}
            d = self.t('~%s' % n if o == 15 else e[o] % (m, n))
            fl.nz = d
            if o != 8:
                self.w('r%d = %s;' % (rd, d))
            self.cyc(P)
        elif o in (2, 3, 4, 7):  # shifts by a register
            c = self.t(fl.c)
            self.w('uint32_t c%d = %s;' % (self.tmp, c))
            cv = 'c%d' % self.tmp
            d = self.t('_fx%s(%s, %s, &%s)' % ({2: 'Lsl', 3: 'Lsr', 4: 'Asr', 7: 'Ror'}[o], m, n, cv))
            fl.nz, fl.c = d, cv
            self.w('r%d = %s;' % (rd, d))
            self.cyc(P + 1)
        elif o == 5:  # adc
            d = self.t('%s + %s + (%s)' % (m, n, fl.c))
            fl.nz, fl.c = d, '((%s >> 31) + (%s >> 31) > (%s >> 31))' % (m, n, d)
            fl.vx = '(~(%s ^ %s) & (%s ^ %s))' % (m, n, m, d)
            self.w('r%d = %s;' % (rd, d))
            self.cyc(P)
        elif o == 6:  # sbc
            b = self.t('!(%s)' % fl.c)
            d = self.t('%s - %s - %s' % (m, n, b))
            fl.nz, fl.c = d, '((uint64_t) %s >= (uint64_t) %s + %s)' % (m, n, b)
            fl.vx = '((%s ^ %s) & (%s ^ %s))' % (m, n, m, d)
            self.w('r%d = %s;' % (rd, d))
            self.cyc(P)
        elif o in (9, 10, 11):  # neg cmp cmn
            if o == 9:
                m = self.t('0u')
            d = self.t('%s %s %s' % (m, '+' if o == 11 else '-', n))
            fl.nz = d
            if o == 11:
                fl.c, fl.vx, fl.cmp = '(%s < %s)' % (d, m), '(~(%s ^ %s) & (%s ^ %s))' % (m, n, m, d), None
            else:
                fl.c, fl.vx, fl.cmp = '(%s >= %s)' % (m, n), '((%s ^ %s) & (%s ^ %s))' % (m, n, m, d), (m, n)
            if o == 9:
                self.w('r%d = %s;' % (rd, d))
            self.cyc(P)
        else:  # mul
            self.flush()
            self.w('_fxMulWait(%s, 0x%X, &cyc, &last);' % (m, a + 4 - self.base))
            d = self.t('%s * %s' % (m, n))
            fl.nz = d
            self.w('r%d = %s;' % (rd, d))

    def ranges(self):
        r = []
        for a in sorted(self.ins):
            if r and r[-1][1] == a:
                r[-1][1] = a + 2
            else:
                r.append([a, a + 2])
        return r

    def code(self):
        self.out, self.pend = [], 0
        B = self.base
        O = ['// 0x%08X-0x%08X, %d instructions' % (B, self.end, len(self.ins)),
             'static __attribute__((noinline)) bool _fx%s(struct ARMCore* cpu, uint32_t base) {' % self.name,
             '\tFX_BEGIN']
        O.append('\tswitch (po) {')
        for a in sorted(self.ins):
            o = a - B
            if a in self.block:
                O.append('\tcase 0x%X: if (cyc + %d < ne) { goto F_%X; } goto S_%X;' % (o, self.worst(a), o, o))
            else:
                O.append('\tcase 0x%X: goto S_%X;' % (o, o))
        O += ['\tdefault: return false;', '\t}']
        for l in self.lead:
            O.append('F_%X: {' % (l - B))
            self.out, fl, done = [], Flags(), False
            for a in self.block[l]:
                done = self.emit(a, fl, a == l)
            if not done:
                self.flush()
                self.w(self.edge(fl, self.block[l][-1] + 2, False, False))
            O += self.out + ['\t}']
        # The same with the interpreter's check at every instruction.
        for a in sorted(self.ins):
            O.append('S_%X: {' % (a - B))
            self.out, fl = [], Flags()
            self.w('if (cyc >= ne) { po = 0x%X; goto out; }' % (a - B))
            if not self.emit(a, fl, True):
                self.flush()
                n = a + 2
                if n in self.ins and n not in self.block:
                    self.w('%staken = false; goto S_%X;' % (fl.sync(), n - B))
                else:
                    self.w(self.edge(fl, n, False, True))
            O += self.out + ['\t}']
        O += ['\tFX_END', '}', '']
        return '\n'.join(O)


def find(rom, unit):
    """The same instructions in another ROM: addresses of the unit's base."""
    rs = unit.ranges()
    a0, b0 = max(rs, key=lambda r: r[1] - r[0])
    pat = unit.rom[a0 - ROM:b0 - ROM]
    hits, i = [], rom.find(pat)
    while i >= 0:
        d = i - (a0 - ROM)
        if d % 4 == 0 and all(rom[a - ROM + d:b - ROM + d] == unit.rom[a - ROM:b - ROM] for a, b in rs):
            hits.append(unit.base + d)
        i = rom.find(pat, i + 2)
    return hits


def main():
    a = sys.argv[1:]
    spec = json.load(open(a[0]))
    rom = open(a[a.index('--rom') + 1], 'rb').read()
    also = [open(p, 'rb').read() for i, p in enumerate(a) if a[i - 1] == '--also']
    units = [Unit(rom, u) for u in spec['units']]
    units.sort(key=lambda u: u.base)
    out = ['/* Generated by tools/gs3d/gen_fx.py from %s: do not edit. */' % os.path.basename(a[0]),
           '#define FX_NOLAST 0x%Xu' % NOLAST, '#define FX_ROM32 %d' % ROM32, '#define FX_ROM16 %d' % ROM16,
           '#define FX_S16 %d' % S16, '#define FX_N16 %d' % N16]
    for k in KINDS:
        out.append('static const uint8_t _fxT%s[8][2] = { %s };' % (k, ', '.join('{ %d, %d }' % t for t in table(k))))
    out += ['', '#include "gs_fx_helpers.inc"', '']
    table_rows, miss = [], []
    for u in units:
        out.append(u.code())
        rs = u.ranges()
        bases = [u.base]
        for k, r in enumerate(also):
            h = find(r, u)
            if not h:
                miss.append((u.name, k))
            bases += [b for b in h if b not in bases]
        words = [u.u16(p) for r in rs for p in range(r[0], r[1], 2)]
        out.append('static const uint16_t _fx%sRanges[][2] = { %s };' % (u.name, ', '.join('{ 0x%X, %d }' % (p - u.base, (q - p) // 2) for p, q in rs)))
        out.append('static const uint16_t _fx%sMarks[] = { %s };' % (u.name, ', '.join('0x%X' % (m - u.base) for m in sorted(u.marks))))
        out.append('static const uint32_t _fx%sBases[] = { %s };' % (u.name, ', '.join('0x%08Xu' % b for b in bases)))
        out.append('')
        table_rows.append('\t{ _fx%s, 0x%08Xu, 0x%X, FX_N(_fx%sRanges), FX_N(_fx%sMarks), FX_N(_fx%sBases), _fx%sRanges, _fx%sMarks, _fx%sBases },' % (
            u.name, sig16(words), u.end - u.base, u.name, u.name, u.name, u.name, u.name, u.name))
    out += ['static const struct GsFxUnit _fxUnits[] = {'] + table_rows + ['};', '']
    p = os.path.join(os.path.dirname(os.path.abspath(a[0])), spec['out'])
    open(p, 'w', newline='\n').write('\n'.join(out))
    print('%d units, %d instructions, %d blocks -> %s' % (len(units), sum(len(u.ins) for u in units), sum(len(u.lead) for u in units), os.path.normpath(p)))
    for n, k in miss:
        print('  %s: not in --also ROM %d' % (n, k))


if __name__ == '__main__':
    main()
