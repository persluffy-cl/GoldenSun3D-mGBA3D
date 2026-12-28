#!/usr/bin/env python3
"""gen_from_prof.py: a gen_native.py spec from a codeprof.log (gs_codeprof.c).

Takes the hottest interpreted Thumb instructions (address + opcode, so a
swapped overlay doesn't match) up to --pct percent of all interpreted Thumb
instructions, at least --min executions each, and writes a spec covering
exactly those (cover_list), entered at block starts (hook: leaders).

Usage: py -I gen_from_prof.py codeprof.log out_spec.json --name Battle
       [--pct 60] [--min 200] [--exclude 0x08013566-0x08013570 ...]
--exclude leaves address ranges [start, end) to the interpreter: an idle
loop mGBA skips (gba->idleLoop, e.g. La Edad Perdida's 0x08013566) must not
be run natively, or the cycles it burns differ from the interpreter's skip.
(then: python gen_native.py <spec> --rom <ROM> --state <.ss with the overlays loaded>)
"""
import argparse
import json
import os
import sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import coverlist


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('prof')
    ap.add_argument('spec')
    ap.add_argument('--name', required=True)
    ap.add_argument('--state')
    ap.add_argument('--pct', type=float, default=60.0)
    ap.add_argument('--min', type=int, default=200)
    ap.add_argument('--gate', type=int)
    ap.add_argument('--exclude', nargs='*', default=[])
    a = ap.parse_args()
    excl = [tuple(int(v, 16) for v in r.split('-')) for r in a.exclude]
    rows = []
    for line in open(a.prof):
        if line.startswith('#'):
            continue
        parts = line.split()
        if len(parts) < 3 or not parts[0].endswith('t'):
            continue
        pc = int(parts[0][:8], 16)
        if any(lo <= pc < hi for lo, hi in excl):
            continue
        rows.append((int(parts[2]), pc, int(parts[1], 16)))
    total = sum(c for c, pc, op in rows)
    rows.sort(reverse=True)
    pick = []
    acc = 0
    for c, pc, op in rows:
        if acc >= total * a.pct / 100 or c < a.min:
            break
        pick.append((pc, op))
        acc += c
    base = '../../../src/gba/gs_gen/'
    spec = {
        'name': a.name,
        'comment': 'From %s: the %d hottest interpreted Thumb instructions (%.1f%% of %d).' % (
            a.prof.replace('\\', '/').split('/')[-1], len(pick), 100.0 * acc / max(total, 1), total),
        'out': base + a.name.lower() + '.inc',
        'hooks': base + a.name.lower() + '_hooks.inc',
        'hook': 'leaders',
        'cover_list': coverlist.pack(pick),
    }
    if a.gate is not None:
        spec['gate'] = a.gate
    json.dump(spec, open(a.spec, 'w'), indent=1)
    print('%d instructions, %.1f%% of %d interpreted Thumb instructions' % (len(pick), 100.0 * acc / max(total, 1),
                                                                          total))


if __name__ == '__main__':
    main()
