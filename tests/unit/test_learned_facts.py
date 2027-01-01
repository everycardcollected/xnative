"""tools/learned_facts.py and tools/moved_facts.py on made-up lists: what is added, in what order, what stays, and what must be refused"""
import contextlib, io, os, sys, tempfile
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools'))
import learned_facts as L
Z = '0' * 16
def line(key, n=4, seen=5, fl=1, tb='-', size='-', first='0'): return '\t'.join([first, key, str(n), str(seen)] + [Z] * 4 + ['%016x' % 15] + [Z] * 3 + ['%016x' % fl] + [Z] * 15 + [tb, size] + [Z] * 8) + '\n'
K = lambda i: '%016x' % i
def run(old, files, *more):
    with tempfile.TemporaryDirectory(dir=os.path.dirname(os.path.abspath(__file__))) as d:
        open(d + '/list', 'w').write(old); names = []
        for i, f in enumerate(files): names.append(f'{d}/l{i}'); open(names[-1], 'w').write('# head\n' + f)
        with contextlib.redirect_stdout(io.StringIO()) as say: rc = L.main(names + ['--flight', 'test', '--list', d + '/list', *more])
        return rc, open(d + '/list').read(), say.getvalue(), sorted(os.listdir(d))
n = 0
def check(ok, what):
    global n; n += 1
    if not ok: sys.exit('test_learned_facts: FAILED: ' + what)
old = '# first\n' + line(K(9)) + line(K(5))
rc, t, say, ls = run(old, [line(K(7)) + line(K(3), tb='1:65535:0=22') + line(K(5), fl=2)])
new = t[len(old):].splitlines(True)
check(rc == 0 and t.startswith(old), 'what was there stays byte for byte'); check(new[0].startswith('# learned') and 'flight test' in new[0], 'a comment line first')
check(new[1:] == [line(K(3), seen=1, tb='1:65535:0=22'), line(K(7), seen=1)], 'only the new ones, sorted, seen written as 1'); check('list.tmp' not in ls, 'nothing left beside it')
check(run(t, [line(K(7)) + line(K(3))])[1] == t, 'a second run adds nothing'); check(run(old, [line(K(7))], '--dry')[1] == old, '--dry writes nothing')
check(run(old, [line(K(7), seen=1)])[1] == old and K(7) in run(old, [line(K(7), seen=1)], '--seen', '1')[1], 'seen once')
check(K(7) in run(old, [line(K(7), seen=1)] * 2)[1], 'seen once in each of two games'); check(run(old, [line(K(7), fl=0)])[1] == old, 'a line that fixes nothing')
check(K(5) + '\t9\t' in run(old, [line(K(5), n=9)])[1], 'the same key with another number of places is another shader')
a = line(K(7), fl=7, tb='1:65535:0=22,2:65535:0=9', size='0:65535:0=64,3:65535:0=80'); b = line(K(7), fl=5, tb='1:65535:0=22,2:65535:0=8', size='0:65535:0=32')
check(line(K(7), seen=1, fl=5, tb='1:65535:0=22', size='0:65535:0=32') in run(old, [a, b])[1], 'two games: only what held in both, the smaller size')
for w, l in (('a merge marker', '<<<<<<< x\n'), ('a column short', line(K(7))[:-18] + '\n'), ('no key', line(Z)), ('another pipe', line(K(7), first='1')), ('a broken format', line(K(7), tb='1:65535=22')), ('the same place twice', line(K(7), tb='1:1:0=2,1:1:0=3')), ('seen 0', line(K(7), seen=0))):
    r = run(old, [l]); check(r[0] == 1 and r[1] == old, w + ' is refused')
check(run(old, [line(K(7), size=','.join(f'{i:x}:65535:0=100000' for i in range(250)))])[1] == old, 'a line longer than the reader takes')
r = run(old, [line(K(7))], '--need', f'abc={K(7)},{K(5)},def={K(8)}'); check(r[0] == 1 and 'STILL MISSING def' in r[2] and 'abc' not in r[2] and K(7) in r[1], '--need names what is missing and writes the rest')
check(run(old, [line(K(7))], '--need', 'abc=' + K(7))[0] == 0, '--need, all there')
# moved_facts.py: from the table of the old form to the one of the new form
import struct
import moved_facts as V
def stage(p, key, slots): open(p, 'wb').write(struct.pack('<4s5IQ', b'XNS1', 8, 0, 4, len(slots), 8, key) + b'text' + b''.join(struct.pack('<HBBII', *s, 0) for s in slots) + b'8 bytes!')
def move(old, pairs, *more, learned=None):
    with tempfile.TemporaryDirectory(dir=os.path.dirname(os.path.abspath(__file__))) as d:
        open(d + '/list', 'w').write(old)
        with open(d + '/pairs', 'w') as h:
            for i, (ko, so, kn, sn) in enumerate(pairs): stage(f'{d}/{i}.o', ko, so); stage(f'{d}/{i}.n', kn, sn); h.write(f'{d}/{i}.o {d}/{i}.n s{i}\n')
        if learned: open(d + '/l', 'w').write(learned); more += ('--check', d + '/l')
        with contextlib.redirect_stdout(io.StringIO()): V.main([d + '/pairs', '--form', 'test', '--list', d + '/list', '--log', d + '/log', *more])
        return open(d + '/list').read()[len(old):].splitlines(True)[1:], open(d + '/log').read()
A, B, C, D = (4, 0, 2, 0), (4, 0, 2, 32), (6, 0, 4, 0), (6, 0, 1, 0)
old = line(K(5), fl=0b0011, tb='1:65535:0=22,2:65535:0=9', size='3:65535:0=64')
check(move(old, [(5, [A, B, C, D], 6, [A, B, C, D])])[0] == [line(K(6), seen=1, fl=0b0011, tb='1:65535:0=22,2:65535:0=9', size='3:65535:0=64')], 'the same slots: the same line under the new hash')
check(move(old, [(5, [A, B, C, D], 6, [D, C, B, A])])[0] == [line(K(6), seen=1, fl=0b1100, tb='1:65535:0=9,2:65535:0=22', size='0:65535:0=64')], 'another order: every fact goes with its slot')
o2 = line(K(5), size='fffe:6:32=16,3:65535:0=64'); check(move(o2, [(5, [A, B, C, D], 6, [D, C, B, A])])[0] == [line(K(6), seen=1, fl=8, size='0:65535:0=64,fffe:6:32=16')], 'a buffer without a slot keeps its name')
for w, sn in (('a slot more', [A, B, C, D, (8, 0, 2, 0)]), ('another place', [A, B, C, (6, 0, 1, 16)]), ('another kind', [A, B, C, (6, 0, 4, 0)])): r = move(old, [(5, [A, B, C, D], 6, sn)]); check(not r[0] and K(6) in r[1], w + ': no line but the log')
r = move(old, [(5, [A, A, C, D], 6, [C, A, A, D])]); check(not r[0] and 'twice' in r[1], 'one place twice in another order'); check(len(move(old, [(5, [A, A, C, D], 6, [A, A, C, D])])[0]) == 1, 'one place twice in the same order')
check(not move(old, [(7, [A, B, C, D], 6, [A, B, C, D])])[0], 'no old line'); check(not move(old + line(K(6)), [(5, [A, B, C, D], 6, [A, B, C, D])])[0], 'a line is there already')
two = old + line(K(8), fl=0b0001); check(move(two, [(5, [A, B, C, D], 6, [A, B, C, D]), (8, [A, B, C, D], 6, [A, B, C, D])])[0] == [line(K(6), seen=1, fl=0b0001)], 'two old lines for one new table: what both say')
check(len(move(old, [(5, [A, B, C, D], 6, [A, B, C, D])], learned=line(K(6), fl=0b0001))[0]) == 1, 'learned less is no contradiction'); check(move(old, [(5, [A, B, C, D], 6, [A, B, C, D])], learned=line(K(6), fl=0b0011, tb='1:65535:0=23'))[0] == [line(K(6), seen=1, fl=0b0011)], 'learned otherwise: only what both say')
f = L.parse(line(K(6), fl=3)); u = dict(f, mask=[*f['mask'][:8], 1, 0, 0, 0, 2, *f['mask'][13:]]); check(V.against(f, u) == ['float and uint, word 0: 2'] and not V.against(f, f), 'float in one, whole numbers in the other')
big = [(i, 0, 2, 0) for i in range(130)]; r = move(line(K(5), n=130, fl=1), [(5, big, 6, big[::-1])])[0]; check(r and L.parse(r[0])['mask'][8:12] == [0, 0, 2, 0], 'slot 129, over the words')
print(f'test_learned_facts: {n} checks, 0 failures')
