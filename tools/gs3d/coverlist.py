"""The cover_list of a gen_native.py spec: which instructions to cover, without
the game's code. Groups of address ranges [start, end), each with a signature
(FNV-1a, 32 bits) of its instructions, which tells whether the ROM or the
savestate still has that code.

Usage: python coverlist.py spec.json   (rewrites an [address, opcode] list)
"""
import json
import sys

GROUP = 64  # instructions; a region's last group takes the rest


def signature(ops):
    h = 0x811C9DC5
    for op in ops:
        for b in (op & 0xFF, op >> 8):
            h = ((h ^ b) * 0x01000193) & 0xFFFFFFFF
    return h


def pack(pairs):
    """[(address, opcode), ...] to the spec's groups."""
    regions = {}
    for a, op in sorted(pairs):
        regions.setdefault(a >> 24, []).append((a, op))
    out = []
    for _, r in sorted(regions.items()):
        n = max(len(r) // GROUP, 1)
        for i in range(n):
            g = r[i * GROUP:(i + 1) * GROUP if i + 1 < n else None]
            ranges = []
            for a, _ in g:
                if ranges and ranges[-1][1] == a:
                    ranges[-1][1] = a + 2
                else:
                    ranges.append([a, a + 2])
            out.append([['0x%08X-0x%08X' % tuple(x) for x in ranges], '0x%08X' % signature(op for _, op in g)])
    return out


def unpack(groups):
    """Each group's addresses and signature."""
    for ranges, sig in groups:
        addrs = []
        for r in ranges:
            lo, hi = (int(x, 16) for x in r.split('-'))
            addrs += range(lo, hi, 2)
        yield addrs, int(sig, 16)


if __name__ == '__main__':
    spec = json.load(open(sys.argv[1]))
    if isinstance(spec['cover_list'][0][0], str):
        spec['cover_list'] = pack([(int(a, 16), int(op, 16)) for a, op in spec['cover_list']])
        with open(sys.argv[1], 'w', newline='\n') as f:
            json.dump(spec, f, indent=1)
            f.write('\n')
