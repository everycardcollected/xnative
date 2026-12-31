#!/usr/bin/env python3
"""learned_facts.py LEARNED.tsv... --flight NAME [--seen N] [--need KEY|HASH=KEY,...] [--list FILE] [--dry]: takes what a game with XNATIVE_LEARN_FACTS=1 learned into src/gfx/slot_facts.tsv, as a new sorted list at the end.
Only shaders the file has no line for; what is there stays byte for byte. A shader in several learned files keeps only what held in all of them. --seen: only lines seen in so many sampled binds (2).
--need: keys that must be there afterwards, else exit 1 (the rest is written all the same). Run twice it adds nothing. A fact is a hint: the game checks it at every bind."""
import argparse, os, re, sys, time
HEX = re.compile(r'[0-9a-f]{16}$')
ENTRY = re.compile(r'([0-9a-f]+:\d+:\d+)=(\d+)$')
def parse(line):   # one line of facts: 38 columns; None if it is anything else
    c = line.rstrip('\n').split('\t')
    if len(c) != 38 or c[0] != '0' or not HEX.match(c[1]) or int(c[1], 16) == 0 or not c[2].isdigit() or int(c[2]) > 256 or not c[3].isdigit() or c[3] == '0': return None
    if not all(HEX.match(x) for x in c[4:28] + c[30:38]): return None
    d = []
    for x in c[28:30]:
        e = [ENTRY.match(y) for y in x.split(',')] if x != '-' else []
        if not all(e) or len({m[1] for m in e}) != len(e): return None
        d.append({m[1]: int(m[2]) for m in e})
    return dict(key=c[1], n=int(c[2]), seen=int(c[3]), mask=[int(x, 16) for x in c[4:28] + c[30:38]], tb=d[0], size=d[1])
def both(a, b):   # what held in a and in b
    return dict(a, seen=a['seen'] + b['seen'], mask=[x & y for x, y in zip(a['mask'], b['mask'])], tb={k: v for k, v in a['tb'].items() if b['tb'].get(k) == v}, size={k: min(v, b['size'][k]) for k, v in a['size'].items() if k in b['size']})
def text(f):
    e = lambda d: ','.join(f'{k}={v}' for k, v in d.items()) or '-'
    m = ['%016x' % x for x in f['mask']]
    return '\t'.join(['0', f['key'], str(f['n']), '1'] + m[:24] + [e(f['tb']), e(f['size'])] + m[24:]) + '\n'
def says(f):   # does it fix anything? kinds of textures and of numbers, formats, sizes
    return bool(any(f['mask'][8:20]) or any(f['mask'][24:32]) or f['tb'] or f['size'])
def main(argv):
    a = argparse.ArgumentParser(); a.add_argument('learned', nargs='+'); a.add_argument('--flight', required=True); a.add_argument('--seen', type=int, default=2); a.add_argument('--need', default='')
    a.add_argument('--list', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'src', 'gfx', 'slot_facts.tsv')); a.add_argument('--dry', action='store_true'); o = a.parse_args(argv)
    if '\n' in o.flight or '\t' in o.flight: sys.exit('--flight: a plain name')
    old = open(o.list).read()
    if old and not old.endswith('\n'): sys.exit(f'{o.list}: its last line has no end')
    have = {(c[1], int(c[2])) for c in (l.split('\t') for l in old.splitlines()) if len(c) > 28 and c[0] == '0'}
    got, bad = {}, 0
    for path in o.learned:
        for l in open(path):
            if l.startswith('#') or not l.strip(): continue
            f = parse(l)
            if not f: bad += 1; continue
            k = f['key'], f['n']; got[k] = both(got[k], f) if k in got else f
    new = [f for k, f in sorted(got.items()) if k not in have]
    few = [f for f in new if f['seen'] < o.seen]; empty = [f for f in new if f['seen'] >= o.seen and not says(f)]
    take = [f for f in new if f['seen'] >= o.seen and says(f)]; lines = [text(f) for f in take]
    long = [f['key'] for f, l in zip(take, lines) if len(l) > 4000]; lines = [l for l in lines if len(l) <= 4000]   # classProof reads 4,096 bytes a line
    print(f'learned {len(got)} shaders, {len(got) - len(new)} have a line already, {len(few)} seen fewer than {o.seen} times, {len(empty)} fix nothing, {len(long)} too long, {bad} lines not understood; new: {len(lines)}')
    if lines and not o.dry:
        tmp = o.list + '.tmp'
        with open(tmp, 'w') as h: h.write(old + f'# learned in a game without a pack, {time.strftime("%d %b %Y")}, flight {o.flight}\n' + ''.join(lines))
        os.replace(tmp, o.list)
    now = {k for k, _ in have} | {l.split('\t')[1] for l in lines}; miss = []
    for q in filter(None, o.need.split(',')):
        name, _, key = q.rpartition('=')
        if key not in now: miss.append(name or key); print(f'STILL MISSING {name} {key}: ' + ('seen too few times' if any(f['key'] == key for f in few) else 'fixes nothing' if any(f['key'] == key for f in empty) else 'not in the learned files'))
    return 1 if miss or bad else 0
if __name__ == '__main__': sys.exit(main(sys.argv[1:]))
