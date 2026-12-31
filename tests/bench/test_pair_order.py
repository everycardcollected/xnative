"""Run with python3. All frames and drives here are made up."""
from contextlib import redirect_stdout
import io
from pathlib import Path
import random
import re
import subprocess
import statistics as st
import sys
import tempfile
from unittest.mock import patch

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT/'tools/bench'))
import pair
import pair_read as read


def generator(tmp):
    def poses(w):
        return [(0, 1,2,3,0), (30, 2,3,4,5)], None
    (tmp/'runs/winmac-gap').mkdir(parents=True)
    def scene(seed):
        pair.script('test', 'A=1,B=9', 'A=0,B=7', drives=4, seed=seed)
        return (tmp/'runs/winmac-gap/pair-test.txt').read_text()
    with patch.object(pair, 'ROOT', tmp), patch.object(pair, 'yard', return_value=([('hill', 'h', 1, 2)], [], poses)):
        script = scene(735)
        assert script == scene(735) and script != scene(736)
    assert '# seed 735\n' in script
    lines = script.splitlines()
    for i, line in enumerate(lines):
        if m := re.match(r'label hill\.\d+\.([ABC])\d+', line):
            assert lines[i-2:i] == (['set A 1','set B 9'] if m[1]=='B' else ['set A 0','set B 7'])
    rows = [re.findall(rf'label hill\.{d}\.([ABC])\d+', script) for d in range(4)]
    for row in rows:
        assert len(row) == 12 and all(row.count(a) == 4 for a in 'ABC')
    for i in (0,2):
        assert all(a != b for a,b in zip(*rows[i:i+2]))
    return rows


def example(rows):
    frames, labels = [33.0], []
    for d, row in enumerate(rows):
        labels.append((len(frames)-1, f'hill.{d}.roll'))
        for k, arm in enumerate(row):
            labels.append((len(frames)-1, f'hill.{d}.{arm}{k}'))
            frames.extend([33.0 - .5*(arm=='B')] * pair.BLOCK)
        labels.append((len(frames), f'hill.{d}.end'))
    labels.append((len(frames), 'done'))
    return frames, labels


def reader(rows):
    frames, labels = example(rows)
    groups = read.groups(frames, labels)['hill']
    assert len(groups) == 8 and read.estimate(groups)[-1] == 'SAVES'
    assert all(abs(a+.5)<1e-6 and abs(c)<1e-6 for a,c in groups)
    assert read.estimate([(-.5, .5)]*8)[-1] == 'NOT PROVEN'
    assert read.estimate([(-.5, -.6)]*8)[-1] == 'NOT PROVEN'
    assert read.estimate(groups[:2])[-1] == 'NOT PROVEN'
    with redirect_stdout(io.StringIO()) as out:
        assert read.report(frames, labels, '') == 0
        assert read.report(frames, labels[:-1], '') == 1
    assert 'same-off' in out.getvalue() and 'NOT PROVEN' in out.getvalue()
    old = read.spots(*example(['AB'*4, 'BA'*4]))['hill']
    assert len(old) > 20 and all(abs(b-a+.5)<1e-6 for _,a,b,_ in old)


def cli(tmp, rows, expected):
    frames, labels = example(rows)
    (tmp/'frames.tsv').write_text('d\twall_ms\n' + ''.join(f'50\t{x}\n' for x in frames))
    (tmp/'log.txt').write_text(''.join(f'[CONTROL] f3d={f} line=1 label {x}\n' for f,x in labels))
    run = subprocess.run([sys.executable, '-B', read.__file__, str(tmp)], capture_output=True, text=True, timeout=4)
    assert run.returncode == 0 and expected in run.stdout, (run.stdout, run.stderr)


# The old reader resamples blocks with replacement, then keeps the slowest
# fifth. Sorting by speed first lets all games share the same random ranks.
# Each simulated block has one mean, so the top 19 of 96 draws count.
def slow_draws():
    rng = random.Random(1)
    return [sorted(rng.choices(range(96), k=96))[:19] for _ in range(1000)]


DRAWS = slow_draws()


def game(rng, schedule, saving):
    """Eight places with two drives of twelve turns each, the same time
    budget for both designs. Each number is the mean of a matched turn.
    Include gradual drift, a drive offset, traffic lasting several turns
    and a random two-turn cycle whose phase reverses on the return trip.
    """
    old, new = [], []
    cycle = rng.gauss(0, .12)
    for place in range(8):
        rows = pair.order(schedule, 12)
        traffic = 0
        times = []
        for d in range(2):
            offset = rng.gauss(0, .22)
            drive = []
            for k in range(12):
                traffic = .65*traffic + rng.gauss(0, .26)
                drift = .006*(place*24 + 12*d + k)
                drive.append(29 + place*.6 + .15*k + drift + offset + traffic +
                             cycle*(-1)**(d+k) + rng.gauss(0, .17))
            times.append(drive)
        for start in range(0, 12, 3):
            pairs = []
            for k in range(start, start+3):
                x,y = times[0][k], times[1][k]
                off,on = (y,x) if k%2 else (x,y)
                old.append(((place,k), off, on-saving, 'drive'))
                a,b = rows[0][k], rows[1][k]
                pairs.append((a,x-saving*(a=='B'), b,y-saving*(b=='B')))
            new.append(read.triple(pairs))
    # With one mean per block the old all-spots bootstrap standard error
    # has a closed form. Use its limit instead of drawing 1000 samples.
    delta = [b-a for _,a,b,_ in old]
    legacy = read.say(st.fmean(delta), st.pstdev(delta)/len(delta)**.5)
    ranked = [b-a for _,a,b,_ in sorted(old, key=lambda s: -(s[1]+s[2]))]
    samples = [sum(map(ranked.__getitem__, draw))/19 for draw in DRAWS]
    slow = read.say(st.fmean(ranked[:19]), st.pstdev(samples))
    return legacy == 'SAVES', slow == 'SAVES', read.estimate(new)[-1] == 'SAVES'


def simulate(n=500):
    for effect in (0, .5):
        rng, schedule = random.Random(83925), random.Random(9453)
        old, slow, new = map(sum, zip(*(game(rng, schedule, effect) for _ in range(n))))
        print(f'{effect:g} ms saved, {n} games. Faster by old all-spots rule {old} ({old/n:.1%}), old slowest fifth {slow} ({slow/n:.1%}), new {new} ({new/n:.1%})')
        if effect == 0:
            assert new/n <= .05
        else:
            assert new/n > .60


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        rows = generator(tmp)
        reader(rows)
        cli(tmp, rows, 'same-off')
        cli(tmp, ['AB'*3, 'BA'*3], 'own null test')
    simulate()
