#!/usr/bin/env python3
"""gen_native.py: threaded Thumb natives for gs_particles.c, from the ROM.

Writes the same kind of code as the hand-written natives (gsTryActorJump):
every covered instruction a GS_T label running it at the interpreter's
timing through the GsNer helpers (gs_particles.c) and gs_gen_helpers.inc,
straight-line code and known branches by goto, the rest through `dispatch`.
Anything it can't run natively (IO / VRAM accesses, ARM targets, swi, ...)
is left to the interpreter at that instruction, so a native is exact by
construction: its state at `out` is the interpreter's at that PC.

Usage: python gen_native.py spec.json --rom <your ROM> [--state <savestate>]
The spec (JSON; numbers may be "0x..." strings):
  name       C suffix (gsTryGen<name>, _gen<name>CodeOk, counters)
  rom        the GBA ROM
  state      optional mGBA savestate (.ss PNG) for EWRAM / IWRAM code bytes
  out        the .inc to write (included by gs_particles.c)
  cover      [[start, end), ...] instruction ranges to translate, walked from
             `entries` (default: each range's start) along the control flow
  cover_from {"file": ..., "func": ...}: exactly the GS_T labels of a
             hand-written native instead (to check the generator against it)
  nohook     [[start, end), ...] covered code the interpreter doesn't enter
             the native at (shared thunks / helpers)
  counters   optional [entries, steps] globals to count in (default
             gsGen<name>Entries / gsGen<name>Steps, defined here)
  gate       optional GS_NAT_GATE bit
  hooks      optional .inc for arm.c: hook marks + the call (new natives)
"""
import json
import os
import re
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import coverlist

ROM_BASE = 0x08000000


def num(x):
    return int(x, 0) if isinstance(x, str) else x


def sx(v, bits):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v


def load_state(path):
    b = open(path, 'rb').read()
    if b[:8] != b'\x89PNG\r\n\x1a\n':
        raise SystemExit('not a PNG savestate: ' + path)
    o = 8
    while o + 8 <= len(b):
        ln = struct.unpack('>I', b[o:o + 4])[0]
        typ = b[o + 4:o + 8]
        if typ == b'gbAs':
            st = zlib.decompress(b[o + 8:o + 8 + ln])
            return st[0x21000:0x61000], st[0x19000:0x21000]
        o += 12 + ln
    raise SystemExit('no gbAs chunk in ' + path)


class Mem:
    def __init__(self, rom, ewram=None, iwram=None):
        self.rom, self.ewram, self.iwram = rom, ewram, iwram

    def buf(self, addr):
        reg = addr >> 24
        if 8 <= reg <= 0xD:
            return self.rom, addr & 0x01FFFFFF
        if reg == 2 and self.ewram:
            return self.ewram, addr & 0x3FFFF
        if reg == 3 and self.iwram:
            return self.iwram, addr & 0x7FFF
        raise SystemExit('no bytes for 0x%08X (give a savestate for RAM code)' % addr)

    def u16(self, addr):
        b, o = self.buf(addr)
        return b[o] | b[o + 1] << 8

    def u32(self, addr):
        return self.u16(addr) | self.u16(addr + 2) << 16


def sig16(vals):
    """gs_sig.h's signature: rotate-left-5 and xor, seed 0x811C9DC5."""
    h = 0x811C9DC5
    for v in vals:
        h = (v ^ (((h << 5) | (h >> 27)) & 0xFFFFFFFF)) & 0xFFFFFFFF
    return h


def is_rom(a):
    return 8 <= a >> 24 <= 0xD


def h(a):
    return '0x%08X' % a


def R(i):
    return 'r[ARM_LR]' if i == 14 else 'r[%d]' % i


def plus(base, imm):
    return base if not imm else '%s + %d' % (base, imm)


def rlist(mask):
    names = ['r%d' % i for i in range(8) if mask >> i & 1]
    if mask >> 14 & 1:
        names.append('lr')
    if mask >> 15 & 1:
        names.append('pc')
    return '{' + ', '.join(names) + '}'


def mask_c(mask):
    parts = []
    for i in range(16):
        if mask >> i & 1:
            parts.append('(1u << %s)' % ('ARM_LR' if i == 14 else 'ARM_PC' if i == 15 else str(i)))
    # An empty list (`pop {pc}` passes its mask without pc) is 0.
    return ' | '.join(parts) or '0'


CONDS = ['eq', 'ne', 'cs', 'cc', 'mi', 'pl', 'vs', 'vc', 'hi', 'ls', 'ge', 'lt', 'gt', 'le']
COND_C = ['s.z', '!s.z', 's.c', '!s.c', 's.n', '!s.n', 's.v', '!s.v', 's.c && !s.z', '!s.c || s.z',
          '_nGe(&s)', '!_nGe(&s)', '_nGt(&s)', '_nLe(&s)']


class Insn:
    """One decoded instruction: `succ` the fall-through (None: none),
    `targets` static branch targets, `calls` bl targets, `ok` whether it
    runs natively (else `why`)."""

    def __init__(self, a, op):
        self.a, self.op = a, op
        self.succ = a + 2
        self.targets = []
        self.calls = []
        self.ok = True
        self.why = ''
        self.asm = '.hword 0x%04X' % op
        self.lit = None  # folded ROM literal address
        self.kind = None
        self.f = {}

    def bad(self, why):
        self.ok, self.why = False, why
        return self


def decode(mem, a):
    op = mem.u16(a)
    i = Insn(a, op)
    f = i.f
    top = op >> 13
    if top == 0:
        if (op >> 11) & 3 == 3:  # add / sub
            imm, sub = op >> 10 & 1, op >> 9 & 1
            f.update(rd=op & 7, rs=op >> 3 & 7, rn=op >> 6 & 7, imm=imm, sub=sub)
            i.kind = 'addsub'
            i.asm = '%s r%d, r%d, %s' % ('subs' if sub else 'adds', f['rd'], f['rs'],
                                          ('#%d' if imm else 'r%d') % f['rn'])
        else:
            sh = ['lsls', 'lsrs', 'asrs'][op >> 11 & 3]
            f.update(rd=op & 7, rm=op >> 3 & 7, imm=op >> 6 & 31, sh=op >> 11 & 3)
            i.kind = 'shimm'
            i.asm = '%s r%d, r%d, #%d' % (sh, f['rd'], f['rm'], f['imm'])
        return i
    if top == 1:
        f.update(o=op >> 11 & 3, rd=op >> 8 & 7, imm=op & 0xFF)
        i.kind = 'imm8'
        i.asm = '%s r%d, #%d' % (['movs', 'cmp', 'adds', 'subs'][f['o']], f['rd'], f['imm'])
        return i
    if op & 0xFC00 == 0x4000:
        f.update(o=op >> 6 & 15, rd=op & 7, rs=op >> 3 & 7)
        i.kind = 'alu'
        names = ['ands', 'eors', 'lsls', 'lsrs', 'asrs', 'adcs', 'sbcs', 'rors', 'tst', 'negs', 'cmp', 'cmn',
                 'orrs', 'muls', 'bics', 'mvns']
        i.asm = '%s r%d, r%d' % (names[f['o']], f['rd'], f['rs'])
        return i
    if op & 0xFC00 == 0x4400:
        o = op >> 8 & 3
        rd = (op & 7) | (op >> 4 & 8)
        rm = op >> 3 & 15
        f.update(o=o, rd=rd, rm=rm)
        rn = lambda x: {13: 'sp', 14: 'lr', 15: 'pc'}.get(x, 'r%d' % x)
        if o == 3:
            i.kind = 'bx'
            i.asm = 'bx %s' % rn(rm)
            i.succ = None
            if op & 0x80:
                return i.bad('blx')
            return i
        i.kind = 'hi'
        i.asm = '%s %s, %s' % (['add', 'cmp', 'mov'][o], rn(rd), rn(rm))
        if rd == 15 and o != 1:
            i.succ = None
        return i
    if op & 0xF800 == 0x4800:
        rd, imm = op >> 8 & 7, (op & 0xFF) << 2
        f.update(rd=rd, addr=((a + 4) & ~3) + imm)
        i.kind = 'ldrpc'
        i.asm = 'ldr r%d, =[0x%08X]' % (rd, f['addr'])
        if is_rom(a):
            i.lit = f['addr']
        return i
    if op & 0xF000 == 0x5000:
        o = op >> 9 & 7
        f.update(o=o, rd=op & 7, rb=op >> 3 & 7, ro=op >> 6 & 7)
        i.kind = 'ldst_reg'
        i.asm = '%s r%d, [r%d, r%d]' % (['str', 'strh', 'strb', 'ldrsb', 'ldr', 'ldrh', 'ldrb', 'ldrsh'][o],
                                       f['rd'], f['rb'], f['ro'])
        return i
    if op & 0xE000 == 0x6000:
        b, l = op >> 12 & 1, op >> 11 & 1
        imm = (op >> 6 & 31) * (1 if b else 4)
        f.update(b=b, l=l, imm=imm, rd=op & 7, rb=op >> 3 & 7)
        i.kind = 'ldst_imm'
        i.asm = '%s r%d, [r%d, #%d]' % (('ldr' if l else 'str') + ('b' if b else ''), f['rd'], f['rb'], imm)
        return i
    if op & 0xF000 == 0x8000:
        l = op >> 11 & 1
        f.update(l=l, imm=(op >> 6 & 31) * 2, rd=op & 7, rb=op >> 3 & 7)
        i.kind = 'ldst_h'
        i.asm = '%s r%d, [r%d, #%d]' % ('ldrh' if l else 'strh', f['rd'], f['rb'], f['imm'])
        return i
    if op & 0xF000 == 0x9000:
        l = op >> 11 & 1
        f.update(l=l, rd=op >> 8 & 7, imm=(op & 0xFF) << 2)
        i.kind = 'ldst_sp'
        i.asm = '%s r%d, [sp, #%d]' % ('ldr' if l else 'str', f['rd'], f['imm'])
        return i
    if op & 0xF000 == 0xA000:
        sp = op >> 11 & 1
        f.update(sp=sp, rd=op >> 8 & 7, imm=(op & 0xFF) << 2)
        i.kind = 'addr'
        i.asm = 'add r%d, %s, #%d' % (f['rd'], 'sp' if sp else 'pc', f['imm'])
        return i
    if op & 0xFF00 == 0xB000:
        imm = (op & 0x7F) << 2
        f.update(imm=-imm if op & 0x80 else imm)
        i.kind = 'addsp'
        i.asm = 'add sp, #%d' % f['imm']
        return i
    if op & 0xF600 == 0xB400:
        l, rbit = op >> 11 & 1, op >> 8 & 1
        mask = op & 0xFF
        if rbit:
            mask |= 1 << (15 if l else 14)
        f.update(l=l, mask=mask)
        i.kind = 'pushpop'
        i.asm = '%s %s' % ('pop' if l else 'push', rlist(mask))
        if l and mask >> 15 & 1:
            i.succ = None
        if not mask:
            return i.bad('empty list')
        return i
    if op & 0xF000 == 0xC000:
        l = op >> 11 & 1
        f.update(l=l, rb=op >> 8 & 7, mask=op & 0xFF)
        i.kind = 'ldstm'
        i.asm = '%s r%d!, %s' % ('ldmia' if l else 'stmia', f['rb'], rlist(f['mask']))
        if not f['mask']:
            return i.bad('empty list')
        return i
    if op & 0xF000 == 0xD000:
        cond = op >> 8 & 15
        if cond == 15:
            i.asm = 'swi 0x%02X' % (op & 0xFF)
            return i.bad('swi')
        if cond == 14:
            return i.bad('undefined')
        t = a + 4 + (sx(op & 0xFF, 8) << 1)
        f.update(cond=cond, t=t)
        i.kind = 'bcond'
        i.targets = [t]
        i.asm = 'b%s 0x%08X' % (CONDS[cond], t)
        return i
    if op & 0xF800 == 0xE000:
        t = a + 4 + (sx(op & 0x7FF, 11) << 1)
        f.update(t=t)
        i.kind = 'b'
        i.targets = [t]
        i.succ = None
        i.asm = 'b 0x%08X' % t
        return i
    if op & 0xF800 == 0xF000:
        lr = a + 4 + (sx(op & 0x7FF, 11) << 12)
        f.update(lr=lr)
        i.kind = 'bl1'
        op2 = mem.u16(a + 2)
        if op2 & 0xF800 == 0xF800:
            t = lr + ((op2 & 0x7FF) << 1)
            i.calls = [t]
            i.asm = 'bl 0x%08X' % t
        else:
            i.asm = 'bl (first half)'
        return i
    if op & 0xF800 == 0xF800:
        f.update(lo=(op & 0x7FF) << 1)
        i.kind = 'bl2'
        i.succ = None
        i.asm = 'bl (second half)'
        return i
    return i.bad('unsupported')


class Gen:
    def __init__(self, spec, mem):
        self.spec, self.mem = spec, mem
        self.name = spec['name']
        self.insns = {}
        self.cover = set()
        self.ram_ranges = []  # covered RAM code, [lo, hi)

    def walk(self, ranges, entries):
        inside = lambda x: any(lo <= x < hi for lo, hi in ranges)
        todo = list(entries)
        seen = set()
        while todo:
            a = todo.pop()
            if a in seen or not inside(a):
                continue
            seen.add(a)
            i = decode(self.mem, a)
            self.insns[a] = i
            if i.ok:
                self.cover.add(a)
            nxt = []
            if i.kind == 'bl1':
                nxt += [a + 2] + i.calls + [a + 4]
            elif i.succ is not None:
                nxt.append(i.succ)
            nxt += i.targets
            todo += [x for x in nxt if x not in seen]

    def exact(self, addrs, strict=True):
        for a in addrs:
            i = decode(self.mem, a)
            self.insns[a] = i
            if not i.ok:
                if strict:
                    raise SystemExit('cover_from label 0x%08X: %s (%s)' % (a, i.asm, i.why))
                continue
            self.cover.add(a)

    def from_list(self, groups):
        """A profile's hot instructions (see coverlist.py): the groups whose
        code is still there in the ROM / savestate."""
        keep = []
        self.stale = 0
        for addrs, sig in coverlist.unpack(groups):
            try:
                same = coverlist.signature(self.mem.u16(a) for a in addrs) == sig
            except SystemExit:
                same = False
            if same:
                keep += addrs
            else:
                self.stale += len(addrs)
        self.exact(keep, strict=False)

    def finish(self):
        # A bl's halves run together or not at all.
        for a in sorted(self.cover):
            i = self.insns[a]
            if i.kind == 'bl1' and a + 2 not in self.cover:
                self.cover.discard(a)
            # A lone second half (`mov lr, rX; bl` calls through a register,
            # La Edad Perdida's way into IWRAM code) may change region, which
            # the threaded branch doesn't model: the interpreter takes it.
            if i.kind == 'bl2' and (a - 2 not in self.cover or self.insns[a - 2].kind != 'bl1'):
                self.cover.discard(a)
        ram = sorted(a for a in self.cover if not is_rom(a))
        for a in ram:
            if self.ram_ranges and self.ram_ranges[-1][1] == a:
                self.ram_ranges[-1][1] = a + 2
            else:
                self.ram_ranges.append([a, a + 2])
        # RAM code is checked a chunk (about a function) at a time, when the
        # run first enters it through `dispatch`; static branches between
        # chunks go through the interpreter (and back in at the hook).
        self.chunks = []
        for lo, hi in self.ram_ranges:
            c = self.chunks[-1] if self.chunks else None
            if c and lo - c[-1][1] <= 64 and lo >> 24 == c[-1][0] >> 24:
                c.append([lo, hi])
            else:
                self.chunks.append([[lo, hi]])
        self.chunk_of = {}
        for k, c in enumerate(self.chunks):
            for lo, hi in c:
                for a in range(lo, hi, 2):
                    self.chunk_of[a] = k
        # Stores are kept off the RAM code (spans with small gaps merged).
        self.guard_spans = []
        for lo, hi in self.ram_ranges:
            if self.guard_spans and lo - self.guard_spans[-1][1] <= 256:
                self.guard_spans[-1][1] = hi
            else:
                self.guard_spans.append([lo, hi])
        self.cur = None

    def cov(self, t):
        """Whether the instruction being emitted can go on to `t` natively."""
        if t not in self.cover:
            return False
        if self.cur is None or is_rom(self.cur) and is_rom(t):
            return True
        return self.chunk_of.get(self.cur, -1) == self.chunk_of.get(t, -2)

    # Successor / branch endings.
    def nxt(self, n):
        return ('GS_T_NEXT(%s);' if self.cov(n) else 'GS_T_STOP(%s);') % h(n)

    def guard(self, var, size):
        conds = []
        for lo, hi in self.guard_spans:
            conds.append('%s - 0x%08Xu < 0x%Xu' % (var, (lo - size + 1) & 0xFFFFFFFF, hi - lo + size - 1))
        return ' || '.join(conds)

    def store(self, size, addr, val, n):
        macro = {4: 'GS_T_STORE', 2: 'GS_T_STORE16', 1: 'GS_T_STORE8'}[size]
        if self.ram_ranges:
            return '{ uint32_t ga = %s; if (%s) { goto out; } %s(ga, %s); } %s' % (
                addr, self.guard('ga', size), macro, val, self.nxt(n))
        return '%s(%s, %s); %s' % (macro, addr, val, self.nxt(n))

    def load(self, rd, fn, addr, n):
        return 'GS_T_LOAD(%d, %s(&s, %s, pc)); %s' % (rd, fn, addr, self.nxt(n))

    def operand(self, i, reg):
        return '0x%08Xu' % (i.a + 4) if reg == 15 else R(reg)

    def body(self, i):
        f, a, n = i.f, i.a, i.a + 2
        k = i.kind
        if k == 'shimm':
            rd, rm, imm = f['rd'], f['rm'], f['imm']
            if f['sh'] == 0:
                e = '_nNz(&s, %s)' % R(rm) if not imm else '_nLsl(&s, %s, %d)' % (R(rm), imm)
            elif f['sh'] == 1:
                e = '_gLsr32(&s, %s)' % R(rm) if not imm else '_nLsr(&s, %s, %d)' % (R(rm), imm)
            else:
                e = '_gAsr32(&s, %s)' % R(rm) if not imm else '_nAsr(&s, %s, %d)' % (R(rm), imm)
            return '%s = %s; %s' % (R(rd), e, self.nxt(n))
        if k == 'addsub':
            b = str(f['rn']) if f['imm'] else R(f['rn'])
            return '%s = %s(&s, %s, %s); %s' % (R(f['rd']), '_nSub' if f['sub'] else '_nAdd', R(f['rs']), b,
                                               self.nxt(n))
        if k == 'imm8':
            rd, imm, o = f['rd'], f['imm'], f['o']
            if o == 0:
                return '%s = _nNz(&s, %d); %s' % (R(rd), imm, self.nxt(n))
            if o == 1:
                return '_nSub(&s, %s, %d); %s' % (R(rd), imm, self.nxt(n))
            return '%s = %s(&s, %s, %d); %s' % (R(rd), '_nAdd' if o == 2 else '_nSub', R(rd), imm, self.nxt(n))
        if k == 'alu':
            o, d, m = f['o'], R(f['rd']), R(f['rs'])
            simple = {0: '%s & %s', 1: '%s ^ %s', 12: '%s | %s', 14: '%s & ~%s'}
            if o in simple:
                return '%s = _nNz(&s, %s); %s' % (d, simple[o] % (d, m), self.nxt(n))
            if o in (2, 3, 4, 7):
                fn = {2: '_gLslR', 3: '_gLsrR', 4: '_gAsrR', 7: '_gRorR'}[o]
                return '%s = %s(&s, %s, %s); %s' % (d, fn, d, m, self.nxt(n))
            if o == 5:
                return '%s = _gAdc(&s, %s, %s); %s' % (d, d, m, self.nxt(n))
            if o == 6:
                return '%s = _gSbc(&s, %s, %s); %s' % (d, d, m, self.nxt(n))
            if o == 8:
                return '_nNz(&s, %s & %s); %s' % (d, m, self.nxt(n))
            if o == 9:
                return '%s = _nSub(&s, 0, %s); %s' % (d, m, self.nxt(n))
            if o == 10:
                return '_nSub(&s, %s, %s); %s' % (d, m, self.nxt(n))
            if o == 11:
                return '_nAdd(&s, %s, %s); %s' % (d, m, self.nxt(n))
            if o == 13:
                return '%s = _gMul(&s, %s, %s, pc); %s' % (d, d, m, self.nxt(n))
            return '%s = _nNz(&s, ~%s); %s' % (d, m, self.nxt(n))
        if k == 'hi':
            o, rd, rm = f['o'], f['rd'], f['rm']
            src = self.operand(i, rm)
            if o == 1:
                return '_nSub(&s, %s, %s); %s' % (self.operand(i, rd), src, self.nxt(n))
            if rd == 15:
                t = '0x%08Xu + %s' % (a + 4, src) if o == 0 else src
                return ('{ uint32_t t = %s; if (!_gJump(&s, t, s.p)) { goto out; } GS_T_DISP(t & ~1u); }' % t)
            e = '%s + %s' % (R(rd), src) if o == 0 else src
            return '%s = %s; _nAlu(&s); %s' % (R(rd), e, self.nxt(n))
        if k == 'bx':
            src = self.operand(i, f['rm'])
            return '{ uint32_t t = %s; if (!_gBx(&s, t)) { goto out; } GS_T_DISP(t & ~1u); }' % src
        if k == 'ldrpc':
            if i.lit is not None:
                return '%s = 0x%08Xu; _gRomCost32(&s, %d); %s' % (R(f['rd']), self.mem.u32(i.lit), i.lit >> 24,
                                                                   self.nxt(n))
            return self.load(f['rd'], '_nLoad32', '0x%08Xu' % f['addr'], n)
        if k == 'ldst_reg':
            o, rd = f['o'], f['rd']
            addr = '%s + %s' % (R(f['rb']), R(f['ro']))
            if o == 0:
                return self.store(4, addr, R(rd), n)
            if o == 1:
                return self.store(2, addr, R(rd), n)
            if o == 2:
                return self.store(1, addr, R(rd), n)
            fn = {3: '_gLoad8sAny', 4: '_nLoadAny32', 5: '_gLoad16Any', 6: '_nLoad8Any', 7: '_gLoad16sAny'}[o]
            return self.load(rd, fn, addr, n)
        if k == 'ldst_imm':
            addr = plus(R(f['rb']), f['imm'])
            if f['l']:
                return self.load(f['rd'], '_nLoad8Any' if f['b'] else '_nLoadAny32', addr, n)
            return self.store(1 if f['b'] else 4, addr, R(f['rd']), n)
        if k == 'ldst_h':
            addr = plus(R(f['rb']), f['imm'])
            if f['l']:
                return self.load(f['rd'], '_gLoad16Any', addr, n)
            return self.store(2, addr, R(f['rd']), n)
        if k == 'ldst_sp':
            addr = plus('r[13]', f['imm'])
            if f['l']:
                return self.load(f['rd'], '_nLoad32', addr, n)
            return self.store(4, addr, R(f['rd']), n)
        if k == 'addr':
            if f['sp']:
                e = plus('r[13]', f['imm'])
            else:
                e = '0x%08Xu' % (((a + 4) & ~3) + f['imm'])
            return '%s = %s; _nAlu(&s); %s' % (R(f['rd']), e, self.nxt(n))
        if k == 'addsp':
            imm = f['imm']
            return 'r[13] %s= %d; _nAlu(&s); %s' % ('-' if imm < 0 else '+', abs(imm), self.nxt(n))
        if k == 'pushpop':
            mask = f['mask']
            cnt = bin(mask).count('1')
            if not f['l']:
                g = ''
                if self.ram_ranges:
                    g = 'if (%s) { goto out; } ' % self.guard('(r[13] - %d)' % (4 * cnt), 4 * cnt)
                return '%sif (!_gPush(&s, %s, pc)) { goto out; } %s' % (g, mask_c(mask), self.nxt(n))
            if mask >> 15 & 1:
                return ('if (!_gPopPc(&s, %s, pc)) { goto out; } GS_T_DISP(r[ARM_PC] & ~1u);' %
                        mask_c(mask & 0x7FFF))
            return 'if (!_nPop(&s, %s, pc)) { goto out; } %s' % (mask_c(mask), self.nxt(n))
        if k == 'ldstm':
            rb, mask = f['rb'], f['mask']
            if f['l']:
                return 'if (!_gLdm(&s, %d, %s, pc)) { goto out; } %s' % (rb, mask_c(mask), self.nxt(n))
            g = ''
            if self.ram_ranges:
                g = 'if (%s) { goto out; } ' % self.guard(R(rb), 4 * bin(mask).count('1'))
            return '%sif (!_gStm(&s, %d, %s, pc)) { goto out; } %s' % (g, rb, mask_c(mask), self.nxt(n))
        if k == 'bcond':
            t, c = f['t'], COND_C[f['cond']]
            tin, nin = self.cov(t), self.cov(n)
            macro = {(1, 1): 'GS_T_BR', (0, 1): 'GS_T_BRX', (1, 0): 'GS_T_BRS', (0, 0): 'GS_T_BRXS'}[(tin, nin)]
            return '%s(%s, %s, %s);' % (macro, c, h(t), h(n))
        if k == 'b':
            t = f['t']
            return ('GS_T_B(%s);' if self.cov(t) else 'GS_T_BOUT(%s);') % h(t)
        if k == 'bl1':
            return 'r[ARM_LR] = 0x%08Xu; _nAlu(&s); %s' % (f['lr'], self.nxt(n))
        if k == 'bl2':
            return ('{ uint32_t t = r[ARM_LR] + 0x%Xu; r[ARM_LR] = 0x%08Xu; _nBranch(&s, true); GS_T_DISP(t); }' %
                    (f['lo'], a + 3))
        raise AssertionError(k)

    def rom_hash_ranges(self):
        spans = set()
        for a in self.cover:
            if is_rom(a):
                spans.add((a & 0x01FFFFFF, 2))
                i = self.insns[a]
                if i.lit is not None:
                    spans.add((i.lit & 0x01FFFFFF, 4))
        out = []
        for o, ln in sorted(spans):
            if out and out[-1][1] >= o:
                out[-1][1] = max(out[-1][1], o + ln)
            else:
                out.append([o, o + ln])
        return out

    def emit(self):
        n = self.name
        sp = self.spec
        lines = []
        w = lines.append
        w('/* Generated by tools/gen_native.py from %s: do not edit. */' % sp.get('_path', 'a spec'))
        if sp.get('comment'):
            w('/* %s */' % sp['comment'])
        cnt = sp.get('counters')
        if cnt:
            ce, cs = cnt
            w('extern unsigned %s, %s;' % (ce, cs))
        else:
            ce, cs = 'gsGen%sEntries' % n, 'gsGen%sSteps' % n
            w('unsigned %s = 0;' % ce)
            w('unsigned %s = 0;' % cs)
        hr = self.rom_hash_ranges()
        hsum = 0
        for lo, hi in hr:
            for o in range(lo, hi):
                hsum = (hsum * 31 + self.mem.rom[o]) & 0xFFFFFFFF
        top = max([hi for lo, hi in hr] or [0])
        w('')
        w('static bool _gen%sCodeOk(struct GBA* gba) {' % n)
        w('\tstatic const void* checkedRom;')
        w('\tstatic bool ok;')
        w('\tif (checkedRom == gsRomKey) {')
        w('\t\treturn ok;')
        w('\t}')
        w('\tcheckedRom = gsRomKey;')
        w('\tok = false;')
        w('\tif (gba->memory.romSize < 0x%Xu) {' % top)
        w('\t\treturn false;')
        w('\t}')
        w('\tstatic const uint32_t ranges[][2] = {')
        for k in range(0, len(hr), 4):
            w('\t\t' + ' '.join('{ 0x%05X, 0x%05X },' % tuple(x) for x in hr[k:k + 4]))
        w('\t};')
        w('\tconst uint8_t* rom = (const uint8_t*) gba->memory.rom;')
        w('\tuint32_t h = 0;')
        w('\tsize_t k;')
        w('\tfor (k = 0; k < sizeof(ranges) / sizeof(*ranges); ++k) {')
        w('\t\tuint32_t i;')
        w('\t\tfor (i = ranges[k][0]; i < ranges[k][1]; ++i) {')
        w('\t\t\th = h * 31 + rom[i];')
        w('\t\t}')
        w('\t}')
        w('\tok = h == 0x%08Xu;' % hsum)
        w('\treturn ok;')
        w('}')
        nch = len(self.chunks)
        if nch:
            w('')
            w('// The RAM code it runs, a chunk (about a function) at a time: each')
            w('// checked by its signature (gs_sig.h) once per run, when the run first')
            w('// gets there (its own stores never go onto it).')
            w('static const uint32_t gsGen%sChunk[][2] = {' % n)
            for k in range(0, nch, 4):
                w('\t' + ' '.join('{ 0x%08Xu, 0x%08Xu },' % (c[0][0], c[-1][1]) for c in self.chunks[k:k + 4]))
            w('};')
            w('')
            w('// The chunk holding `pc`, -1 for none.')
            w('static int _gen%sChunkOf(uint32_t pc) {' % n)
            w('\tint lo = 0, hi = %d;' % nch)
            w('\twhile (lo < hi) {')
            w('\t\tint mid = (lo + hi) >> 1;')
            w('\t\tif (pc < gsGen%sChunk[mid][0]) {' % n)
            w('\t\t\thi = mid;')
            w('\t\t} else if (pc >= gsGen%sChunk[mid][1]) {' % n)
            w('\t\t\tlo = mid + 1;')
            w('\t\t} else {')
            w('\t\t\treturn mid;')
            w('\t\t}')
            w('\t}')
            w('\treturn -1;')
            w('}')
            w('')
            w('static bool _gen%sChunkOk(struct GsNer* s, int c) {' % n)
            w('\tswitch (c) {')
            idx = 0
            for k, c in enumerate(self.chunks):
                conds = []
                for lo, hi in c:
                    base = 's->mem->wram' if lo >> 24 == 2 else 's->mem->iwram'
                    mask = 0x3FFFF if lo >> 24 == 2 else 0x7FFF
                    hw = [self.mem.u16(x) for x in range(lo, hi, 2)]
                    conds.append('gsSig16((const uint8_t*) %s + 0x%X, %d) == 0x%08Xu' % (
                        base, lo & mask, len(hw), sig16(hw)))
                    idx += 1
                w('\tcase %d:' % k)
                w('\t\treturn ' + ' &&\n\t\t    '.join(conds) + ';')
            w('\t}')
            w('\treturn false;')
            w('}')
        hooked = self.spec.get('hooks') is not None
        if hooked:
            groups = {}
            for a in self.hook_pcs():
                groups.setdefault(a >> 24 if not is_rom(a) else 8, []).append(a)
            w('')
            w('// The PCs arm.c enters it at (marked in its hook bitmap, which')
            w('// aliases every 64KB): the exact set.')
            for key, pcs in sorted(groups.items()):
                base = pcs[0]
                nbits = (pcs[-1] - base) // 2 + 1
                words = [0] * ((nbits + 31) // 32)
                for a in pcs:
                    i = (a - base) // 2
                    words[i >> 5] |= 1 << (i & 31)
                w('static const uint32_t gsGen%sHook%d[] = {' % (n, key))
                for k in range(0, len(words), 8):
                    w('\t' + ' '.join('0x%08Xu,' % x for x in words[k:k + 8]))
                w('};')
            w('')
            w('static inline bool _gen%sHooked(uint32_t pc) {' % n)
            w('\tuint32_t i;')
            for key, pcs in sorted(groups.items()):
                base = pcs[0]
                nbits = (pcs[-1] - base) // 2 + 1
                w('\ti = (pc - 0x%08Xu) >> 1;' % base)
                w('\tif (i < %du) {' % nbits)
                w('\t\treturn (gsGen%sHook%d[i >> 5] >> (i & 31)) & 1;' % (n, key))
                w('\t}')
            w('\treturn false;')
            w('}')
        self.emit_function(w, n, sp, ce, cs, nch, hooked)
        return '\n'.join(lines) + '\n'

    def emit_function(self, w, n, sp, ce, cs, nch, hooked):
        w('')
        w('__attribute__((noinline)) bool gsTryGen%s(struct ARMCore* cpu) {' % n)
        if hooked:
            w('\tuint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_THUMB;')
            w('\tif (!_gen%sHooked(pc)) {' % n)
            w('\t\treturn false;')
            w('\t}')
        if sp.get('gate') is not None:
            w('\tGS_NAT_GATE(%d);' % num(sp['gate']))
        w('\tstruct GBA* gba = (struct GBA*) cpu->master;')
        if not hooked:
            w('\tuint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_THUMB;')
        w('\tif (!_nerUsable(cpu, pc) || !_gen%sCodeOk(gba)) {' % n)
        w('\t\treturn false;')
        w('\t}')
        w('\tstruct GsNer s;')
        w('\t_nerStart(cpu, &s);')
        w('\tuint32_t* r = s.r;')
        w('\tconst int32_t nextEvent = cpu->nextEvent;')
        w('\tunsigned steps = 0;')
        w('\tuint32_t v;')
        if nch:
            nw = (nch + 63) // 64
            w('\tuint64_t ramDone[%d] = { 0 }, ramGood[%d] = { 0 };' % (nw, nw))
        w('dispatch: __attribute__((unused));')
        if nch:
            w('\tif ((pc >> BASE_OFFSET) - GBA_REGION_EWRAM <= 1) {')
            w('\t\tint c = _gen%sChunkOf(pc);' % n)
            w('\t\tif (c < 0) {')
            w('\t\t\tgoto out;')
            w('\t\t}')
            w('\t\tif (!((ramDone[c >> 6] >> (c & 63)) & 1)) {')
            w('\t\t\tramDone[c >> 6] |= 1ull << (c & 63);')
            w('\t\t\tif (_gen%sChunkOk(&s, c)) {' % n)
            w('\t\t\t\tramGood[c >> 6] |= 1ull << (c & 63);')
            w('\t\t\t}')
            w('\t\t}')
            w('\t\tif (!((ramGood[c >> 6] >> (c & 63)) & 1)) {')
            w('\t\t\tgoto out;')
            w('\t\t}')
            w('\t}')
        w('\tswitch (pc) {')
        w('\tdefault:')
        w('\t\tgoto out;')
        for a in sorted(self.cover):
            i = self.insns[a]
            self.cur = a
            w('\tGS_T(%s) %s // %s' % (h(a), self.body(i), i.asm))
        self.cur = None
        w('\t}')
        w('out:')
        w('\tif (!steps) {')
        w('\t\treturn false;')
        w('\t}')
        w('\t_nerCommit(cpu, &s, pc);')
        w('\t++%s;' % ce)
        w('\t%s += steps;' % cs)
        w('\treturn true;')
        w('}')

    def hook_pcs(self):
        """The covered instructions the interpreter enters the native at:
        every one, or (hook: "leaders") block starts only: branch / call
        targets, returns from calls and the first of each covered run (after
        an exit the interpreter goes on to the next of these)."""
        nohook = [(num(lo), num(hi)) for lo, hi in self.spec.get('nohook', [])]
        pcs = [a for a in self.cover if not any(lo <= a < hi for lo, hi in nohook)]
        if self.spec.get('hook') != 'leaders':
            return sorted(pcs)
        lead = set()
        for a, i in self.insns.items():
            lead.update(i.targets)
            lead.update(i.calls)
            if i.kind in ('bl2', 'bcond'):
                lead.add(a + 2)
        return sorted(a for a in pcs if a in lead or a - 2 not in self.cover)

    def hook_runs(self):
        pcs = [a + 2 for a in self.hook_pcs()]
        runs = []
        for p in pcs:
            if runs and runs[-1][1] + 2 == p:
                runs[-1][1] = p
            else:
                runs.append([p, p])
        return runs

    def emit_hooks(self):
        n = self.name
        runs = self.hook_runs()
        out = ['/* Generated by tools/gen_native.py: arm.c hooks for gsTryGen%s. */' % n,
               'extern bool gsTryGen%s(struct ARMCore* cpu);' % n,
               '#define GS_GEN_%s_MARKS() \\' % n.upper(), '\tdo { \\']
        for lo, hi in runs:
            out.append('\t\t_gsThumbHookMark(0x%08Xu, 0x%08Xu); \\' % (lo, hi))
        out.append('\t} while (0)')
        # The native's own exact bitmap rejects the PCs the arm.c one aliases.
        out.append('#define GS_GEN_%s_CALL() \\' % n.upper())
        out.append('\tif (GS_HT_CALL(GS_HT_PART, gsTryGen%s)) { \\' % n)
        out.append('\t\tcontinue; \\')
        out.append('\t}')
        return '\n'.join(out) + '\n'



COND_U = ['Z', '!Z', 'C', '!C', 'N', '!N', 'V', '!V', 'C && !Z', '!C || Z', 'N == V', 'N != V', '!Z && N == V',
          'Z || N != V']
LOAD_U = {'_nLoadAny32': '_uLd32', '_nLoad32': '_uLd32', '_gLoad16Any': '_uLd16', '_gLoad16sAny': '_uLd16s',
          '_nLoad8Any': '_uLd8', '_gLoad8sAny': '_uLd8s'}
RELOAD = 'P = s.p; BR = s.branch; LIT = s.p + s.ns + s.mem->waitstatesNonseq32[GBA_REGION_ROM0] + 2;'


class Gen2(Gen):
    """Compact natives (gs_gen_helpers.inc GU_* / _u*): cycles, flags and
    `taken` in locals, one cold exit per instruction, memory and stack
    operations through shared calls."""

    def x(self):
        return 'X_%s' % h(self.cur)

    def fail(self, cond):
        return 'if (__builtin_expect(%s, 0)) { goto %s; }' % (cond, self.x())

    def nxt(self, n):
        if self.cov(n):
            if n == self.next_emitted:
                return 'taken = 0; __attribute__((fallthrough));'
            return 'taken = 0; goto L_%s;' % h(n)
        return 'taken = 0; pc = %su; goto xdisp;' % h(n)

    def go(self, t):
        s = 'taken = 1; jump = %su; ' % h(t)
        if self.cov(t):
            return s + 'goto L_%s;' % h(t)
        return s + 'pc = %su; goto xdisp;' % h(t)

    def disp(self, expr):
        return 'pc = %s; taken = 1; jump = pc; goto dispatch;' % expr

    def load(self, rd, fn, addr, n):
        return 'rv = %s(&s, %s, %su, cyc); %s %s = (uint32_t) rv; cyc = GU_CYC(rv); %s' % (
            LOAD_U[fn], addr, h(self.cur), self.fail('GU_FAILED(rv)'), R(rd), self.nxt(n))

    def store(self, size, addr, val, n):
        fn = {4: '_uSt32', 2: '_uSt16', 1: '_uSt8'}[size]
        g = ''
        if self.guard_spans:
            g = self.fail(self.guard('ga', size)) + ' '
        return '{ uint32_t ga = %s; %snc = %s(&s, ga, %s, %su, cyc); %s cyc = nc; } %s' % (
            addr, g, fn, val, h(self.cur), self.fail('nc == GS_U_FAIL'), self.nxt(n))

    def call(self, expr, n):
        return 'nc = %s; %s cyc = nc; %s' % (expr, self.fail('nc == GS_U_FAIL'), self.nxt(n))

    def jump_call(self, target, fn):
        return '{ uint32_t tt = %s; nc = %s(&s, tt, cyc); %s cyc = nc; %s %s }' % (
            target, fn, self.fail('nc == GS_U_FAIL'), RELOAD, self.disp('tt & ~1u'))

    def body(self, i):
        f, a, n = i.f, i.a, i.a + 2
        k = i.kind
        if k == 'shimm':
            rd, rm, imm, sh = R(f['rd']), R(f['rm']), f['imm'], f['sh']
            if sh == 0:
                e = 'GU_NZ(%s, %s);' % (rd, rm) if not imm else 'GU_LSL(%s, %s, %d);' % (rd, rm, imm)
            elif sh == 1:
                e = 'GU_LSR32(%s, %s);' % (rd, rm) if not imm else 'GU_LSR(%s, %s, %d);' % (rd, rm, imm)
            else:
                e = 'GU_ASR32(%s, %s);' % (rd, rm) if not imm else 'GU_ASR(%s, %s, %d);' % (rd, rm, imm)
            return '%s %s' % (e, self.nxt(n))
        if k == 'addsub':
            b = str(f['rn']) if f['imm'] else R(f['rn'])
            return '%s(%s, %s, %s); %s' % ('GU_SUBS' if f['sub'] else 'GU_ADDS', R(f['rd']), R(f['rs']), b,
                                          self.nxt(n))
        if k == 'imm8':
            rd, imm, o = R(f['rd']), f['imm'], f['o']
            if o == 0:
                return '%s = %d; N = 0; Z = %d; cyc += P; %s' % (rd, imm, int(imm == 0), self.nxt(n))
            if o == 1:
                return 'GU_SUBS(t, %s, %d); %s' % (rd, imm, self.nxt(n))
            return '%s(%s, %s, %d); %s' % ('GU_ADDS' if o == 2 else 'GU_SUBS', rd, rd, imm, self.nxt(n))
        if k == 'alu':
            o, d, m = f['o'], R(f['rd']), R(f['rs'])
            simple = {0: '%s & %s', 1: '%s ^ %s', 12: '%s | %s', 14: '%s & ~%s'}
            if o in simple:
                return 'GU_NZ(%s, %s); %s' % (d, simple[o] % (d, m), self.nxt(n))
            if o in (2, 3, 4, 7):
                mac = {2: 'GU_LSLR', 3: 'GU_LSRR', 4: 'GU_ASRR', 7: 'GU_RORR'}[o]
                return '%s(%s, %s, %s); %s' % (mac, d, d, m, self.nxt(n))
            if o == 5:
                return 'GU_ADCS(%s, %s, %s); %s' % (d, d, m, self.nxt(n))
            if o == 6:
                return 'GU_SBCS(%s, %s, %s); %s' % (d, d, m, self.nxt(n))
            if o == 8:
                return 'GU_NZ(t, %s & %s); %s' % (d, m, self.nxt(n))
            if o == 9:
                return 'GU_SUBS(%s, 0, %s); %s' % (d, m, self.nxt(n))
            if o == 10:
                return 'GU_SUBS(t, %s, %s); %s' % (d, m, self.nxt(n))
            if o == 11:
                return 'GU_ADDS(t, %s, %s); %s' % (d, m, self.nxt(n))
            if o == 13:
                return ('rv = _uMul(&s, %s, %s, %su, cyc); cyc = GU_CYC(rv); %s = (uint32_t) rv; N = %s >> 31; '
                        'Z = !%s; %s' % (d, m, h(a), d, d, d, self.nxt(n)))
            return 'GU_NZ(%s, ~%s); %s' % (d, m, self.nxt(n))
        if k == 'hi':
            o, rd, rm = f['o'], f['rd'], f['rm']
            src = self.operand(i, rm)
            if o == 1:
                return 'GU_SUBS(t, %s, %s); %s' % (self.operand(i, rd), src, self.nxt(n))
            if rd == 15:
                return self.jump_call('0x%08Xu + %s' % (a + 4, src) if o == 0 else src, '_uJump')
            e = '%s + %s' % (R(rd), src) if o == 0 else src
            return '%s = %s; cyc += P; %s' % (R(rd), e, self.nxt(n))
        if k == 'bx':
            return self.jump_call(self.operand(i, f['rm']), '_uBx')
        if k == 'ldrpc':
            if i.lit is not None:
                cost = 'LIT' if i.lit >> 24 == 8 else (
                    's.p + s.ns + s.mem->waitstatesNonseq32[%d] + 2' % (i.lit >> 24))
                return '%s = 0x%08Xu; cyc += %s; %s' % (R(f['rd']), self.mem.u32(i.lit), cost, self.nxt(n))
            return self.load(f['rd'], '_nLoad32', '0x%08Xu' % f['addr'], n)
        if k == 'pushpop':
            mask = f['mask']
            cnt = bin(mask).count('1')
            if not f['l']:
                g = ''
                if self.guard_spans:
                    g = self.fail(self.guard('(r[13] - %d)' % (4 * cnt), 4 * cnt)) + ' '
                return g + self.call('_uPush(&s, %s, %su, cyc)' % (mask_c(mask), h(a)), n)
            if mask >> 15 & 1:
                return 'nc = _uPopPc(&s, %s, %su, cyc); %s cyc = nc; %s %s' % (
                    mask_c(mask & 0x7FFF), h(a), self.fail('nc == GS_U_FAIL'), RELOAD, self.disp('r[ARM_PC] & ~1u'))
            return self.call('_uPop(&s, %s, %su, cyc)' % (mask_c(mask), h(a)), n)
        if k == 'ldstm':
            rb, mask = f['rb'], f['mask']
            if f['l']:
                return self.call('_uLdm(&s, %d, %s, %su, cyc)' % (rb, mask_c(mask), h(a)), n)
            g = ''
            if self.guard_spans:
                g = self.fail(self.guard(R(rb), 4 * bin(mask).count('1'))) + ' '
            return g + self.call('_uStm(&s, %d, %s, %su, cyc)' % (rb, mask_c(mask), h(a)), n)
        if k == 'bcond':
            t = f['t']
            return 'cyc += P; if (%s) { cyc += BR; s.last = 0; %s } %s' % (COND_U[f['cond']], self.go(t), self.nxt(n))
        if k == 'b':
            return 'cyc += P + BR; s.last = 0; %s' % self.go(f['t'])
        if k == 'bl1':
            return 'r[ARM_LR] = 0x%08Xu; cyc += P; %s' % (f['lr'], self.nxt(n))
        if k == 'bl2':
            return ('{ uint32_t tt = r[ARM_LR] + 0x%Xu; r[ARM_LR] = 0x%08Xu; cyc += P + BR; s.last = 0; %s }' %
                    (f['lo'], a + 3, self.disp('tt')))
        if k == 'addr':
            e = plus('r[13]', f['imm']) if f['sp'] else '0x%08Xu' % (((a + 4) & ~3) + f['imm'])
            return '%s = %s; cyc += P; %s' % (R(f['rd']), e, self.nxt(n))
        if k == 'addsp':
            imm = f['imm']
            return 'r[13] %s= %d; cyc += P; %s' % ('-' if imm < 0 else '+', abs(imm), self.nxt(n))
        # Loads / stores: as v1, through load() / store().
        return Gen.body(self, i)

    def emit_function(self, w, n, sp, ce, cs, nch, hooked):
        w('')
        w('#define GU_T(ADDR) \\')
        w('\tcase ADDR: \\')
        w('\tL_##ADDR: __attribute__((unused)); \\')
        w('\t\tif (__builtin_expect(cyc >= ne, 0)) { \\')
        w('\t\t\tgoto X_##ADDR; \\')
        w('\t\t}')
        w('#define GU_X(ADDR) \\')
        w('\tX_##ADDR: \\')
        w('\t\treturn _uOut(cpu, &s, ADDR, cyc, GU_NZCVT, jump, start, &%s);' % ce)
        w('__attribute__((noinline)) bool gsTryGen%s(struct ARMCore* cpu) {' % n)
        w('\tuint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_THUMB;')
        if hooked:
            w('\tif (!_gen%sHooked(pc)) {' % n)
            w('\t\treturn false;')
            w('\t}')
        if sp.get('gate') is not None:
            w('\tGS_NAT_GATE(%d);' % num(sp['gate']))
        w('\tstruct GBA* gba = (struct GBA*) cpu->master;')
        w('\tif (!_nerUsable(cpu, pc) || !_gen%sCodeOk(gba)) {' % n)
        w('\t\treturn false;')
        w('\t}')
        w('\tstruct GsNer s;')
        w('\t_nerStart(cpu, &s);')
        w('\tuint32_t* r = s.r;')
        w('\tconst int32_t ne = cpu->nextEvent;')
        w('\tconst int32_t start = s.cycles;')
        w('\tint32_t cyc = s.cycles;')
        w('\tint32_t P = s.p, BR = s.branch, LIT = s.p + s.ns + s.mem->waitstatesNonseq32[GBA_REGION_ROM0] + 2;')
        w('\tuint32_t N = s.n, Z = s.z, C = s.c, V = s.v, t, jump = 0;')
        w('\tbool taken = false;')
        w('\tuint64_t rv;')
        w('\tint32_t nc;')
        w('\t(void) t;')
        w('\t(void) rv;')
        w('\t(void) nc;')
        w('\t(void) LIT;')
        if nch:
            nw = (nch + 63) // 64
            w('\tuint64_t ramDone[%d] = { 0 }, ramGood[%d] = { 0 };' % (nw, nw))
        w('dispatch: __attribute__((unused));')
        if nch:
            w('\tif ((pc >> BASE_OFFSET) - GBA_REGION_EWRAM <= 1) {')
            w('\t\tint c = _gen%sChunkOf(pc);' % n)
            w('\t\tif (c < 0) {')
            w('\t\t\tgoto xdisp;')
            w('\t\t}')
            w('\t\tif (!((ramDone[c >> 6] >> (c & 63)) & 1)) {')
            w('\t\t\tramDone[c >> 6] |= 1ull << (c & 63);')
            w('\t\t\tif (_gen%sChunkOk(&s, c)) {' % n)
            w('\t\t\t\tramGood[c >> 6] |= 1ull << (c & 63);')
            w('\t\t\t}')
            w('\t\t}')
            w('\t\tif (!((ramGood[c >> 6] >> (c & 63)) & 1)) {')
            w('\t\t\tgoto xdisp;')
            w('\t\t}')
            w('\t}')
        w('\tswitch (pc) {')
        w('\tdefault:')
        w('\t\tgoto xdisp;')
        order = sorted(self.cover)
        for k, a in enumerate(order):
            self.cur = a
            self.next_emitted = order[k + 1] if k + 1 < len(order) else None
            w('\tGU_T(%s) %s // %s' % (h(a), self.body(self.insns[a]), self.insns[a].asm))
        self.cur = None
        w('\t}')
        w('xdisp:')
        w('\treturn _uOut(cpu, &s, pc, cyc, GU_NZCVT, jump, start, &%s);' % ce)
        for a in order:
            w('\tGU_X(%s)' % h(a))
        w('}')
        w('#undef GU_T')
        w('#undef GU_X')



COND_H = ['GH_Z', '!GH_Z', 'GH_C', '!GH_C', 'GH_N', '!GH_N', 'GH_V', '!GH_V', '(GH_C && !GH_Z)', '(!GH_C || GH_Z)',
          'GH_GE', '!GH_GE', '(!GH_Z && GH_GE)', '(GH_Z || !GH_GE)']


class Gen3(Gen2):
    """Gen2 with the guest flags in the host's (gs_gen_helpers.inc GH_*)."""

    def body(self, i):
        f, a, n = i.f, i.a, i.a + 2
        k = i.kind
        if k == 'shimm':
            rd, rm, imm, sh = R(f['rd']), R(f['rm']), f['imm'], f['sh']
            if sh == 0 and not imm:
                return 'GH_NZ(%s, %s); %s' % (rd, rm, self.nxt(n))
            op = ['lsl', 'lsr', 'asr'][sh]
            return 'GH_SHI(%s, %s, "%s", %d); %s' % (rd, rm, op, imm or 32, self.nxt(n))
        if k == 'addsub':
            b = str(f['rn']) if f['imm'] else R(f['rn'])
            return '%s(%s, %s, %s); %s' % ('GH_SUBS' if f['sub'] else 'GH_ADDS', R(f['rd']), R(f['rs']), b,
                                          self.nxt(n))
        if k == 'imm8':
            rd, imm, o = R(f['rd']), f['imm'], f['o']
            if o == 0:
                z = ' | 0x40000000u' if imm == 0 else ''
                return '%s = %d; F = (F & 0x3FFFFFFFu)%s; cyc += P; %s' % (rd, imm, z, self.nxt(n))
            if o == 1:
                return 'GH_CMP(%s, %d); %s' % (rd, imm, self.nxt(n))
            return '%s(%s, %s, %d); %s' % ('GH_ADDS' if o == 2 else 'GH_SUBS', rd, rd, imm, self.nxt(n))
        if k == 'alu':
            o, d, m = f['o'], R(f['rd']), R(f['rs'])
            simple = {0: '%s & %s', 1: '%s ^ %s', 12: '%s | %s', 14: '%s & ~%s'}
            if o in simple:
                return 'GH_NZ(%s, %s); %s' % (d, simple[o] % (d, m), self.nxt(n))
            if o in (2, 3, 4, 7):
                op = {2: 'lsl', 3: 'lsr', 4: 'asr', 7: 'ror'}[o]
                return 'GH_SHR(%s, %s, "%s", %s); %s' % (d, d, op, m, self.nxt(n))
            if o == 5:
                return 'GH_ADCS(%s, %s, %s); %s' % (d, d, m, self.nxt(n))
            if o == 6:
                return 'GH_SBCS(%s, %s, %s); %s' % (d, d, m, self.nxt(n))
            if o == 8:
                return 'GH_TST(%s, %s); %s' % (d, m, self.nxt(n))
            if o == 9:
                return 'GH_NEGS(%s, %s); %s' % (d, m, self.nxt(n))
            if o == 10:
                return 'GH_CMP(%s, %s); %s' % (d, m, self.nxt(n))
            if o == 11:
                return 'GH_CMN(%s, %s); %s' % (d, m, self.nxt(n))
            if o == 13:
                return ('rv = _uMul(&s, %s, %s, %su, cyc); cyc = GU_CYC(rv); %s = (uint32_t) rv; '
                        'F = (F & 0x3FFFFFFFu) | (%s & 0x80000000u) | ((uint32_t) !%s << 30); %s' % (
                            d, m, h(a), d, d, d, self.nxt(n)))
            return 'GH_NZ(%s, ~%s); %s' % (d, m, self.nxt(n))
        if k == 'hi' and f['o'] == 1:
            return 'GH_CMP(%s, %s); %s' % (self.operand(i, f['rd']), self.operand(i, f['rm']), self.nxt(n))
        if k == 'bcond':
            t = f['t']
            return 'cyc += P; if (%s) { cyc += BR; s.last = 0; %s } %s' % (COND_H[f['cond']], self.go(t), self.nxt(n))
        return Gen2.body(self, i)

    def emit_function(self, w, n, sp, ce, cs, nch, hooked):
        lines = w.__self__
        k = len(lines)
        Gen2.emit_function(self, w, n, sp, ce, cs, nch, hooked)
        for j in range(k, len(lines)):
            lines[j] = lines[j].replace(
                'uint32_t N = s.n, Z = s.z, C = s.c, V = s.v, t, jump = 0;',
                'uint32_t F = ((uint32_t) s.n << 31) | ((uint32_t) s.z << 30) | ((uint32_t) s.c << 29) | '
                '((uint32_t) s.v << 28), t, jump = 0;').replace('GU_NZCVT', 'GH_NZCVT')


def labels_of(path, func):
    src = open(path, encoding='utf-8').read()
    start = src.index(func + '(struct ARMCore* cpu) {')
    end = src.index('\nout:', start)
    return sorted(int(x, 16) for x in re.findall(r'GS_T\((0x[0-9A-Fa-f]+)\)', src[start:end]))


def main():
    import argparse
    ap = argparse.ArgumentParser(description='Threaded Thumb natives for gs_particles.c from the ROM.')
    ap.add_argument('spec')
    ap.add_argument('--rom', help='your own GBA ROM (else the spec\'s "rom")')
    ap.add_argument('--state', help='an mGBA savestate with the overlays loaded (else the spec\'s "state")')
    a = ap.parse_args()
    path = a.spec
    base = os.path.dirname(os.path.abspath(path))
    spec = json.load(open(path))
    spec['_path'] = os.path.basename(path)
    for key in ('out', 'hooks'):
        if spec.get(key):
            spec[key] = os.path.join(base, spec[key])
    if spec.get('cover_from'):
        spec['cover_from']['file'] = os.path.join(base, spec['cover_from']['file'])
    rom_path = a.rom or spec.get('rom')
    if not rom_path:
        raise SystemExit('give your ROM with --rom (no game data ships with mGBA 3D)')
    rom = open(rom_path, 'rb').read()
    ew = iw = None
    state = a.state or spec.get('state')
    if state:
        ew, iw = load_state(state)
    g = {'v1': Gen, 'v2': Gen2}.get(spec.get('style'), Gen3)(spec, Mem(rom, ew, iw))
    if spec.get('cover_from'):
        cf = spec['cover_from']
        g.exact(labels_of(cf['file'], cf['func']))
    elif spec.get('cover_list'):
        g.from_list(spec['cover_list'])
        print('%d profile instructions no longer match the code' % g.stale)
    else:
        ranges = [(num(lo), num(hi)) for lo, hi in spec['cover']]
        entries = [num(x) for x in spec.get('entries', [lo for lo, hi in ranges])]
        g.walk(ranges, entries)
    g.finish()
    open(spec['out'], 'w', newline='\n').write(g.emit())
    if spec.get('hooks'):
        open(spec['hooks'], 'w', newline='\n').write(g.emit_hooks())
    bad = [i for a, i in sorted(g.insns.items()) if a not in g.cover]
    print('%s: %d instructions native, %d left to the interpreter, RAM code %s' % (
        g.name, len(g.cover), len(bad), ['0x%08X-0x%08X' % tuple(r) for r in g.ram_ranges]))
    for i in bad[:40]:
        print('  0x%08X %-28s %s' % (i.a, i.asm, i.why or 'bl half'))


if __name__ == '__main__':
    main()
