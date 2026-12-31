"""pair_read.py TAG [--steps [PASSES.tsv or CUT.pkl]] [--holds LIST]
Give --holds a comma list or file of guest shaders fixed before the game.
It needs passes.tsv with K lines and sums each matching pass once.
Read a multi-switch game, or compare on and same against off in triples.
For multi-switch games keep control.txt beside log.txt and frames.tsv.
Old results use B (on) minus A (off) for each place: every quarter second of a drive is compared with the same quarter second of the drive with the arms swapped.
"where it is slow": the fifth of these spots that is slowest in the mean of both arms (chosen without looking at the difference). Noise: the blocks of 90 frames drawn anew 1000 times (blocks beside each other share their luck)."""
import argparse, re,sys,random,statistics as st
from itertools import combinations
from pathlib import Path
from math import sqrt, isfinite
import pair
from pair_fit import main_fit, joints
SKIP=12; BIN=.25; fm=st.fmean
FAILURE = re.compile(r'GPU ERROR|device-lost|GUEST_THREAD_DIED|FATAL HOST SIGNAL|page fault|\[(?:CONTROL|SCENE)\].*?(?:BAD LINE|the scene failed|refused(?![ =]*0\b))')

def frames(d, strict=False):
    F=[]
    with open(d+'/frames.tsv',errors='replace') as file:
        i={h:n for n,h in enumerate(next(file).strip().split('\t'))}
        previous = None
        for l in file:
            c=l.split('\t')
            try:
                if strict and 'f' in i:
                    f = int(c[i['f']])
                    if previous is not None and f != previous+1:
                        raise ValueError('gap in frames.tsv')
                    previous = f
                if float(c[i['d']])>=50:
                    v = float(c[i['wall_ms']])
                    if strict and (not isfinite(v) or v < 0):
                        raise ValueError('bad wall time')
                    F.append(v)
            except(ValueError,IndexError):
                if strict:
                    raise ValueError('missing or bad frame in frames.tsv')
    log=Path(d,'log.txt').read_text(errors='replace')
    return F,[(int(a),x) for a,x in re.findall(r'\[CONTROL\] f3d=(\d+) line=\d+ label (\S+)',log)],log
def drives(F,lab,indexed=False):
    dr={}
    for k,(a,x) in enumerate(lab):
        m=re.match(r'(.+)\.(\d+)\.roll$',x)
        if not m: continue
        B=[]; j=k+1
        while j < len(lab) and not lab[j][1].endswith(('.roll','.end')):
            B.append((lab[j][0], lab[j][1].rsplit('.',1)[-1]))
            j += 1
        if not B or j >= len(lab) or lab[j][1] != f'{m[1]}.{m[2]}.end': continue
        B.append((lab[j][0],None)); s=0; o={}; b=0
        for f in range(a+1,min(B[-1][0],len(F))):
            while b+1<len(B)-1 and f>B[b+1][0]: b+=1
            s+=F[f]/1000
            if f>B[b][0]+SKIP and F[f]<100:
                o.setdefault(int(s/BIN),[]).append((B[b][1][0],b,f if indexed else F[f]))
        dr.setdefault(m[1],{})[int(m[2])]=o
    return dr


def spots(F,lab):   # Old A/B scenes and reports
    dr=drives(F,lab)
    out={p:[] for p in dr}
    for p,D in dr.items():
        for e in range(0,len(D)-1,2):
            if e not in D or e+1 not in D: continue
            x,y=D[e],D[e+1]
            for t in sorted(set(x)&set(y)):
                if t*BIN<1: continue
                ax=st.multimode(a for a,_,_ in x[t])[0]; ay=st.multimode(a for a,_,_ in y[t])[0]
                if ax==ay: continue
                v={ax:fm(z for a,_,z in x[t] if a==ax),ay:fm(z for a,_,z in y[t] if a==ay)}
                out.setdefault(p,[]).append(((p,e,x[t][0][1]),v['A'],v['B'],'turn' if t*BIN<6 else 'drive'))
    return out
def slowest(S): return sorted(S,key=lambda s:-(s[1]+s[2]))[:max(1,len(S)//5)]
def line(S,seed=1):   # all spots: mean difference; slow spots: difference; the noise of both, one standard error
    rnd=random.Random(seed); G={}
    for s in S: G.setdefault(s[0],[]).append(s)
    d=lambda V:fm(b-a for _,a,b,_ in V); K=list(G); M=[];W=[]
    for _ in range(1000):
        V=[s for k in rnd.choices(K,k=len(K)) for s in G[k]]; M.append(d(V)); W.append(d(slowest(V)))
    q=slowest(S); return dict(mean=d(S),mse=st.pstdev(M),slow=d(q),sse=st.pstdev(W),base=fm(a for _,a,_,_ in q),n=len(S),blocks=len(K))
def null(S,n=2000,seed=2):   # the game as its own null test: on and off swapped at random, block by block. (spread of the slow spots' difference without any effect, share of swaps at least as far from zero as the real one)
    rnd=random.Random(seed); q=slowest(S); G={}
    for k,a,b,_ in q: G[k]=G.get(k,0)+b-a
    real=abs(sum(G.values()))/len(q); V=[sum(v if rnd.random()<.5 else -v for v in G.values())/len(q) for _ in range(n)]
    return st.pstdev(V),sum(abs(v)>=real-1e-12 for v in V)/n
def say(x,e): return 'no difference shown' if abs(x)<2*e else 'SAVES' if x<0 else 'COSTS'
# Each triple contains one comparison of each kind. Estimate differences
# by fitting the three arm means to those three differences with equal weight.
# For example, B-A has two direct votes and one via C (B-C plus C-A).
def triple(pairs):
    diffs = {}
    for arm, x, other, y in pairs:
        if arm == other:
            return None
        if arm > other:
            arm, other, x, y = other, arm, y, x
        diffs[arm+other] = y-x
    if diffs.keys() != {'AB', 'AC', 'BC'}:
        return None
    ba, ca, cb = (diffs[k] for k in ('AB', 'AC', 'BC'))
    return (2*ba+ca-cb)/3, (2*ca+ba+cb)/3


def paired_bins(first, second):
    # Keep only the same turn and quarter second. Drop bins spanning a switch.
    for t in sorted(first.keys() & second.keys()):
        a,b = first[t],second[t]
        k = a[0][1]
        if t*BIN >= 1 and all(i==k for _,i,_ in a+b):
            yield k,a,b


def groups(F, labels):
    out = {}
    for place, by_drive in drives(F, labels).items():
        rows = out[place] = []
        for d, first in by_drive.items():
            if d % 2 or d+1 not in by_drive:
                continue
            turns = {}
            for k,x,y in paired_bins(first,by_drive[d+1]):
                turns.setdefault(k, []).append((x[0][0], fm(v for _,_,v in x), y[0][0], fm(v for _,_,v in y)))
            for k in turns:
                if k % 3 or k+1 not in turns or k+2 not in turns:
                    continue
                pairs = []
                for i in range(k, k+3):
                    a, x, b, y = zip(*turns[i])
                    pairs.append((a[0], fm(x), b[0], fm(y)))
                result = triple(pairs)
                if result is not None:
                    rows.append(result)
    return out


# Two-sided Student t critical values, rounded up for groups between entries.
CRITICAL = [(1,12.707), (2,4.303), (3,3.183), (4,2.777), (5,2.571), (6,2.447), (7,2.365), (8,2.307), (9,2.263),
            (10,2.229), (12,2.179), (15,2.132), (20,2.087), (25,2.060),
            (30,2.043), (40,2.022), (60,2.001), (120,1.981)]


def estimate(rows):
    """Treat a randomized group of six turns as one observation."""
    n = len(rows)
    if n < 2:
        return None
    scale = next(t for df,t in reversed(CRITICAL) if df < n) / sqrt(n)
    on, same = zip(*rows)
    change, noise = fm(on), fm(same)
    half, control = scale*st.stdev(on), scale*st.stdev(same)
    # The full on interval must clear even the far edge of the sham
    # interval in either direction. A noisy control makes proof harder.
    limit = half + abs(noise) + control
    verdict = 'NOT PROVEN' if n < 6 or abs(change) <= limit else 'SAVES' if change < 0 else 'COSTS'
    return change, half, noise, control, limit, verdict


def report(F, lab, log):
    return int(not triple_report(groups(F,lab),lab,log))


def triple_report(by_place, lab, log):
    rows = [r for values in by_place.values() for r in values]
    print('ms per frame, negative is faster. Approximate 95% ranges for this game.')
    print('place          groups   on-off [95% range]       same-off [95% range]')
    for place, values in [*by_place.items(), ('ALL', rows)]:
        r = estimate(values)
        if not r:
            print(f'{place:14} {len(values):4}   too few complete groups for a range')
            continue
        a, h, c, k, limit, verdict = r
        print(f'{place:14} {len(values):4}   {a:+.3f} [{a-h:+.3f}, {a+h:+.3f}]   {c:+.3f} [{c-k:+.3f}, {c+k:+.3f}]')
    bad = FAILURE.search(log)
    if bad or not any(label == 'done' for _, label in lab):
        print('NOT PROVEN,', bad[0] if bad else 'no final label')
        return None
    if len(rows) < 6:
        print('NOT PROVEN, need at least six groups for a verdict')
        return None
    print(f'{verdict}. The on-off difference must exceed {limit:.3f} ms in this game to clear the same-off range.')
    print('Ranges assume independent groups of three matched turns. They exclude variation between games.')
    return r


def layout(labels, control, allow_pairs=False):
    """Check turn numbers before indexing any bins. Never close up a gap."""
    header = re.search(r'^# pair-multi (.*)$', control, re.M)
    multi = bool(header)
    if multi:
        version, width, *names = header[1].split()
        width = int(width)
        if (version != '1' or not 1 <= len(names) <= 6 or len(set(names)) != len(names)
                or width != pair.size(len(names))):
            raise ValueError('bad multi-switch header')
    else:
        names, width = ['on'], 3
        if allow_pairs and not any(re.fullmatch(r'.+\.\d+\.C\d+',x) for _,x in labels):
            width = 2
    expected = re.findall(r'^label (\S+)$', control, re.M)
    if expected and expected != [x for _,x in labels]:
        raise ValueError('label log differs from control.txt, missing or extra turns')
    if any(b < a for (a,_),(b,_) in zip(labels,labels[1:])):
        raise ValueError('labels out of time order')
    rows = {}
    active = None
    for f,label in labels:
        m = re.fullmatch(r'(.+)\.(\d+)\.(\w+)', label)
        if not m:
            if active:
                raise ValueError(f'unexpected label {label} within a drive')
            continue
        drive = m[1],int(m[2])
        if m[3] == 'roll':
            if active or drive in rows:
                raise ValueError(f'bad drive start {label}')
            active = drive
            row = rows[drive] = []
        elif drive != active:
            raise ValueError(f'no matching roll for {label}')
        elif m[3] == 'end':
            if not row or len(row)%width:
                raise ValueError(f'incomplete drive {label}')
            active = None
        else:
            turn = re.fullmatch(r'M([01]+)_(\d+)' if multi else r'([ABC])(\d+)', m[3])
            if not turn or int(turn[2]) != len(row) or (multi and len(turn[1]) != len(names)+1):
                raise ValueError(f'bad or missing turn at {label}, check control.txt')
            row.append(turn[1])
    if active or not rows:
        raise ValueError('unfinished or missing drive')
    for (place,d),row in rows.items():
        other = rows.get((place,d^1), [])
        if len(other) != len(row):
            raise ValueError(f'missing return or unequal drives at {place}')
        if d%2:
            continue
        for start in range(0,len(row),width):
            block = row[start:start+width]
            back = other[start:start+width]
            if multi:
                if back != list(map(pair.opposite,block)) or set(block) != set(back) or len(set(block)) != width:
                    raise ValueError(f'unmatched combinations at {place}')
                columns = list(zip(*block))
                if any(c.count('1')*2 != width for c in columns) or any(
                        sum(a==b=='1' for a,b in zip(x,y))*4 != width
                        for x,y in combinations(columns,2)):
                    raise ValueError(f'unbalanced combinations at {place}')
            elif sorted(block) != sorted(back) or sorted(block) != list('ABC'[:width]) or any(a==b for a,b in zip(block,back)):
                raise ValueError(f'incomplete comparisons at {place}')
    return names, width, rows


def matches(F, labels, control, allow_pairs=False):
    names,width,rows = layout(labels,control,allow_pairs)
    dr = drives(F,labels,indexed=True)
    blocks = []
    for (place,d),row in rows.items():
        if d%2:
            continue
        left,right = dr[place][d],dr[place][d+1]
        pairs = [[] for _ in row]
        for k,a,b in paired_bins(left,right):
            pairs[k].append(([f for _,_,f in a],[f for _,_,f in b]))
        for start in range(0,len(row),width):
            block = []
            for k in range(start,start+width):
                if width <= 3:
                    x = [int(row[k]==v)-int(rows[place,d+1][k]==v) for v in 'BC'[:width-1]]
                else:
                    x = [1 if v=='1' else -1 for v in row[k]]
                block.append(((place,d,start,k-start),x,pairs[k]))
            blocks.append(block)
    return names,blocks


def observations(F, blocks, path=None, holds=None, presence=None):
    if path:
        import pair_steps
        stamped = pair_steps.stamped_bins(F,blocks,path,holds,presence)
    result = []
    for block in blocks:
        group = []
        for loc,x,bins in block:
            if not bins:
                continue
            if path:
                diff = pair_steps.differences(stamped,bins)
                if diff:
                    group.append((loc,x,diff,{}))
            else:
                diff = twice = 0.
                for a,b in bins:
                    u,v = fm(map(F.__getitem__,a)),fm(map(F.__getitem__,b))
                    diff += u-v
                    twice += 2*(u+v)
                group.append((loc,x,{'wall':diff/len(bins)},{'wall':twice/len(bins)}))
        if len(group) >= (3 if len(block)==3 else 2):
            result.append(group)
    print(f'{len(result)}/{len(blocks)} groups, {sum(map(len,result))}/{sum(map(len,blocks))} matched positions used.')
    return result


def changed(r):
    return abs(r[0]) > r[1]


def interval(r):
    b,h = r[:2]
    return f'{b:+.4f} [{b-h:+.4f}, {b+h:+.4f}]'


def show_wall(names,rows,picture):
    check = changed(rows[-1])
    summary = []
    for label,r in zip(names+['check'],rows):
        if r is rows[-1]:
            verdict = 'CHECK FAILED' if check else 'no change shown'
        else:
            verdict = 'NOT PROVEN' if check or not changed(r) else 'SAVES' if r[0]<0 else 'COSTS'
        print(f'{label:20} {interval(r)}   cluster SE {r[2]:.4f}, shuffle SE {r[3]:.4f}   {verdict}')
        summary.append((r[0],f'{label}  {r[0]:+.4f} ms  {100*r[0]/picture:+.2f}%  {verdict}'))
    return summary,not check


def additivity(names, groups):
    if len(names) < 2:
        return
    try:
        model,values,where = joints(groups,len(names))
    except ValueError as e:
        print(f'Joint effects unresolved ({e}). Do not trust a sum.')
        return
    pairs = list(combinations(names,2))
    estimates = model.estimate(values,len(pairs))
    print(f'Joint effects on the picture, separate 95% family, {where} ({model.groups} groups).')
    for (a,b),r in zip(pairs,estimates):
        print(f'{a} x {b}  {interval(r)}' + ('  DOES NOT ADD' if changed(r) else ''))
    if any(map(changed,estimates)):
        print('Do not trust a sum. Individual effects average over the other settings.')
    else:
        print('No joint effect shown. This does not prove additivity.')


def fit_picture(names,groups):
    model = main_fit(groups)
    values = [v for group in groups for _,_,v,_ in group]
    return model,values,model.estimate([v['wall'] for v in values],len(names)+1)


def show_steps(names,groups,wall,presence):
    model,values,sample = fit_picture(names,groups)
    keys = sorted({k for v in values for k in v if isinstance(k,str) and k!='wall'})
    if 'ALL GPU' not in keys:
        raise ValueError('no stamped pictures in matched turns')
    family = len(keys)*(len(names)+1)
    print(f'Stamped pictures only, same groups for wall and all GPU steps. {family} GPU comparisons.')
    results = {key:model.estimate([v.get(key,0.) for v in values],family) for key in keys}
    print('Exclusive time counts each interval once, including EMPTY gaps. Raw pass times overlap.')
    for i,label in enumerate(names+['check']):
        print(f'{label}   sampled wall {interval(sample[i])}   ALL GPU {interval(results["ALL GPU"][i])}')
        for prefix in ('excl ', 'raw '):
            times = [(key,r[i]) for key,r in results.items() if key.startswith(prefix)]
            found = [(key,r) for key,r in times if changed(r)]
            rest = sum(r[0] for _,r in times if not changed(r))
            for key,r in sorted(found,key=lambda item:-abs(item[1][0])):
                print(f'  {key:38} {interval(r)} ms')
            print(f'  {prefix}sum of the rest {rest:+.4f} ms')
            gain = -sum(min(0,r[0]) for _,r in found)
            if gain:
                costs = sum(max(0,r[0]) for _,r in found) + max(0,rest)
                if costs:
                    print(f'  Other steps give back {costs:.4f} ms of {gain:.4f} ms saved in {prefix.strip()} steps.')
                if changed(wall[-1]) or not changed(wall[i]) or wall[i][0] >= 0:
                    print('  Step gain not established for the whole picture. It may be given back or hidden by overlap.')
                elif -wall[i][0] < gain:
                    print('  The whole picture shows a smaller gain. Some may be given back or hidden by overlap.')
    if changed(sample[-1]) or any(changed(r[-1]) for r in results.values()):
        print('GPU sample check failed. Do not rely on the step changes.')
    print('Steps are hints only. Overlap and sampling matter. The verdict stays with the whole picture.')
    # Keep the original totals and their correction intact. These raw
    # components are a separate family and must not be added to the totals.
    parts = presence.shared()
    if parts:
        family = len(parts)*(len(names)+1)
        print(f'Shared targets by guest shader, raw ms. Separate 95% ranges for {family} comparisons.')
        print('Ground if present, else most draws by shader family or geometry+pixel. Names must occur together in at least 50% of pictures.')
        print(f'Presence among {presence.pictures} stamped pictures in matching bins before requiring both sides.')
        for target,name in parts:
            rows = model.estimate([v.get((target,name),0.) for v in values],family)
            share = presence.counts[target,name]/presence.pictures
            print(f'{target}  {name}  {share:.1%}', *(f'{s} {interval(r)}' for s,r in zip(names+['check'],rows)))


def show_holds(labels,groups,check):
    from pair_shaders import HELD
    model = main_fit(groups)
    values = [v for g in groups for _,_,v,_ in g]
    keys = (*HELD,'wall')
    family = len(keys)*len(labels)
    print(f'Raw pass times by ticket picture, ms. Bonferroni 95% ranges for {family} comparisons.')
    print('Each pass counts once. Scene targets begin with 71,70. All four rows use the same pictures.')
    results = [model.estimate([v[k] for v in values],family) for k in keys]
    for i,label in enumerate(labels):
        for key,rows in zip(keys,results):
            print(f'{label:16} {key:22} {interval(rows[i])} ms')
    if check and any(changed(rows[-1]) for rows in results):
        print('Sample check failed. Do not rely on the pass changes.')
    print('Pass times can overlap. The full picture above decides the verdict.')


def multi_report(F,labels,log,control,path=None,holds=None):
    bad = FAILURE.search(log)
    if bad:
        raise ValueError(bad[0])
    if not labels or labels[-1][1] != 'done' or labels[-1][0] > len(F):
        raise ValueError('missing final label or frames')
    names,blocks = matches(F,labels,control,allow_pairs=bool(holds))
    width = len(blocks[0])
    if width == 2:
        # Early A/B games predate the same-off check.
        _,_,wall = fit_picture([],observations(F,blocks))
        print(f'All matched pictures, on-off {interval(wall[0])} ms. No check in this A/B game.')
        ok = True
    elif width == 3:
        # Asking for steps must never change a triple game's original verdict.
        original = triple_report(groups(F,labels),labels,log)
        if not original:
            return 1
        wall = [(original[0],original[4]),(0,0)]
        ok = True
        print('For stamped pictures use group jackknife and within-group label permutation, with Bonferroni ranges.')
    else:
        print('Whole picture, ms per frame. Negative is faster. Approximate simultaneous 95% ranges within this game.')
        print('Bonferroni across switches and check. Wider of group jackknife and within-group label permutation errors.')
        data = observations(F,blocks)
        _,_,wall = fit_picture(names,data)
        # Twice the sum of the two drive times is four times their mean.
        picture = fm(s['wall'] for g in data for _,_,_,s in g)/4
        summary,ok = show_wall(names,wall,picture)
        additivity(names,data)
        if not path:
            print(f'Change relative to the matched picture ({picture:.3f} ms), fastest first')
            for _,line in sorted(summary[:-1]) + summary[-1:]:
                print(line)
    if path:
        if holds:
            columns = ['on-off','same-off'][:width-1] if width<=3 else names+['check']
            show_holds(columns,observations(F,blocks,path,holds),width!=2)
        else:
            from pair_shaders import Presence
            presence = Presence()
            show_steps(names,observations(F,blocks,path,presence=presence),wall,presence)
    return 0 if ok else 1


if __name__=='__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tag')
    parser.add_argument('--steps',nargs='?',const='')
    parser.add_argument('--holds',metavar='LIST')
    args = parser.parse_args()
    d = args.tag if '/' in args.tag else str(pair.ROOT/'runs/bench'/args.tag)
    try:
        path = None
        holds = None
        if args.steps is not None or args.holds is not None:
            import pair_steps
            pair_steps.background()
            path = args.steps or str(Path(d,'passes.tsv'))
            if args.holds is not None:
                from pair_shaders import shader_list
                holds = shader_list(args.holds)
        file = Path(d,'control.txt')
        control = file.read_text(errors='replace') if file.is_file() else ''
        multi = '# pair-multi ' in control
        F,lab,log = frames(d, bool(path or multi))
        if multi or path or any(re.search(r'\.M[01]+_',x) for _,x in lab):
            sys.exit(multi_report(F,lab,log,control,path,holds))
    except (ValueError,OSError,KeyError,IndexError,EOFError,StopIteration) as e:
        sys.exit(f'NOT PROVEN, {e}')
    if any(re.fullmatch(r'.+\.\d+\.C\d+', x) for _, x in lab) or (
            re.search(r'(?m)^label .+\.\d+\.C\d+$', control)):
        sys.exit(report(F,lab,log))
    O=spots(F,lab); allS=[s for S in O.values() for s in S]
    bad=re.findall(r'\[(?:CONTROL|SCENE)\].*?(BAD LINE.*|the scene failed.*|refused(?![ =]*0\b).*)',log)
    if not O: print('NO BLOCKS AT ANY PLACE: the script never reached a drive.',*(b[:160] for b in bad[:3]),sep='\n  '); sys.exit(1)
    if bad: print('the script reported:',bad[0][:160])
    print('B (on) minus A (off), ms a frame, +- one standard error; below zero the switch saves\n%-14s %8s %16s %18s  %s'%('place','A slow','all spots','where it is slow','blocks'))
    for p,S in[*O.items(),('ALL',allS),('ALL turns',[s for s in allS if s[3]=='turn']),('ALL drives',[s for s in allS if s[3]=='drive'])]:
        if len(S)<20: print(f'{p:14} no blocks to compare' if not S else f'{p:14} only {len(S)} spots to compare, left out'); continue
        r=line(S); print('%-14s %8.1f %+8.2f +-%4.2f %+10.2f +-%4.2f  %3d  %s'%(p,r['base'],r['mean'],r['mse'],r['slow'],r['sse'],r['blocks'],say(r['slow'],r['sse']) if p.startswith('ALL') else ''))
    if len(allS)<20: print('too little to judge'); sys.exit(1)
    r=line(allS); print(f'smallest gain this game can show where it is slow (two standard errors): {2*r["sse"]:.2f} ms; over all spots {2*r["mse"]:.2f} ms')
    z,h=null(allS); print(f'own null test, on and off swapped at random block by block: spread {z:.2f} ms where it is slow; {100*h:.0f}% of the swaps look at least as good or bad as the real result (above 5%: not proven)')
    bad=len(re.findall('GPU ERROR|device-lost|GUEST_THREAD_DIED|FATAL HOST SIGNAL|page fault',log)); print('error lines',bad,'| reached its end','label done' in log); sys.exit(bool(bad) or 'label done' not in log)
