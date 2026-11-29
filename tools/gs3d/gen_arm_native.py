#!/usr/bin/env python3
"""gen_arm_native.py: an exact C native for an IWRAM ARM routine.

Reads the routine's code from an IWRAM dump (the perf build's iwdump.on writes
iwram_<frame>.bin) and writes C that runs it instruction for instruction as
mGBA's interpreter does (isa-arm.c, code in IWRAM so no prefetch stall):
  - each instruction ARM_PREFETCH_CYCLES (1 + S32), +1 for a shift by register;
  - a taken branch / PC write ARMWritePC's 2 + N32 + S32;
  - memory through the same GBAFast* calls (gs-fastmem.h) with their own
    cycle counter, plus N32 - S32 after loads and stores, cpu->cycles and
    ARM_PC set as the interpreter has them during the instruction;
  - a condition that fails: the prefetch only.
The next event is checked before every instruction, so it stops (and is
entered again, by its caller) at any instruction. Only the code is read from
the dump; the output holds the routine's semantics, not its bytes.

Usage: py -I gen_arm_native.py spec.json --iwram iwram_1849.bin
spec: {"name": "Gs2Fmt2", "base": "0x03005304", "end": "0x030057F0",
       "data": [["0x03005344", "0x0300534C"]], "out": "../../src/gba/gs_gen/gs2_fmt2.inc",
       "stop_before": ["0x03005600"]}
stop_before: instructions left to the interpreter (e.g. the return bx).
"""
import argparse
import json
import struct
import sys

COND = ['z', '!z', 'c', '!c', 'n', '!n', 'v', '!v', '(c && !z)', '(!c || z)', '(n == v)', '(n != v)',
        '(!z && n == v)', '(z || n != v)', None, 'false']
DP = ['and', 'eor', 'sub', 'rsb', 'add', 'adc', 'sbc', 'rsc', 'tst', 'teq', 'cmp', 'cmn', 'orr', 'mov', 'bic', 'mvn']


def num(x):
    return int(x, 16) if isinstance(x, str) else x


def sig32(words):
    h = 0x811C9DC5
    for w in words:
        h = (w ^ (((h << 5) | (h >> 27)) & 0xFFFFFFFF)) & 0xFFFFFFFF
    return h


class Gen:
    def __init__(self, spec, mem):
        self.spec = spec
        self.mem = mem
        self.base = num(spec['base'])
        self.end = num(spec['end'])
        self.data = [(num(a), num(b)) for a, b in spec.get('data', [])]
        self.stop = {num(a) for a in spec.get('stop_before', [])}
        self.addrs = [a for a in range(self.base, self.end, 4) if not any(lo <= a < hi for lo, hi in self.data)]
        self.code = set(self.addrs)
        self.out = []

    def u32(self, a):
        return struct.unpack_from('<I', self.mem, a & 0x7FFF)[0]

    def reg(self, i, a, regshift=False):
        if i == 15:
            return '(B + 0x%Xu)' % (a - self.base + (12 if regshift else 8))
        return 'R(%d)' % i

    # A code address as the routine runs it: relative to its base B.
    def at(self, a):
        return 'B + (uint32_t) %d' % (a - self.base) if a < self.base else 'B + 0x%Xu' % (a - self.base)

    # Operand 2 of a data-processing op: (C expression, carry expression or None, extra cycles).
    def op2(self, op, a):
        if op & (1 << 25):
            rot = ((op >> 8) & 0xF) * 2
            imm = op & 0xFF
            v = ((imm >> rot) | (imm << (32 - rot))) & 0xFFFFFFFF if rot else imm
            return '0x%Xu' % v, (None if not rot else ('%d' % (v >> 31))), 0
        rm = op & 0xF
        typ = (op >> 5) & 3
        if op & 0x10:
            rs = (op >> 8) & 0xF
            fn = ['_aLslR', '_aLsrR', '_aAsrR', '_aRorR'][typ]
            return '%s(%s, R(%d) & 0xFF, c, &sc)' % (fn, self.reg(rm, a, True), rs), 'sc', 1
        n = (op >> 7) & 31
        m = self.reg(rm, a)
        if typ == 0:
            if n == 0:
                return m, None, 0
            return '(%s << %d)' % (m, n), '((%s >> %d) & 1)' % (m, 32 - n), 0
        if typ == 1:
            if n == 0:
                return '0u', '(%s >> 31)' % m, 0
            return '(%s >> %d)' % (m, n), '((%s >> %d) & 1)' % (m, n - 1), 0
        if typ == 2:
            if n == 0:
                return '(uint32_t) ((int32_t) %s >> 31)' % m, '(%s >> 31)' % m, 0
            return '(uint32_t) ((int32_t) %s >> %d)' % (m, n), '((%s >> %d) & 1)' % (m, n - 1), 0
        if n == 0:
            return '((%s >> 1) | ((uint32_t) c << 31))' % m, '(%s & 1)' % m, 0
        return '((%s >> %d) | (%s << %d))' % (m, n, m, 32 - n), '((%s >> %d) & 1)' % (m, n - 1), 0

    def jump(self, target_expr, known=None):
        # After a taken branch (cost counted): on in the routine, or out.
        if known is not None:
            if known in self.code and known not in self.stop:
                return 'goto A_%08X;' % known
            return 'pc = %s; goto out;' % self.at(known)
        return 'pc = %s; goto dispatch;' % target_expr

    def emit(self, a):
        op = self.u32(a)
        cond = op >> 28
        body, cost = self.body(a, op)
        lines = ['A_%08X: __attribute__((unused));' % a,
                 '\tif (cyc >= ne) {', '\t\tpc = %s;' % self.at(a), '\t\tgoto out;', '\t}']
        if a in self.stop:
            lines += ['\tpc = %s;' % self.at(a), '\tgoto out;']
            return lines
        c = COND[cond]
        if c is None:
            lines += ['\t{'] + ['\t\t' + l for l in body] + ['\t}']
        else:
            lines += ['\tif (%s) {' % c] + ['\t\t' + l for l in body] + ['\t} else {', '\t\tcyc += P;', '\t}']
        return lines

    def body(self, a, op):
        t = (op >> 25) & 7
        if (op & 0x0FFFFFF0) == 0x012FFF10:  # bx rm
            rm = op & 0xF
            return ['t = R(%d);' % rm, 'if (t & 1) {', '\tpc = %s;' % self.at(a), '\tgoto out;', '}',
                    'cyc += P + BR;', self.jump('t & ~3u')], 0
        if t in (0, 1) and not (t == 0 and (op & 0x90) == 0x90):
            return self.dataproc(a, op)
        if t == 0 and (op & 0x90) == 0x90 and (op >> 5) & 3:
            return self.halfword(a, op)
        if t in (2, 3):
            return self.single(a, op)
        if t == 4:
            return self.multiple(a, op)
        if t == 5:
            off = op & 0xFFFFFF
            if off & 0x800000:
                off -= 0x1000000
            target = (a + 8 + off * 4) & 0xFFFFFFFF
            l = []
            if op & (1 << 24):
                l.append('R(14) = %s;' % self.at(a + 4))
            l += ['cyc += P + BR;', self.jump(None, target)]
            return l, 0
        raise SystemExit('0x%08X: unsupported opcode %08X' % (a, op))

    def dataproc(self, a, op):
        o = (op >> 21) & 0xF
        s = (op >> 20) & 1
        rn = (op >> 16) & 0xF
        rd = (op >> 12) & 0xF
        regshift = not (op & (1 << 25)) and (op & 0x10)
        b, carry, extra = self.op2(op, a)
        n = self.reg(rn, a, bool(regshift))
        name = DP[o]
        l = []
        if regshift:
            l.append('uint32_t sc = c;')
        l.append('uint32_t b = %s;' % b)
        logical = name in ('and', 'eor', 'tst', 'teq', 'orr', 'mov', 'bic', 'mvn')
        expr = {'and': '%s & b', 'eor': '%s ^ b', 'sub': '%s - b', 'rsb': 'b - %s', 'add': '%s + b',
                'adc': '%s + b + c', 'tst': '%s & b', 'teq': '%s ^ b', 'cmp': '%s - b', 'cmn': '%s + b',
                'orr': '%s | b', 'mov': 'b', 'bic': '%s & ~b', 'mvn': '~b'}.get(name)
        if expr is None:
            raise SystemExit('0x%08X: unsupported data op %s' % (a, name))
        e = expr % n if '%s' in expr else expr
        l.append('uint32_t d = %s;' % e)
        if s:
            if rd == 15:
                raise SystemExit('0x%08X: S with rd = pc' % a)
            l.append('n = d >> 31;')
            l.append('z = !d;')
            if logical:
                if carry is not None:
                    l.append('c = %s;' % carry)
            elif name in ('sub', 'cmp'):
                l.append('c = %s >= b;' % n)
                l.append('v = ((%s ^ b) & (%s ^ d)) >> 31;' % (n, n))
            elif name == 'rsb':
                l.append('c = b >= %s;' % n)
                l.append('v = ((b ^ %s) & (b ^ d)) >> 31;' % n)
            elif name in ('add', 'cmn'):
                l.append('c = d < %s;' % n)
                l.append('v = (~(%s ^ b) & (%s ^ d)) >> 31;' % (n, n))
            else:
                raise SystemExit('0x%08X: flags of %s' % (a, name))
        if name not in ('tst', 'teq', 'cmp', 'cmn'):
            if rd == 15:
                l.append('cyc += P + %d + BR;' % extra)
                l.append(self.jump('d & ~3u'))
                return l, 0
            l.append('R(%d) = d;' % rd)
        l.append('cyc += P + %d;' % extra if extra else 'cyc += P;')
        return l, 0

    def mem_pre(self, a):
        return ['cpu->cycles = cyc;', 'cpu->gprs[ARM_PC] = %s;' % self.at(a + 4), 'int cc = P;']

    def single(self, a, op):
        i = (op >> 25) & 1
        p, u, bb, w, ld = (op >> 24) & 1, (op >> 23) & 1, (op >> 22) & 1, (op >> 21) & 1, (op >> 20) & 1
        rn, rd = (op >> 16) & 0xF, (op >> 12) & 0xF
        if rd == 15 or rn == 15 and (w or not p):
            raise SystemExit('0x%08X: pc in single transfer' % a)
        if i:
            if op & 0x10:
                raise SystemExit('0x%08X: register-shifted offset' % a)
            rm = op & 0xF
            sh = (op >> 7) & 31
            typ = (op >> 5) & 3
            if typ != 0:
                raise SystemExit('0x%08X: offset shift type %d' % (a, typ))
            off = 'R(%d)' % rm if not sh else '(R(%d) << %d)' % (rm, sh)
        else:
            off = '0x%Xu' % (op & 0xFFF)
        return self.transfer(a, rn, rd, p, u, w, ld, off, 'B' if bb else 'W')

    def halfword(self, a, op):
        p, u, imm, w, ld = (op >> 24) & 1, (op >> 23) & 1, (op >> 22) & 1, (op >> 21) & 1, (op >> 20) & 1
        rn, rd = (op >> 16) & 0xF, (op >> 12) & 0xF
        sh = (op >> 5) & 3
        off = '0x%Xu' % (((op >> 4) & 0xF0) | (op & 0xF)) if imm else 'R(%d)' % (op & 0xF)
        kind = {1: 'H', 2: 'SB', 3: 'SH'}[sh]
        if not ld and kind != 'H':
            raise SystemExit('0x%08X: store %s' % (a, kind))
        return self.transfer(a, rn, rd, p, u, w, ld, off, kind)

    def transfer(self, a, rn, rd, p, u, w, ld, off, kind):
        sign = '+' if u else '-'
        base = self.reg(rn, a)
        l = ['uint32_t ea = %s %s %s;' % (base, sign, off)] if p else ['uint32_t ea = %s;' % base]
        l += self.mem_pre(a)
        if ld:
            fn = {'B': 'GS_LOAD8(cpu, ea, &cc)', 'W': 'GS_LOAD32(cpu, ea, &cc)', 'H': 'GS_LOAD16(cpu, ea, &cc)',
                  'SB': '(uint32_t) (int32_t) (int8_t) GS_LOAD8(cpu, ea, &cc)',
                  'SH': '(ea & 1 ? (uint32_t) (int32_t) (int8_t) GS_LOAD16(cpu, ea, &cc) : (uint32_t) (int32_t) (int16_t) GS_LOAD16(cpu, ea, &cc))'}[kind]
            l.append('uint32_t val = %s;' % fn)
        else:
            fn = {'B': 'GS_STORE8(cpu, ea, (int8_t) R(%d), &cc);', 'W': 'GS_STORE32(cpu, ea, R(%d), &cc);',
                  'H': 'GS_STORE16(cpu, ea, (int16_t) R(%d), &cc);'}[kind] % rd
            l.append(fn)
        # Writeback (pre with W, or post), then the loaded register (wins over rn).
        if not p:
            l.append('R(%d) = %s %s %s;' % (rn, base, sign, off))
        elif w:
            l.append('R(%d) = ea;' % rn)
        if ld:
            l.append('R(%d) = val;' % rd)
        l.append('cyc += cc + NS;')
        return l, 0

    def multiple(self, a, op):
        p, u, s, w, ld = (op >> 24) & 1, (op >> 23) & 1, (op >> 22) & 1, (op >> 21) & 1, (op >> 20) & 1
        rn = (op >> 16) & 0xF
        mask = op & 0xFFFF
        if s or mask & 0x8000 or not mask or rn == 15:
            raise SystemExit('0x%08X: ldm/stm form %08X' % (a, op))
        d = {(0, 1): 'LSM_IA', (1, 1): 'LSM_IB', (0, 0): 'LSM_DA', (1, 0): 'LSM_DB'}[(p, u)]
        l = self.mem_pre(a)
        if ld:
            l.append('uint32_t ea = GBAFastLoadMultiple(cpu, R(%d), 0x%04X, %s, &cc);' % (rn, mask, d))
            if w and not (mask >> rn) & 1:
                l.append('R(%d) = ea;' % rn)
        else:
            l.append('uint32_t ea = GBAFastStoreMultiple(cpu, R(%d), 0x%04X, %s, &cc);' % (rn, mask, d))
            if w:
                l.append('R(%d) = ea;' % rn)
        if not w:
            l.append('(void) ea;')
        l.append('cyc += cc + NS;')
        return l, 0

    def run(self):
        name = self.spec['name']
        words = [self.u32(a) for a in range(self.base, self.end, 4)]
        o = self.out
        o.append('/* Generated by tools/gen_arm_native.py from %s: do not edit. */' % self.spec.get('src', 'its spec'))
        o.append('/* %s: 0x%08X-0x%08X, %d words, signature 0x%08X (gsSig32). */' % (name, self.base, self.end, len(words), sig32(words)))
        o.append('#define GS_ARMGEN_%s_BASE 0x%08Xu' % (name.upper(), self.base))
        o.append('#define GS_ARMGEN_%s_WORDS %d' % (name.upper(), len(words)))
        o.append('#define GS_ARMGEN_%s_SIG 0x%08Xu' % (name.upper(), sig32(words)))
        # gsHint16 of the opcode at each entry the caller takes cold (a cheap
        # first check before the signature: other code at the same address).
        o.append('#define GS_ARMGEN_%s_HINT_0 0x%04Xu // its first word' % (name.upper(), ((self.u32(self.base) * 2654435761) & 0xFFFFFFFF) >> 16))
        for e in self.spec.get('hints', []):
            ea = num(e)
            h = ((self.u32(ea) * 2654435761) & 0xFFFFFFFF) >> 16
            o.append('#define GS_ARMGEN_%s_AT_%X 0x%Xu // entry, base + this' % (name.upper(), ea - self.base, ea - self.base))
            o.append('#define GS_ARMGEN_%s_HINT_%X 0x%04Xu' % (name.upper(), ea - self.base, h))
        o.append('')
        o.append('// Runs from `pc` (an instruction of the routine) until the next event, an')
        o.append('// instruction left to the interpreter or a jump out; false if it ran nothing.')
        o.append('// Position independent: B is where the routine is (overlays move it).')
        o.append('static bool _armGen%s(struct ARMCore* cpu, uint32_t pc, const uint32_t B) {' % name)
        o.append('#define R(I) (((uint32_t*) cpu->gprs)[I])')
        o.append('\tconst int32_t start = cpu->cycles, ne = cpu->nextEvent;')
        o.append('\tint32_t cyc = start;')
        o.append('\tconst int32_t P = 1 + cpu->memory.activeSeqCycles32;')
        o.append('\tconst int32_t BR = 2 + cpu->memory.activeNonseqCycles32 + cpu->memory.activeSeqCycles32;')
        o.append('\tconst int32_t NS = cpu->memory.activeNonseqCycles32 - cpu->memory.activeSeqCycles32;')
        o.append('\tbool n = cpu->cpsr.n, z = cpu->cpsr.z, c = cpu->cpsr.c, v = cpu->cpsr.v;')
        o.append('\tuint32_t t;')
        o.append('\t(void) t;')
        o.append('dispatch:')
        o.append('\tswitch (pc - B) {')
        for a in self.addrs:
            o.append('\tcase 0x%Xu: goto A_%08X;' % (a - self.base, a))
        o.append('\tdefault:')
        o.append('\t\tgoto out;')
        o.append('\t}')
        for a in self.addrs:
            for line in self.emit(a):
                o.append(('\t' + line) if not line.startswith('A_') else line)
        o.append('out:')
        o.append('\tif (cyc == start) {')
        o.append('\t\tcpu->gprs[ARM_PC] = pc + WORD_SIZE_ARM;')
        o.append('\t\treturn false;')
        o.append('\t}')
        o.append('\tcpu->cpsr.n = n;')
        o.append('\tcpu->cpsr.z = z;')
        o.append('\tcpu->cpsr.c = c;')
        o.append('\tcpu->cpsr.v = v;')
        o.append('\tcpu->cycles = cyc;')
        o.append('\tcpu->gprs[ARM_PC] = pc;')
        o.append('\tARMWritePC(cpu);')
        o.append('\treturn true;')
        o.append('#undef R')
        o.append('}')
        return '\n'.join(o) + '\n'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('spec')
    ap.add_argument('--iwram', required=True)
    a = ap.parse_args()
    spec = json.load(open(a.spec))
    spec['src'] = a.spec.replace('\\', '/').split('/')[-1]
    mem = open(a.iwram, 'rb').read()
    text = Gen(spec, mem).run()
    import os
    out = os.path.join(os.path.dirname(os.path.abspath(a.spec)), spec['out'])
    open(out, 'w', newline='\n').write(text)
    print('wrote', out, len(text.splitlines()), 'lines')


if __name__ == '__main__':
    main()
