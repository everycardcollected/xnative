"""pair.py NAME ON OFF [PLACES] [DRIVES] [--seed N]
pair.py NAME --test LABEL ON OFF [--test ...] [--places PLACES] [--drives N] [--seed N] [--warm [look]] [--output FILE]

ON and OFF are lists like SWITCH=1,OTHER=0. PLACES is all or a list like
1358,night. The original call uses three labels, two of which send OFF.
With --test, the last bit of every turn label is a check that sends nothing.
Use --warm to drive each road at both levels before timing. Changing
SHADER_ALT enables this automatically. --warm look shows only the first view.
"""
import argparse
import math
from pathlib import Path
import random
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
BLOCK = 90
START = 60


def yard():
    # Keep the original yard definitions and poses. Order tests need no yard.
    src = (ROOT/'runs/research/playable/yard.py').read_text()
    scope = dict(R=str(ROOT)+'/', math=math, sys=sys)
    exec(src[:src.index('def place(')], scope)
    return scope['P'], scope['SAFE'], scope['ns']['poses']


def order(rng, count):
    """Each row is a drive. Each column compares two labels at the same spot.

    Shuffle the three columns and choose which way round to visit them.
    Within a triple, each label runs once early and once on the return.
    That cancels any constant difference between drives.
    """
    if count < 3 or count % 3:
        raise ValueError('need whole groups of three turns')
    first, second = [], []
    for _ in range(count // 3):
        row = rng.sample('ABC', 3)
        shift = rng.choice((1, 2))
        first.extend(row)
        second.extend(row[shift:] + row[:shift])
    return first, second


def live():
    # The table used by "set". Importing xn_ask would also load the launcher tools.
    file = ROOT/'src/app/xnative_control.inc'
    if not file.is_file():
        return None
    table = file.read_text().split('g_ctl_switches[] = {', 1)[1].split('};', 1)[0]
    return {name: (int(lo), int(hi) if hi.isdigit() else None)
            for name, lo, hi in re.findall(r'\{"(\w+)",\s*[^,]+,\s*(\d+),\s*(\w+)\}', table)}


def switches(tests):
    if not 1 <= len(tests) <= 6:
        raise ValueError('need one to six tests')
    known = live()
    used, arms = set(), {}
    for label, on, off in tests:
        if not re.fullmatch(r'[A-Za-z0-9_.-]{1,30}', label) or label in arms or label.lower() == 'check':
            raise ValueError(f'bad, repeated or reserved label {label!r}')
        levels = []
        for text in (off, on):
            values = {}
            for item in text.split(','):
                m = re.fullmatch(r'([A-Z0-9_]{1,63})=([0-9]{1,10})', item)
                if not m:
                    raise ValueError(f'expected NAME=number, got {item!r}')
                key, value = m[1], int(m[2])
                if key in used or key in values:
                    raise ValueError(f'{key} may only be used once')
                if known is not None:
                    if key not in known:
                        raise ValueError(f'{key} is not in the live switch table')
                    lo, hi = known[key]
                    if value < lo or (hi is not None and value > hi):
                        raise ValueError(f'{item} outside live range {lo} to {hi}')
                values[key] = value
            levels.append(values)
        if levels[0].keys() != levels[1].keys():
            raise ValueError(f'{label} must set the same names on and off')
        used.update(levels[0])
        arms[label] = levels
    if 'SHADER_ALT' in used and 'SHADER_ALT_TURNS' in used:
        raise ValueError('SHADER_ALT_TURNS can override SHADER_ALT')
    return arms


def size(n):
    return 4 if n == 1 else 8 if n <= 3 else 16


def timing(duration, width):
    count = width * max(1, round(duration*30/(width*64)))
    return count, round(duration*30/count)


def multi_order(rng, n, count):
    """Each column is a different parity of the row bits times a shared sign.

    Distinct parities are balanced against one another. Flipping the sign
    reverses every column but leaves every product of two columns alone.
    Random signs and column order vary which products agree between blocks.
    """
    width = size(n)
    if count < width or count % width:
        raise ValueError('need whole blocks of combinations')
    first = []
    for _ in range(count // width):
        columns = rng.sample(range(width//2), n+1)
        flips = rng.randrange(1 << (n+1))
        for row in rng.sample(range(width), width):
            first.append(''.join(str(((row & (width//2 | c)).bit_count() + (flips >> j)) % 2)
                                 for j, c in enumerate(columns)))
    return first, [opposite(bits) for bits in first]


def opposite(bits):
    return bits.translate(str.maketrans('01', '10'))


def fast_points(points):
    """Use the exact rounded poses of the timed drive. xnScenePlace drops
    streaming velocity at 150 m/s. Stay just below that even after rounding
    times, and give each pose at least one nominal 30 fps frame."""
    previous = None
    ms = 0
    out = []
    for line in points:
        pose = line.split(' ',3)[3]
        xyz = tuple(map(float,pose.split()[:3]))
        if previous is not None:
            ms += max(34, math.ceil(1000*math.dist(previous,xyz)/149))
        out.append(f'scene point {ms/1000:.3f} {pose}')
        previous = xyz
    return out, ms/1000


def warmup(out,routes,off,on,look):
    levels = [off] if off == on else [off,on]
    seconds = limit = 0
    out.append('scene weather sunny')
    for n,setups,_,_,_ in routes:
        clock,go = setups[0][:2]
        out += [f'# warm {n}', *off, clock, go, 'scene settle 90']
        if look:
            out.append('ready 120')
            if on != off:
                out += [*on,'ready 120']
        else:
            # "play" blocks until the last point and retains the path.
            # A second "go" would erase it. Loading each point costs a tick.
            points,duration = fast_points(setups[0][5:-1])
            out += ['scene clear',*points]
            for level in levels:
                out += [*level,clock,'scene play','ready 120']
            travel = (len(points)+4+len(levels))/30 + duration*len(levels)
            seconds += travel
            limit += travel
        seconds += (60 + 30*len(levels))/30
        limit += (90 + 120*len(levels))/30
    out.extend(off)
    print(f'Warm-up adds about {seconds:g} seconds at 30 fps, {limit:g} if every wait reaches its limit.')
    return seconds


def multi_script(name, tests, places='all', drives=0, seed=None, output=None, warm=False):
    arms = switches(tests)
    if not re.fullmatch(r'[A-Za-z0-9_.-]+', name):
        raise ValueError('bad scene name')
    if seed is None:
        seed = random.SystemRandom().getrandbits(64)
    rng = random.Random(seed)
    width = size(len(arms))
    out = [f'# pair-{name}', f'# seed {seed}', f'# pair-multi 1 {width} ' + ' '.join(arms),
           '# bits in label order, then check (no command). 1 is on.',
           '# No main effect is mixed with a pair. Pair products may agree inside a block.']
    for label, levels in arms.items():
        for key in levels[0]:
            out.append(f'# {label} {key} on {levels[1][key]} off {levels[0][key]}')

    def settings(bits):
        return [f'set {k} {v}' for levels, bit in zip(arms.values(), bits)
                for k,v in levels[int(bit)].items()]

    points, safe, poses = yard()
    out += ['# save save_play_1402', 'until 200', 'stick 0 0 0 0']
    want = [p for p in points if places == 'all' or p[0] in places.split(',')]
    if not want or (places != 'all' and len(want) != len(places.split(','))):
        raise ValueError(f'places are all or some of {[p[0] for p in points]}')
    auto = not int(drives)
    drives = int(drives) or (4 if len(want) <= 4 else 2)
    if drives < 2 or drives % 2:
        raise ValueError('need an even number of drives')
    routes_to_run = []
    for n,w,h,m in want:
        q = [v for v in poses(w)[0] if v[0] <= (20 if len(want)>6 else 30)]
        a = q[0]
        duration = 6 + q[-1][0]
        clock = f'scene clock {h} {m} 0'
        pts = ['scene point %.2f %.1f %.1f %.1f 0 %.1f' % (k/4, *a[1:4], (a[4]+30*k)%360) for k in range(24)]
        pts += ['scene point %.2f %.1f %.1f %.1f 0 %.1f' % (6+v[0], *v[1:]) for v in q]
        setups = [[clock, 'scene go %.1f %.1f %.1f 0 %.1f' % a[1:], f'scene settle {settle}',
                   f'wait {wait}', 'scene clear', *pts, clock] for settle,wait in [(400,90),(90,30)]]
        count,frames = timing(duration,width)
        if frames < 28:
            raise ValueError(f'{n} too short for {width} combinations after settling')
        routes_to_run.append((n,setups,duration,count,frames))
    blocks = sum(count//width for _,_,_,count,_ in routes_to_run)
    if auto:
        drives = max(drives, 2*math.ceil(6/blocks))
    elif blocks*drives//2 < 6:
        print('Warning: fewer than six matched groups. This can check the scene but cannot give a verdict.')
    t = START
    if warm or any(off.get('SHADER_ALT') != on.get('SHADER_ALT') for off,on in arms.values()):
        t += warmup(out,routes_to_run,settings('0'*len(arms)),settings('1'*len(arms)),warm=='look')
    out += ['label timed', *safe, 'scene weather sunny']
    for n,setups,duration,count,frames in routes_to_run:
        for d in range(drives):
            if d % 2 == 0:
                rows = multi_order(rng, len(arms), count)
            row = rows[d % 2]
            out += [*settings(row[0]), *setups[min(d,1)], f'label {n}.{d}.roll', 'scene roll']
            for k, bits in enumerate(row):
                out += [*settings(bits), f'label {n}.{d}.M{bits}_{k}', f'wait {frames}']
            out += ['scene join', f'label {n}.{d}.end']
            t += max(duration, count*frames/30) + (16 if d == 0 else 4)
    out += [*settings('0'*len(arms)), 'label done', 'quit']
    if any(len(line.encode()) >= 255 for line in out):
        raise ValueError('control line too long')
    path = Path(output) if output else ROOT/f'runs/winmac-gap/pair-{name}.txt'
    path.write_text('\n'.join(out)+'\n')
    print(f'{path} uses {width} combinations per block. No main effect is mixed with a pair.')
    return t/60, [p[0] for p in want], drives


def script(name, on=None, off=None, places='all', drives=0, seed=None, tests=None, output=None, warm=False):
    if tests is not None:
        return multi_script(name, tests, places, drives, seed, output, warm)
    points, safe, poses = yard()
    arms = {'A': off.split(','), 'B': on.split(',')}
    if not name.startswith('null') and [a.partition('=')[0] for a in arms['A']] != [a.partition('=')[0] for a in arms['B']]:
        raise ValueError('both arms must set the same switches')
    arms['C'] = arms['A']
    want = [p for p in points if places == 'all' or p[0] in places.split(',')]
    if not want or (places != 'all' and len(want) != len(places.split(','))):
        raise ValueError(f'places are all or some of {[p[0] for p in points]}')
    drives = int(drives) or (4 if len(want) <= 4 else 2)
    if drives < 2 or drives % 2:
        raise ValueError('need an even number of drives')
    if seed is None:
        seed = random.SystemRandom().getrandbits(64)
    rng = random.Random(seed)
    secs = 20 if len(want) > 6 else 30
    t = START
    out = [f'# pair-{name}: {len(want)} places, {drives} drives each', f'# seed {seed}',
           '# C (same) uses A (off)', *[f'# {title} {x}' for title, arm in [('on (B)', 'B'), ('off (A)', 'A')] for x in arms[arm]],
           '# save save_play_1402', 'until 200', 'stick 0 0 0 0', 'label timed', *safe, 'scene weather sunny']

    def settings(arm):
        return ['set %s %s' % tuple(x.split('=')) for x in arms[arm]]

    for n, w, h, m in want:
        q, _ = poses(w)
        q = [p for p in q if p[0] <= secs]
        a = q[0]
        duration = 6 + q[-1][0]
        clock = f'scene clock {h} {m} 0'
        pts = ['scene point %.2f %.1f %.1f %.1f 0 %.1f' % (k/4, *a[1:4], (a[4]+30*k)%360) for k in range(24)]
        pts += ['scene point %.2f %.1f %.1f %.1f 0 %.1f' % (6+p[0], *p[1:]) for p in q]
        count = 3 * max(1, round(duration*30/(3*BLOCK)))
        for d in range(drives):
            if d % 2 == 0:
                rows = order(rng, count)
            row = rows[d % 2]
            out += [*settings(row[0]), clock, 'scene go %.1f %.1f %.1f 0 %.1f' % a[1:],
                    f'scene settle {400 if d==0 else 90}', f'wait {90 if d==0 else 30}',
                    'scene clear', *pts, clock, f'label {n}.{d}.roll', 'scene roll']
            for k, arm in enumerate(row):
                out += [*settings(arm), f'label {n}.{d}.{arm}{k}', f'wait {BLOCK}']
            out += ['scene join', f'label {n}.{d}.end']
            t += max(duration, count*BLOCK/30) + (16 if d == 0 else 4)
    (ROOT/f'runs/winmac-gap/pair-{name}.txt').write_text('\n'.join(out + ['label done', 'quit'])+'\n')
    return t/60, [p[0] for p in want], drives


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('name')
    parser.add_argument('args', nargs='*')
    parser.add_argument('--test', action='append', nargs=3, dest='tests', metavar=('LABEL', 'ON', 'OFF'))
    parser.add_argument('--places')
    parser.add_argument('--drives', type=int)
    parser.add_argument('--output')
    parser.add_argument('--warm', nargs='?', const='drive', choices=['drive','look'])
    parser.add_argument('--seed', type=int)
    a = parser.parse_intermixed_args()
    try:
        if a.tests is None:
            if len(a.args) not in (2,3,4) or a.output or a.warm or a.places or a.drives is not None:
                parser.error('expected NAME ON OFF [PLACES] [DRIVES] or NAME --test LABEL ON OFF')
            minutes, names, drives = script(a.name, *a.args, seed=a.seed)
        else:
            if len(a.args)>2 or (a.args and (a.places or a.drives is not None)):
                parser.error('give places and drives once')
            minutes, names, drives = multi_script(a.name, a.tests, *(a.args or [a.places or 'all', a.drives or 0]),
                                                  seed=a.seed, output=a.output, warm=a.warm)
    except (OSError, ValueError) as e:
        parser.error(str(e))
    print(f'{minutes:.1f} minutes: {drives} drives at each of {len(names)} places ({", ".join(names)})')
    sys.exit(3 if minutes > 14.5 else 0)
