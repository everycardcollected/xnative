"""Run with python3 -B. Use --games 300 for the longer replay.

Replay the five places on their original clock. The sample has no log.
These approximate roll frames use the changes in draw count around jumps,
the 18 second rides and the waits in time8-control.txt. Keep each stretch
intact, including long frames, drift and differences between drives.
"""
import argparse
from contextlib import redirect_stdout
import gzip
import io
import json
from itertools import combinations
from pathlib import Path
import pickle
import random
import re
import subprocess
import sys
import tempfile
from unittest.mock import patch

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT/'tools/bench'))
import pair
import pair_read as read
import pair_steps as steps
import pair_shaders as shaders
from pair_fit import Fit

# Drive starts, wall_ms for all pictures with d >= 50, then the pass and
# ticket lines through the first ticket of picture 21.
with gzip.open(Path(__file__).parent/'data/pair.gz') as fixture:
    STARTS = json.loads(fixture.readline())
    TIMES = list(map(float,fixture.readline().split()))
    PASSES = fixture.read()
EFFECTS = (0,.2,.35,.5,1.)
TESTS = [(s.lower(),s+'=1',s+'=0') for s in
         ['TILES','WRITE_VIEW','EDIT_RUNS','GRID_LAYERS','RT_OFF','SHADER_ALT']]


def refuse(fn,*args):
    try:
        fn(*args)
    except ValueError:
        return
    raise AssertionError('bad data accepted')


def generator(tmp):
    for n in range(1,7):
        width = pair.size(n)
        first,back = pair.multi_order(random.Random(726),n,width)
        assert (first,back) == pair.multi_order(random.Random(726),n,width)
        assert (first,back) != pair.multi_order(random.Random(727),n,width)
        assert sorted(first)==sorted(back) and len(set(first))==width
        assert all(pair.opposite(a)==b for a,b in zip(first,back))
        columns = list(zip(*[[1 if b=='1' else -1 for b in s] for s in first]))
        assert all(sum(c)==0 for c in columns)
        for a,b in combinations(columns,2):
            assert sum(x*y for x,y in zip(a,b))==0
            assert all(sum(x*y*z for x,y,z in zip(a,b,c))==0 for c in columns)
    refuse(pair.switches,[])
    refuse(pair.switches,TESTS+TESTS[:1])
    refuse(pair.switches,[TESTS[0],('other','TILES=2','TILES=1')])
    refuse(pair.switches,[TESTS[-1],('other','SHADER_ALT=2','SHADER_ALT=0')])
    refuse(pair.switches,[('bad','WRITE_VIEW=1','EDIT_RUNS=1')])
    refuse(pair.switches,[('bad','NOT_LIVE=1','NOT_LIVE=0')])
    refuse(pair.switches,[('bad','WRITE_VIEW=2','WRITE_VIEW=0')])
    refuse(pair.switches,[('bad','TILES=1\nquit','TILES=0')])
    def poses(x):
        return [(0,x,2,3,4),(6,x+150,2,3,4),(12,x+155,6,7,8)],None

    yard = ([('hill',1,7,5),('city',2,12,0),('bay',3,18,30)],['scene clear'],poses)
    path = tmp/'control.txt'
    def make(tests,warm=False):
        with redirect_stdout(io.StringIO()) as message, patch.object(pair,'yard',return_value=yard):
            minutes,_,_ = pair.multi_script('example',tests,'hill,bay',6,32,path,warm)
        return path.read_text(),minutes,message.getvalue()

    cold,base,_ = make(TESTS[:-1])
    hot,total,msg = make(TESTS[:-1],True)
    look,brief,_ = make(TESTS[:-1],'look')
    assert 'ready ' not in cold and 'Warm-up adds' in msg
    assert abs((brief-base)*60-8) < 1e-8 and total>brief
    assert 'scene play' not in look.split('label timed')[0]
    assert cold.split('label timed')[1] == look.split('label timed')[1]
    assert cold.split('label timed')[1] == hot.split('label timed')[1]
    assert 'ready ' not in make([('same','SHADER_ALT=2','SHADER_ALT=2')])[0]
    text,_,_ = make(TESTS)
    assert text == make(TESTS,True)[0]
    assert 'scene play' not in make(TESTS,'look')[0].split('label timed')[0]
    prefix,measured = text.split('label timed')
    assert 'ready ' not in measured and '\nlabel ' not in prefix
    assert prefix.count('scene play\n')==4 and 'scene roll' not in prefix
    for road in prefix.split('# warm ')[1:]:
        points = [line.split()[2:] for line in road.splitlines() if line.startswith('scene point ')]
        assert len(points)==27 and road.count('scene play\n')==2
        assert float(points[0][0])==0 and float(points[-1][0])<3
        assert all(float(b[0])>float(a[0]) for a,b in zip(points,points[1:]))
        assert 1 < float(points[-2][0])-float(points[-3][0]) < 1.02
        assert float(points[-1][1])-float(points[0][1])==155
    views,settings = [],{}
    for line in prefix.splitlines():
        if line.startswith('scene go '):
            x = float(line.split()[2])
        elif line.startswith('set '):
            _,key,value = line.split()
            settings[key] = int(value)
        elif line.startswith('ready '):
            views.append((x,settings.copy()))
    assert views == [(x,{s.upper():v for s,_,_ in TESTS}) for x in (1,3) for v in (0,1)]
    lines = text.splitlines()
    labels = []
    for i,line in enumerate(lines):
        if line.startswith('label '):
            labels.append((i,line.split()[1]))
        if m := re.search(r'\.M([01]+)_',line):
            expected = ['set '+t[1 if bit=='1' else 2].replace('=',' ') for t,bit in zip(TESTS,m[1])]
            assert lines[i-6:i]==expected
    names,width,rows = read.layout(labels,text)
    assert len(names)==6 and width==16 and len(rows)==12
    refuse(read.layout,labels[:6]+labels[7:],text)
    refuse(read.layout,labels[:6]+labels[7:],text.split('# bits')[0])
    old,_ = schedule(43,0)
    assert len(read.layout(old,'')[2])==20


def fitting():
    # Remove a different turn in each block. Include large drive offsets,
    # other switches moving at once, a sham and a known joint effect.
    rng = random.Random(394)
    groups = []
    for d in range(16):
        group = []
        row,_ = pair.multi_order(rng,6,16)
        for k,bits in enumerate(row):
            if d == k:
                continue
            x = [1 if b=='1' else -1 for b in bits]
            diff = d + .4*x[0] - .8*x[1] + 1.1*x[4]
            twice = 100 + k + 2.5*x[0]*x[1]
            group.append(((d//2,d%2*2,0,k),x,{'wall':diff},{'wall':twice}))
        groups.append(group)
    fit = read.main_fit(groups)
    values = [v['wall'] for group in groups for _,_,v,_ in group]
    result = fit.estimate(values,7)
    assert all(abs(x[0]-b)<1e-8 for x,b in zip(result,[.4,-.8,0,0,1.1,0,0]))
    assert not read.changed(result[-1])
    model,v,_ = read.joints(groups,6)
    effects = model.estimate(v,15)
    assert abs(effects[0][0]-2.5)<1e-8 and read.changed(effects[0])
    assert not any(map(read.changed,effects[1:]))
    refuse(read.main_fit,groups[:3])
    refuse(Fit,[[[[1,1],[-1,-1]]]]*10)
    noisy = [x+rng.gauss(0,.25) for x in values]
    wide = fit.estimate(noisy,7)[0]
    assert wide[1] > fit.estimate(noisy,1)[0][1] >= 1.96*max(wide[2:])


def pictures(tmp):
    passes = tmp/'passes.tsv'
    passes.write_bytes(PASSES)
    with redirect_stdout(io.StringIO()) as out:
        real = list(steps.pictures(passes))
    assert len(real)==14 and 'repeats' in out.getvalue()
    for _,v in real:
        assert abs(v['ALL GPU']-sum(x for k,x in v.items() if k.startswith('excl '))) < 1e-8
    assert any('raw c 97880fcd' in v for _,v in real)
    # The raw gain overlaps with a second pass. The exclusive saving
    # is paid back by that pass and the wall stays flat.
    labels,spans = schedule(593,2)
    F = [33.]*(labels[-1][0]+1)
    control = '# pair-multi 1 8 first other\n'
    path = tmp/'cut.pkl'
    cut = []
    for a,b,bits in spans:
        for f in range(a,b,5):
            end = 8-int(bits[0])
            cut.append(dict(f=f,seq=[('a',0,end,f,0,1,0),('b',6,12,f,0,1,0)]))
    path.write_bytes(pickle.dumps(cut))
    (tmp/'control.txt').write_text(control)
    (tmp/'frames.tsv').write_text('d\twall_ms\n' + '50\t33\n'*len(F))
    (tmp/'log.txt').write_text(''.join(f'[CONTROL] f3d={f} line=1 label {s}\n' for f,s in labels))
    cli = subprocess.run([sys.executable,'-B',read.__file__,str(tmp),'--steps',str(path)],
                         capture_output=True,text=True)
    assert cli.returncode==0, (cli.stdout,cli.stderr)
    result = cli.stdout
    assert all(s in result for s in ('excl a','raw a','excl b','give back','sum of the rest','whole picture'))
    assert 'SAVES' not in result and 'raw b ' not in result
    refuse(read.multi_report,F,labels,'GPU ERROR',control)
    refuse(read.multi_report,F,labels[:-1],'',control)
    for a,b,bits in spans:
        F[a:b] = [40.5 + int(bits[0]) - 2*int(bits[1])]*(b-a)
    with redirect_stdout(io.StringIO()) as out:
        assert read.multi_report(F,labels,'',control)==0
    gain,cost,check = out.getvalue().splitlines()[-3:]
    assert gain.startswith('other ') and '-2.0000 ms' in gain and '-5.00%' in gain and 'SAVES' in gain
    assert cost.startswith('first ') and '+1.0000 ms' in cost and '+2.50%' in cost and 'COSTS' in cost
    assert check.startswith('check ') and 'no change shown' in check
    with redirect_stdout(io.StringIO()) as out:
        for a,b,bits in spans:
            F[a:b] = [33-int(bits[-1])]*int(b-a)
        assert read.multi_report(F,labels,'',control)==1
    assert 'CHECK FAILED' in out.getvalue() and 'SAVES' not in out.getvalue()
    assert out.getvalue().splitlines()[-1].endswith('CHECK FAILED')



def shader_tests(tmp):
    geom = 'abcdef0199999999'
    ground = '035a6cca11111111'
    job = '0011ccdd55555555'
    path = tmp/'ids.txt'
    path.write_text(f'{geom.upper()},035a6cca\n{job}\nfeed1234\n')
    ids = shaders.shader_list(str(path))
    assert ids == shaders.shader_list(f'{geom},035a6cca,{job},feed1234')
    refuse(shaders.shader_list,'01234')
    def draw(f,i,kind,ms,uses):
        target = '71,70,70,70,/260' if kind=='render' else '/0'
        row = f'P\t{f}\t{i}\t{kind}\t0\t{ms/1000}\t1120\t624\t{target}\t1\n'
        return row + (f'K\t{f}\t{i}\t{uses}\n' if uses else '')

    def ticket(f):
        return f'T\t{f}\t{f}\t0\n'

    # Both fields match, even several times, but the pass counts once.
    a = f'{geom}+{ground}:4 {geom}+{ground}:2'
    b = '1122334411111111+8097d89111111111:13'
    rows = [draw(1,0,'render',2,a),draw(1,1,'compute',3,job+':1'),draw(1,2,'render',4,b),
            draw(1,3,'blit',5,''),ticket(1),draw(2,0,'render',4,b),ticket(2),
            draw(3,0,'render',2,a),draw(3,1,'compute',3,''),ticket(3),
            draw(4,0,'render',1,''),ticket(4),f'K\t4\t0\t{geom}+0000000000000000:2\n',
            draw(5,0,'render',1,''),ticket(5),
            draw(6,0,'compute',2,'0011ccdd00000000:2'),ticket(6)]
    passes = tmp/'passes.tsv'
    passes.write_text(''.join(rows))
    with redirect_stdout(io.StringIO()) as log:
        held = dict(shaders.held_pictures(passes,ids))
    assert '2 of 6' in log.getvalue() and 'feed1234' in log.getvalue()
    assert set(held)=={1,2,4,6}
    assert list(held[1].values())==[5,4,5] and list(held[2].values())==[0,4,0]
    assert list(held[4].values())==[1,0,0] and list(held[6].values())==[0,0,2]

    # A different member of the main family leads as the view changes.
    c = '2222222222222222+b62eddf522222222:20'
    assert shaders.drawing((a+' '+b).encode(),True)=='ground'
    assert shaders.drawing(b.encode(),True)==shaders.drawing(c.encode(),True)=='main scene'
    seen = shaders.Presence()
    seen.add({('target','ground'):1,('sky','a'):1,('target','main'):1})
    seen.add({('target','ground'):1,('sky','b'):1,('target','main'):1})
    assert seen.shared()==[('target','ground'),('target','main')]

    # Pre-triple games had only A and B. They have no same-off question.
    labels,spans = schedule(987,0)
    for i,(f,name) in enumerate(labels):
        if m := re.fullmatch(r'(.+\.(\d+)\.)[ABC](\d+)',name):
            arm = 'AB'[(int(m[2])+int(m[3]))%2]
            labels[i] = f,m[1]+arm+m[3]
    with passes.open('w') as file:
        for lo,hi,_ in spans:
            file.write(draw(lo+45,0,'render',1,a)+ticket(lo+45))
    with redirect_stdout(io.StringIO()) as out:
        assert read.multi_report([33.]*(labels[-1][0]+1),labels,'','',passes,ids)==0
    assert 'for 4 comparisons' in out.getvalue() and 'No check' in out.getvalue()

    for n in (0,2):
        labels,spans = schedule(987,n)
        control = '# pair-multi 1 8 first other\n' if n else ''
        F = [33.]*(labels[-1][0]+1)
        with passes.open('w') as file:
            for lo,hi,bits in spans:
                on = bits[0] in 'B1'
                for f in range(lo,hi,7):
                    file.write(draw(f,0,'render',2-int(on),a)+ticket(f))
        with redirect_stdout(io.StringIO()) as out:
            assert read.multi_report(F,labels,'',control,passes,ids)==0
        text = out.getvalue()
        assert f'for {4*(n+1 if n else 2)} comparisons' in text
        assert 'holds listed shaders   -1.0000' in text
        assert text.count('holds listed shaders')==(n+1 if n else 2)


def examples():
    with tempfile.TemporaryDirectory(dir=Path(__file__).parent) as directory:
        generator(Path(directory))
        fitting()
        pictures(Path(directory))
        shader_tests(Path(directory))


def schedule(seed, n):
    rng = random.Random(seed)
    turns,length = pair.timing(18,pair.size(n)) if n else (6,90)
    labels,spans = [],[]
    for place,starts in STARTS.items():
        for d,start in enumerate(starts):
            if d%2 == 0:
                rows = pair.multi_order(rng,n,turns) if n else pair.order(rng,turns)
            labels.append((start,f'{place}.{d}.roll'))
            for i,bits in enumerate(rows[d%2]):
                tag = f'M{bits}_{i}' if n else f'{bits}{i}'
                f = start+i*length
                labels.append((f,f'{place}.{d}.{tag}'))
                spans.append((f+1,f+length+1,bits))
            labels.append((start+turns*length+1,f'{place}.{d}.end'))
    labels.append((labels[-1][0],'done'))
    return labels,spans


def replay(times,n,labels,spans,gain,joint=0):
    # Inject before computing elapsed time. A faster drive moves the
    # quarter-second boundaries and can even lose matching turns.
    F = times.copy()
    for a,b,bits in spans:
        saving = gain*(bits[:-1].count('1') if n else int(bits=='B'))
        if joint and bits.startswith('11'):
            saving -= joint
        if saving:
            F[a:b] = [x-saving for x in times[a:b]]
    if not n:
        result = read.estimate([v for group in read.groups(F,labels).values() for v in group])
        return [result[-1] if result else 'NOT PROVEN']
    control = f'# pair-multi 1 {pair.size(n)} ' + ' '.join(t[0] for t in TESTS[:n])
    _,blocks = read.matches(F,labels,control)
    with redirect_stdout(io.StringIO()):
        groups = read.observations(F,blocks)
    if joint:
        try:
            fit,values,_ = read.joints(groups,n)
        except ValueError:
            return 0,0
        return fit.estimate(values,n*(n-1)//2)[0]
    return verdicts(groups,n)


def verdicts(groups,n):
    _,_,result = read.fit_picture(TESTS[:n],groups)
    return ['NOT PROVEN' if read.changed(result[-1]) or not read.changed(r) else
            'SAVES' if r[0]<0 else 'COSTS' for r in result[:-1]]


def short_null(times,n):
    # Without any changes the elapsed times are identical in all 300 games.
    # Match the frames once. Only the design and its fit need to change.
    labels,_ = schedule(91723,n)
    control = f'# pair-multi 1 {pair.size(n)} ' + ' '.join(t[0] for t in TESTS[:n])
    _,blocks = read.matches(times,labels,control)
    with redirect_stdout(io.StringIO()):
        data = read.observations(times,blocks)
    hits = 0
    for i in range(300):
        rng = random.Random(91723+i)
        count,_ = pair.timing(18,pair.size(n))
        rows = {(p,d):pair.multi_order(rng,n,count)[0] for p in STARTS for d in (0,2)}
        groups = []
        for group in data:
            new = []
            for loc,_,v,s in group:
                p,d,start,k = loc
                x = [1 if b=='1' else -1 for b in rows[p,d][start+k]]
                new.append((loc,x,v,s))
            groups.append(new)
        hits += any(v!='NOT PROVEN' for v in verdicts(groups,n))
    assert hits <= 15
    return hits


def simulate(games,start=0,counts=(0,1,3,6,2)):
    times = TIMES
    print('Games with any false verdict, then saves per switch at 0.2, 0.35, 0.5 and 1 ms')
    for n in counts:
        hits = [0]*5
        for i in range(start,start+games):
            labels,spans = schedule(91723+i,n)
            if n == 2:
                r = replay(times,n,labels,spans,1.,joint=2.)
                hits[0] += r[0] > r[1]
                continue
            for j,gain in enumerate(EFFECTS):
                result = replay(times,n,labels,spans,gain)
                if gain:
                    hits[j] += result.count('SAVES')
                else:
                    hits[0] += any(v!='NOT PROVEN' for v in result)
        if n == 2:
            print(f'Two 1 ms gains cancel together, detected {hits[0]}/{games}')
            if games >= 300:
                assert hits[0] > games//2
        else:
            label = f'{n} together' if n else 'one game each today'
            null = f'{short_null(times,n)}/300' if n and games<=4 else f'{hits[0]}/{games}'
            print(label, null, *(f'{h/(games*(n or 1)):.1%}' for h in hits[1:]))
            if games >= 300:
                assert hits[0] <= .05*games
            if n and games >= 4:
                assert hits[-1] >= .5*games*n


def test_pair_multi():
    examples()
    simulate(4)


if __name__ == '__main__':
    steps.background()
    p = argparse.ArgumentParser()
    p.add_argument('--games',type=int,default=4)
    p.add_argument('--start',type=int,default=0)
    p.add_argument('--counts',type=int,nargs='+',default=[0,1,3,6,2])
    a = p.parse_args()
    if a.games < 1:
        p.error('need at least one game')
    examples()
    simulate(a.games,a.start,a.counts)
