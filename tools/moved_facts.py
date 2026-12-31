#!/usr/bin/env python3
"""moved_facts.py PAIRS --form NAME [--list FILE] [--log FILE] [--check LEARNED.tsv...] [--dry]: a shader's new form binds by a table with another hash than its old one, so src/gfx/slot_facts.tsv has no line for it. What the old line says is about the
descriptors, not about the form: this writes the line for the new table out of the old one, slot by slot.
PAIRS: a line 'old.st new.st name' for each stage (files of xnative_run --compile-stage). A slot is the same when user word, first byte, heap and kind are the same. Two tables that do not match one to one get no line but a line in the log.
--check compares with what a game learned under a new hash that is calculated here: where the two contradict each other, only what both say is written."""
import argparse, collections, os, struct, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import learned_facts as L
def table(path):   # a stage file: StageCacheHdr, reflection, text, slots (12 bytes each), DxilAbi -> hash of the table, its slots
    b = open(path, 'rb').read()
    if len(b) < 32 or b[:4] != b'XNS1': raise ValueError(f'{path}: not a stage file')
    n, abi = struct.unpack_from('<2I', b, 16); at = len(b) - abi - 12 * n
    if at < 32: raise ValueError(f'{path}: cut off')
    return '%016x' % struct.unpack_from('<Q', b, 24)[0], [struct.unpack_from('<HBBI', b, at + 12 * i) for i in range(n)]
def order(old, new):   # new slot -> old slot, or why not
    if len(old) != len(new): return None, f'{len(old)} slots and {len(new)}'
    if old == new: return list(range(len(old))), ''   # the same places in the same order, one place named twice (another length) included
    if collections.Counter(old) != collections.Counter(new): return None, 'other places'
    if len(set(old)) != len(old): return None, 'another order, and one place stands in it twice'
    at = {s: i for i, s in enumerate(old)}; return [at[s] for s in new], ''
def moved(f, key, to):   # the facts f of the old table for the new one
    back = {o: n for n, o in enumerate(to)}; m = [0] * 32
    for g in range(8):
        for n, o in enumerate(to):
            if f['mask'][4 * g + o // 64] >> o % 64 & 1: m[4 * g + n // 64] |= 1 << n % 64
    def e(d):
        r = {}
        for k, v in d.items():
            s, rest = k.split(':', 1); i = int(s, 16)
            if i in back: r['%x:%s' % (back[i], rest)] = v
            elif i >= 0xff00: r[k] = v   # without a slot in the table: named by its user word and byte, the same in both forms
        return dict(sorted(r.items(), key=lambda q: int(q[0].split(':')[0], 16)))
    return dict(f, key=key, mask=m, tb=e(f['tb']), size=e(f['size']))
def against(a, b):   # facts that exclude each other. One that only one of the two has is no contradiction: a fact is gone from a line once a bind did not fit it
    bad = []; kinds = {8: 'float', 12: 'uint', 16: 'sint', 24: 'unorm', 28: 'snorm'}
    for x, y in ((8, 12), (8, 16), (12, 16), (12, 8), (16, 8), (16, 12), (24, 28), (28, 24)):
        for w in range(4):
            both = a['mask'][x + w] & b['mask'][y + w]
            if both: bad.append(f'{kinds[x]} and {kinds[y]}, word {w}: {both:x}')
    return bad + [f'format {k}: {v} and {b["tb"][k]}' for k, v in a['tb'].items() if b['tb'].get(k, v) != v]
def main(argv):
    a = argparse.ArgumentParser(); a.add_argument('pairs'); a.add_argument('--form', required=True); a.add_argument('--log'); a.add_argument('--check', nargs='*', default=[]); a.add_argument('--dry', action='store_true')
    a.add_argument('--list', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'src', 'gfx', 'slot_facts.tsv')); o = a.parse_args(argv)
    old = open(o.list).read(); T = {}
    if old and not old.endswith('\n'): sys.exit(f'{o.list}: its last line has no end')
    for l in old.splitlines():
        f = None if l.startswith('#') else L.parse(l)
        if f: T.setdefault((f['key'], f['n']), f)   # the first line counts
    any_ = {(c[1], c[2]) for c in (l.split('\t') for l in old.splitlines()) if len(c) > 28}
    new, log, n = {}, [], collections.Counter()
    for l in open(o.pairs):
        if not l.strip(): continue
        x, y, name = l.split(); (ho, so), (hn, sn) = table(x), table(y); n['stages'] += 1
        if ho == hn or not sn: n['the same table'] += 1; continue
        if (hn, str(len(sn))) in any_: n['have a line'] += 1; continue
        f = T.get((ho, len(so)))
        if not f: n['no line for the old one either'] += 1; log.append(f'{name}\t{ho}\t{hn}\tno line for the old table'); continue
        to, why = order(so, sn)
        if not to: n['do not match'] += 1; log.append(f'{name}\t{ho}\t{hn}\t{why}'); continue
        n['other order'] += to != sorted(to); g = moved(f, hn, to); k = hn, len(sn)
        if k in new and L.text(new[k]) != L.text(g): log.append(f'{name}\t{ho}\t{hn}\ttwo old lines for one new table: what both say'); g = L.both(new[k], g)
        new[k] = g
    seen, bad = set(), set()
    for path in o.check:
        for l in open(path):
            f = L.parse(l) if not l.startswith('#') else None; k = f and (f['key'], f['n'])
            if k in new:
                seen.add(k); w = against(new[k], f)
                if w: bad.add(k); print('DIFFERS', f['key'], '; '.join(w)); log.append(f'-\t-\t{f["key"]}\tlearned otherwise: {"; ".join(w)}'); new[k] = L.both(new[k], f)
    lines = [L.text(f) for k, f in sorted(new.items()) if L.says(f)]; lines = [l for l in lines if len(l) <= 4000]
    print(', '.join(f'{k}: {v}' for k, v in n.items()) + f'; new lines {len(lines)}')
    if o.check: print(f'learned as well: {len(seen)}, against it: {len(bad)} (of these only what both say)')
    if o.log: open(o.log, 'w').write('shader\told table\tnew table\twhy\n' + '\n'.join(log) + '\n')
    if lines and not o.dry:
        with open(o.list + '.tmp', 'w') as h: h.write(old + f'# {o.form}: another hash of the table, the same descriptors; from the lines of the old hash, slot by slot (tools/moved_facts.py, {time.strftime("%d %b %Y")})\n' + ''.join(lines))
        os.replace(o.list + '.tmp', o.list)
    return 0
if __name__ == '__main__': sys.exit(main(sys.argv[1:]))
