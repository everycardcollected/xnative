"""Read stamped pictures from passes.tsv or a small cut.py file."""
from collections import defaultdict
from functools import lru_cache
import os
import pickle
import sys


def background():
    try:
        os.nice(10)
        return
    except OSError:
        if sys.platform == 'darwin':
            import ctypes
            # The sandbox can allow background threads but deny setpriority.
            if ctypes.CDLL(None).pthread_set_qos_class_self_np(0x09, 0) == 0:
                return
    print('Warning: could not lower reader priority', file=sys.stderr)


@lru_cache(4096)
def render(size, targets):
    if targets == '/250':
        w,h = map(int,size.split('x'))
        return 'SUN MAP' if h == 4*w else 'LAMP MAPS'
    n = sum(bool(t) for t in targets.split('/')[0].split(','))
    return f'SCENE {size} {n} targets' if n >= 5 else f'r {size} {targets}'


def name(key):
    if key.startswith('WIRES'):
        return 'WIRES'
    if key.startswith('r '):
        return render(*key.split()[1:3])
    return key


def step(c):
    if c[-1].startswith(b'5749523'):
        return 'WIRES'
    if c[3] == b'render':
        return render((c[6]+b'x'+c[7]).decode(), c[8].decode())
    if c[3] == b'compute' and len(c) > 19:
        return 'c ' + c[19][:8].decode()
    return c[3].decode()


def ordered(stream):
    """Passes precede their ticket. Queues can finish out of order.

    Keep the current second and its neighbour. Refuse data that would
    change a picture already counted. Sort by end, as in cut.py.
    """
    from pair_shaders import tickets,drawing
    buckets = defaultdict(list)
    latest = -1
    for f,passes,uses in tickets(stream):
        for c in passes:
            a,b = float(c[4]),float(c[5])
            if b <= a:
                continue
            label = ''
            if c[3]==b'render' and c[2] in uses:
                label = drawing(uses[c[2]],c[8].startswith(b'71,70,'))
            second = int(b)
            if second > latest:
                latest = second
                for old in sorted(buckets):
                    if old < latest-1:
                        yield from sorted(buckets.pop(old), key=lambda x: x[0])
            if second < latest-1:
                raise ValueError('pass ticket more than a second out of order')
            buckets[second].append((b,a,step(c),f,label))
    for old in sorted(buckets):
        yield from sorted(buckets[old], key=lambda x: x[0])


def cut(stream):
    start = previous = None
    seq = []
    for b,a,key,f,label in ordered(stream):
        if start is not None and b-start < .2:
            seq.append((a,b,key,f,label))
        if key != 'mfx':
            continue
        if start is not None and f == previous+1 and .008 < b-start < .2:
            mark = [i for _,_,k,i,_ in seq if k == 'c 97880fcd']
            if len(mark) == 1 and any(k == 'rt' for _,_,k,_,_ in seq):
                yield mark[0], [(k,(s-start)*1000,(e-start)*1000,label) for s,e,k,_,label in sorted(seq)]
        start,previous,seq = b,f,[]


class DataOnly(pickle.Unpickler):
    def find_class(self, module, name):
        raise ValueError('expected only picture data in the cut')


def records(stream):
    if stream.peek(1)[:1] == b'\x80':
        try:
            for r in DataOnly(stream).load():
                yield r['f'], [(name(k),s,e,'') for k,s,e,*_ in r['seq']]
        except (pickle.UnpicklingError, TypeError) as e:
            raise ValueError('bad picture cut') from e
    else:
        yield from cut(stream)


def pictures(path,classes=False):
    """Every interval of GPU time belongs to at most one exclusive step.
    Raw times count overlaps and must never be added to exclusive times.
    """
    recent, seen = {}, set()
    duplicates = 0
    with open(path, 'rb', buffering=1024*1024) as stream:
        for f, seq in records(stream):
            if f in recent:
                recent[f] = None
                duplicates += 1
                continue
            if f in seen:
                raise ValueError(f'late repeated GPU stamp at frame {f}')
            values = defaultdict(float)
            end = 0.
            for key,s,e,label in seq:
                if s > end:
                    values['excl EMPTY'] += s-end
                    end = s
                if e > end:
                    values['excl '+key] += e-end
                    end = e
                values['raw '+key] += e-s
                if classes and label:
                    values[key,label] += e-s
            values['ALL GPU'] = end
            recent[f] = values
            if len(recent) > 32:
                first = next(iter(recent))
                seen.add(first)
                value = recent.pop(first)
                if value is not None:
                    yield first,value
    if duplicates:
        print(f'Left out ambiguous GPU stamps ({duplicates} repeats).')
    yield from ((f,v) for f,v in recent.items() if v is not None)


def stamped_bins(F,blocks,path,holds=None,presence=None):
    """Use only stamped pictures, including for the wall comparison."""
    at = {}
    for block in blocks:
        for _,_,bins in block:
            for sides in bins:
                for frames in sides:
                    slot = [0,defaultdict(float)]
                    for f in frames:
                        at[f] = slot
    total = kept = 0
    if holds:
        from pair_shaders import held_pictures
        rows = held_pictures(path,holds)
    else:
        rows = pictures(path,classes=presence is not None)
    for f,values in rows:
        total += 1
        if f in at:
            kept += 1
            if presence is not None:
                presence.add(values)
            slot = at[f]
            slot[0] += 1
            slot[1]['wall'] += F[f]
            for key,v in values.items():
                slot[1][key] += v
    print(f'{total} stamped pictures, {kept} in matching bins before requiring both sides.')
    return at


def differences(at,bins):
    """A missing step in a stamped picture costs zero. An unstamped side
    leaves out the whole quarter second for every step."""
    diff = defaultdict(float)
    n = 0
    for a,b in bins:
        na,sa = at[a[0]]
        nb,sb = at[b[0]]
        if na and nb:
            for sign,values,count in [(1,sa,na),(-1,sb,nb)]:
                for key,v in values.items():
                    diff[key] += sign*v/count
            n += 1
    return {key:v/n for key,v in diff.items()}
