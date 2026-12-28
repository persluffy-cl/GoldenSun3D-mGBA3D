#!/usr/bin/env python3
"""gen_tri_setup.py: The Lost Age's triangle setup as a C native.

The effects' triangle routine (seven variants in the cartridge, copied into
IWRAM) fetches a triangle, sorts it, works its edges and texture steps out and
runs the rows (gs_mixout.c gsTryGs2TriJump). This turns the part before the
rows, and the switch to the lower half after them, into C with
gen_arm_native.py's decoder, but checked against the next event only at a few
points (CHECKS): a stretch between two of them runs whole when its longest
path ends by the event, else the interpreter goes on from there. What differs
between the variants (literal offsets, the canvas size, where the lower half's
code is) is read from the code as it runs, and masked in the signatures.

Usage: gen_tri_setup.py <the English or Spanish ROM> <out.inc>
"""
import struct
import sys

from gen_arm_native import COND, Gen, sig32

SETUP = 0x139608   # variant 0: `add sp, #64; pop`, then the setup itself
ROWS = 0x139868    # its rows' head
TAIL = 0x139980    # `cmp r3, #canvas`, the lower half
TAIL_END = TAIL + 20 * 4
# The game writes this over the culling at S + 0x2C for shaded triangles.
ALT, ALT_END = 0x13b9e4, 0x13b9e4 + 15 * 4
ALL = [0x139610, 0x139ac4, 0x139f88, 0x13a45c, 0x13a93c, 0x13ae2c, 0x13b304]
S = SETUP + 8
CULL, CULL_END = S + 0x2C, S + 0x68
CHECKS = [S, S + 0xC0, S + 0xCC, S + 0x104, S + 0x184, S + 0x238, TAIL]
# (The texture's size is patched into three shifts.)
# Words read live: address -> (mask kept in the signature, what it holds).
LIVE = {S + 0x8: (0xFF000000, 'branch'), S + 0xB8: (0xFFFFF07F, 'shift'), S + 0xE8: (0xFFFFF000, 'imm'), S + 0x140: (0xFFFFF000, 'imm'),
        S + 0x1A0: (0xFFFFF000, 'imm'), S + 0x150: (0xFFFFF07F, 'lsl'), S + 0x158: (0xFFFFF07F, 'lsl'), S + 0x214: (0xFFFFF07F, 'lsl'), S + 0x240: (0xFFFFFF00, 'imm8'), S + 0x244: (0xFFFFFF00, 'imm8'), S + 0x250: (0xFF000000, 'tail'),
        TAIL: (0xFFFFFF00, 'imm8'), TAIL + 4: (0xFF000000, 'back'), TAIL + 8: (0xFFFFF000, 'rot'), TAIL + 0x14: (0xFF000000, 'back'),
        TAIL + 0x28: (0xFFFFF000, 'imm'), TAIL + 0x4C: (0xFF000000, 'back')}
LOAD, BR = 8, 2    # worst cycles of a word load (IWRAM code, waits up to 5), a taken branch


class Tri(Gen):
    def __init__(self, rom):
        super().__init__({'base': SETUP, 'end': TAIL_END}, rom)
        self.addrs = list(range(SETUP, ROWS, 4)) + list(range(ALT, ALT_END, 4)) + list(range(TAIL, TAIL_END, 4))
        self.code = set(self.addrs)

    def u32(self, a):
        return struct.unpack_from('<I', self.mem, a)[0]

    def at(self, a):
        if ALT <= a < ALT_END:
            a += CULL - ALT
        return 'T + 0x%Xu' % (a - TAIL) if a >= TAIL else 'B + 0x%Xu' % (a - SETUP)

    def word(self, a):
        return 'code[(T - B) / 4 + %d]' % ((a - TAIL) // 4) if a >= TAIL else 'code[%d]' % ((a - SETUP) // 4)

    def reg(self, i, a, regshift=False):
        return '(%s)' % self.at(a + 8) if i == 15 else 'R(%d)' % i

    def op2(self, op, a):
        kind = LIVE.get(a, (0, ''))[1]
        w = self.word(a)
        if kind == 'imm8':
            return '(%s & 0xFF)' % w, None, 0
        if kind == 'rot':
            return 'ROR(%s & 0xFF, ((%s >> 8) & 15) * 2)' % (w, w), None, 0  # (no flags there)
        if kind == 'lsl':
            return '(R(%d) << ((%s >> 7) & 31))' % (op & 15, w), None, 0  # (no flags there)
        if kind == 'shift':  # asrs #22 / #23
            return '(uint32_t) ((int32_t) R(6) >> ((%s >> 7) & 31))' % w, '((R(6) >> (((%s >> 7) & 31) - 1)) & 1)' % w, 0
        return super().op2(op, a)

    def next(self, a):
        return CULL_END if a + 4 == ALT_END else a + 4

    def target(self, a):
        off = self.u32(a) & 0xFFFFFF
        return a + 8 + (off - 0x1000000 if off & 0x800000 else off) * 4

    # (C lines, worst cycles, successors, does it fall through)
    def ins(self, a):
        op = self.u32(a)
        t = (op >> 25) & 7
        stop = '{ pc = %s; goto out; }' % self.at(a)
        if t == 5 and not op & (1 << 24):
            to = self.target(a)
            if LIVE.get(a, (0, ''))[1] == 'branch':
                return ['cyc += 3;', 'pc = %s + (uint32_t) ((int32_t) (code[%d] << 8) >> 6);' % (self.at(a + 8), (a - SETUP) // 4), 'goto out;'], 3, []
            if to == ROWS:
                return ['cyc += 3;', 'pc = %s; goto out;' % self.at(to)], 3, []
            assert to in self.code, hex(to)
            return ['cyc += 3;', 'goto A_%X;' % to], 3, [to]
        if t == 0 and (op & 0x0F0000F0) == 0x00000090 and op & 0x0F000000 == 0:
            rd, rn, rs, rm = (op >> 16) & 15, (op >> 12) & 15, (op >> 8) & 15, op & 15
            k = (op >> 21) & 7
            if k == 0 or k == 1:  # mul, mlas
                l = ['cyc += %d + gsnMulWait(R(%d));' % (1 + k, rs), 'R(%d) = R(%d) * R(%d)%s;' % (rd, rm, rs, ' + R(%d)' % rn if k else '')]
                return l + (['n = R(%d) >> 31;' % rd, 'z = !R(%d);' % rd] if op & (1 << 20) else []), 6, []
            assert k == 4, hex(op)  # umull(s)
            l = ['uint64_t d = (uint64_t) R(%d) * R(%d);' % (rm, rs), 'cyc += 2 + _umulWait(R(%d));' % rs, 'R(%d) = d;' % rn, 'R(%d) = d >> 32;' % rd]
            if op & (1 << 20):
                l += ['n = d >> 63;', 'z = !d;']
            return l, 6, []
        if t in (0, 1):
            l, _ = self.dataproc(a, op)
            return [x.replace('cyc += P;', 'cyc += 1;') for x in l], 1, []
        if t in (2, 3):
            assert not op & (1 << 22) and op & (1 << 24) and not op & (1 << 21), hex(op)
            rn, rd = (op >> 16) & 15, (op >> 12) & 15
            if op & (1 << 25):
                off = super().op2(op & ~(1 << 25), a)[0]
            elif LIVE.get(a, (0, ''))[1] == 'imm':
                off = '(%s & 0xFFF)' % self.word(a)
            else:
                off = '0x%Xu' % (op & 0xFFF)
            l = ['uint32_t ea = %s %s %s;' % (self.reg(rn, a), '+' if op & (1 << 23) else '-', off)]
            if op & (1 << 20):
                l += ['if (UNLIKELY(!_triReadable(gba, ea, 4))) %s' % stop, 'cyc += 3 + _triWait32(gba, ea);', 'R(%d) = _triRead(gba, ea);' % rd]
            else:
                l += ['if (UNLIKELY(!_triWritable(ea, 4, B, size))) %s' % stop, 'cyc += 2;', 'iwram[(ea & (GBA_SIZE_IWRAM - 1)) >> 2] = R(%d);' % rd]
            return l, LOAD, []
        assert t == 4, hex(op)
        p, u, w, ld, rn, mask = (op >> 24) & 1, (op >> 23) & 1, (op >> 21) & 1, (op >> 20) & 1, (op >> 16) & 15, op & 0xFFFF
        assert not mask >> 15 and not op & (1 << 22) and (p, u) in ((0, 1), (1, 0))
        regs = [i for i in range(15) if (mask >> i) & 1]
        k = len(regs)
        assert not (w and rn in regs)
        l = ['uint32_t ea = R(%d)%s;' % (rn, '' if u else ' - %d' % (4 * k))]
        if ld:
            l += ['if (UNLIKELY(!_triReadable(gba, ea, %d))) %s' % (4 * k, stop), 'cyc += 2 + _triWaitN(gba, ea, %d);' % k]
            l += ['uint32_t l%d = _triRead(gba, ea + %d);' % (i, 4 * j) for j, i in enumerate(regs)]
            l += ['R(%d) = l%d;' % (i, i) for i in regs]
        else:
            l += ['if (UNLIKELY(!_triWritable(ea, %d, B, size))) %s' % (4 * k, stop), 'cyc += %d;' % (1 + k)]
            l += ['iwram[((ea & (GBA_SIZE_IWRAM - 1)) >> 2) + %d] = R(%d);' % (j, i) for j, i in enumerate(regs)]
        if w:
            l.append('R(%d) = ea%s;' % (rn, ' + %d' % (4 * k) if u else ''))
        return l, 3 + 6 * k, []

    # The longest way (cycles) from `a` to the next check, or out.
    def worst(self, a, first=True, memo=None):
        memo = {} if memo is None else memo
        if a == ROWS or (a in CHECKS and not first):
            return 0
        if a in memo:
            return memo[a]
        memo[a] = 10 ** 6  # (a loop with no check in it)
        op = self.u32(a)
        l, cost, to = self.ins(a)
        always = op >> 28 == 14
        gone = ((op >> 25) & 7) == 5 and always
        after = 0 if gone else max(self.worst(x, False, memo) for x in ([CULL, ALT] if a + 4 == CULL else [self.next(a)]))
        ways = [cost + max([self.worst(t, False, memo) for t in to] or [0])]
        if not gone:
            ways.append((cost if always else 1) + after)
            if not to:
                ways.append(cost + after)
        memo[a] = max(ways)
        return memo[a]

    def text(self):
        targets = {t for a in self.addrs for t in self.ins(a)[2]} | set(CHECKS) | {ALT, CULL_END}
        o = ['/* Generated by tools/gs3d/gen_tri_setup.py: do not edit. */']

        def sig(lo, hi):
            return sig32([self.u32(a) & LIVE.get(a, (0xFFFFFFFF, ''))[0] for a in range(lo, hi, 4)])
        # (The setup's with the culling's words left out, theirs apart.)
        whole = sig32([self.u32(a) & LIVE.get(a, (0xFFFFFFFF, ''))[0] for a in range(SETUP, ROWS, 4) if not CULL <= a < CULL_END])
        o += ['#define GS_TRI_SETUP_WORDS %d' % ((ROWS - SETUP) // 4), '#define GS_TRI_TAIL_WORDS %d' % ((TAIL_END - TAIL) // 4),
              '#define GS_TRI_SETUP_SIG 0x%08Xu' % whole, '#define GS_TRI_CULL %d' % ((CULL - SETUP) // 4), '#define GS_TRI_CULL_WORDS %d' % ((CULL_END - CULL) // 4),
              '#define GS_TRI_CULL_SIG 0x%08Xu' % sig(CULL, CULL_END), '#define GS_TRI_SHADE_SIG 0x%08Xu' % sig(ALT, ALT_END), '#define GS_TRI_TAIL_SIG 0x%08Xu' % sig(TAIL, TAIL_END),
              '#define GS_TRI_TAIL_BRANCH %d // the word that branches there' % ((S + 0x250 - SETUP) // 4),
              '#define GS_TRI_TAIL_BACK 0x%X // where its last branch goes' % (S + 0x238 - SETUP),
              'static const struct { uint8_t at; uint32_t mask; } gsTriSetupLive[] = { %s };' % ', '.join('{ %d, 0x%08Xu }' % ((a - SETUP) // 4, m) for a, (m, k) in sorted(LIVE.items()) if a < TAIL),
              'static const struct { uint8_t at; uint32_t mask; } gsTriTailLive[] = { %s };' % ', '.join('{ %d, 0x%08Xu }' % ((a - TAIL) // 4, m) for a, (m, k) in sorted(LIVE.items()) if a >= TAIL),
              '// Where it can start: the first word there, and how far in (the lower',
              "// half's from its own start).",
              'static const struct { uint32_t op; uint16_t at; } gsTriEntry[] = { %s };' % ', '.join('{ 0x%08Xu, 0x%X }' % (self.u32(a), a - SETUP) for a in CHECKS if a != TAIL),
              '', '// From `pc`, one of those, to the rows, the event or an exit; false if it ran nothing.',
              'static __attribute__((noinline)) bool _triSetup(struct ARMCore* cpu, struct GBA* gba, uint32_t pc, const uint32_t B, const uint32_t T, const uint32_t size, const bool shaded) {',
              '\tuint32_t* const iwram = (uint32_t*) gba->memory.iwram;', '\tconst uint32_t* const code = &iwram[(B & (GBA_SIZE_IWRAM - 1)) >> 2];',
              '\tuint32_t* const gprs = (uint32_t*) cpu->gprs;', '\tconst int32_t start = cpu->cycles, ne = cpu->nextEvent;', '\tint32_t cyc = start;',
              '\tbool n = cpu->cpsr.n, z = cpu->cpsr.z, c = cpu->cpsr.c, v = cpu->cpsr.v;',
              '#define R(I) r##I', '\tuint32_t ' + ', '.join('r%d = gprs[%d]' % (i, i) for i in range(15)) + ';']
        for a in CHECKS:
            o.append('\tif (pc == %s) goto A_%X;' % (self.at(a), a))
        o.append('\treturn false;')
        for a in self.addrs:
            op = self.u32(a)
            l, cost, to = self.ins(a)
            if a in targets:
                o.append('A_%X:' % a)
            if a in CHECKS:
                w = self.worst(a)
                assert w < 10 ** 5
                print('  check %X: up to %d cycles' % (a - SETUP, w))
                o.append('\tif (cyc + %d > ne) { pc = %s; goto out; }' % (w, self.at(a)))
            cond = COND[op >> 28]
            if LIVE.get(a, (0, ''))[1] == 'tail':
                assert self.target(a) == TAIL
            if cond is None:
                o.append('\t{ ' + ' '.join(l) + ' }')
            else:
                o.append('\tif (%s) { ' % cond + ' '.join(l) + ' } else { cyc += 1; }')
            if a + 4 == CULL:
                o.append('\tif (shaded) { goto A_%X; }' % ALT)
            if a + 4 == ALT_END:
                o.append('\tgoto A_%X;' % CULL_END)
            if a + 4 == ROWS:
                o.append('\tpc = %s;' % self.at(ROWS))
                o.append('\tgoto out;')
        o += ['out:', '\tif (cyc == start) {', '\t\treturn false;', '\t}']
        o += ['\t' + ' '.join('gprs[%d] = r%d;' % (i, i) for i in range(15))]
        o += ['\tcpu->cpsr.n = n;', '\tcpu->cpsr.z = z;', '\tcpu->cpsr.c = c;', '\tcpu->cpsr.v = v;', '\tcpu->cycles = cyc;', '\t++gsIwramWriteGen;',
              '\tcpu->gprs[ARM_PC] = pc;', '\tARMWritePC(cpu);', '\treturn true;', '#undef R', '}', '']
        return '\n'.join(o)


def main():
    rom = open(sys.argv[1], 'rb').read()
    t = Tri(rom)
    # Every variant is the same code once its live words are masked.
    u32 = t.u32
    for s in ALL:
        tail = s + 0x250 + 8 + (u32(s + 0x250) & 0xFFFFFF) * 4
        for a in t.addrs:
            if ALT <= a < ALT_END:
                continue
            b = a - TAIL + tail if a >= TAIL else a - S + s
            m = LIVE.get(a, (0xFFFFFFFF, ''))[0]
            assert u32(a) & m == u32(b) & m, (hex(s), hex(a), hex(u32(a)), hex(u32(b)))
        for x in (0x4, 0x14, 0x4C):
            off = (u32(tail + x) & 0xFFFFFF) - 0x1000000
            assert tail + x + 8 + off * 4 - s == t.target(TAIL + x) - S, hex(s)
    open(sys.argv[2], 'w', newline='\n').write(t.text())


if __name__ == '__main__':
    main()
