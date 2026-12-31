"""Join GPU passes to their guest shaders without keeping a game's pass log."""
from collections import defaultdict, deque
from functools import lru_cache
from pathlib import Path
import re

HELD = ('holds listed shaders', 'other scene passes', 'everything else')


def shader_list(arg):
    if ',' not in arg and Path(arg).is_file():
        arg = Path(arg).read_text()
    names = re.split(r'[,\s]+',arg.strip().lower())
    if not all(re.fullmatch('[0-9a-f]{8}([0-9a-f]{8})?',s) for s in names):
        raise ValueError('--holds needs a file or list of 8 or 16 digit hex shader names')
    return {s.encode() for s in names}


def tickets(stream):
    """A K row belongs to a ticket and pass index, even if it follows T.
    Allow a short delay before closing a ticket. Never guess past that window.
    """
    pending = defaultdict(list)
    uses = defaultdict(dict)
    ready = deque()
    lost = 0
    for line in stream:
        if line.startswith(b'P\t'):
            c = line.rstrip(b'\r\n').split(b'\t')
            pending[c[1]].append(c)
            if len(pending)>4096:
                raise ValueError('missing ticket lines')
        elif line.startswith(b'K\t'):
            _,ticket,i,draws = line.rstrip(b'\r\n').split(b'\t',3)
            uses[ticket][i] = draws.strip()
            if len(uses)>4096:
                raise ValueError('shader lists without tickets')
        elif line.startswith(b'T\t'):
            c = line.split(b'\t')
            if len(c)>=9:
                lost += int(c[8])
            ready.append((c[1],int(c[2])))
            if len(ready)>256:
                t,f = ready.popleft()
                yield f,pending.pop(t,()),uses.pop(t,{})
    for t,f in ready:
        yield f,pending.pop(t,()),uses.pop(t,{})
    if uses and uses.keys()-pending.keys():
        raise ValueError('late shader lists or missing tickets')
    if pending or lost:
        print(f'Pass trace reports {lost} lost pass times and {len(pending)} unfinished tickets.')


def held_pictures(path, wanted):
    """Sum raw durations by the picture on T. Count a pass once even if
    several listed shaders drew in it. Internal jobs need no guest list.
    """
    seen = set()
    short = {s for s in wanted if len(s)==8}
    full = wanted-short

    @lru_cache(2048)
    def contains(draws):
        found = False
        for token in draws.split():
            ids,calls = token.rsplit(b':',1)
            if calls==b'0':
                continue
            for key in ids.split(b'+'):
                if key[:8] in short:
                    seen.add(key[:8])
                    found = True
                if key in full:
                    seen.add(key)
                    found = True
        return found

    totals = defaultdict(lambda: [0.,0.,0.])
    missing,listed = set(),set()
    with open(path,'rb',buffering=1024*1024) as stream:
        if stream.peek(1)[:1] == b'\x80':
            raise ValueError('--holds requires passes.tsv with K lines, the cut has no shader lists')
        for f,passes,uses in tickets(stream):
            if not passes:
                continue
            times = totals[f]
            for c in passes:
                draws = uses.get(c[2])
                if draws:
                    listed.add(f)
                elif c[3] in (b'render',b'compute') and c[9]!=b'0':
                    missing.add(f)
                if draws and contains(draws):
                    row = 0
                elif c[3]==b'render' and c[8].startswith(b'71,70,'):
                    row = 1
                else:
                    row = 2
                times[row] += max(0.,float(c[5])-float(c[4]))*1000
    missing.update(totals.keys()-listed)
    print(f'{len(missing)} of {len(totals)} recorded pictures left out of all sampled rows for missing K lines.')
    if wanted-seen:
        print('Listed shaders never seen in K lines:', ', '.join(s.decode() for s in sorted(wanted-seen)))
    for f,times in totals.items():
        if f not in missing:
            yield f,dict(zip(HELD,times))


# Pixel shaders that draw together across the five roads. Use the same
# families for every game. A change of the most common member with the
# camera should not change the name. Only the first two have known roles.
FAMILIES = {
    'ground': '035a6cca a05bfd25 f783b191 0618915d 81670bef e537730f ec05215a 6087f1d0 b790c097 b160ee7b 36b6d36b 4add8b78 364bd1c8 55f764c3',
    'main scene': '8097d891 b62eddf5 41fa8ac1 6fdb49e5',
    'PS c4995fe8': 'c4995fe8 a5ac3e29 322a301a 75bbd424 919625c2',
    'PS 86aed3b5': '86aed3b5 2360e365 b5796eb7 be8687af 80c841b3',
    'PS df4d0510': 'df4d0510 d8442563 860da184 36f3a95c 598e0813',
    'PS 0faea5fb': '0faea5fb 7f8745c0 f1818150',
    'PS b5d1cfb1': 'b5d1cfb1 6eac9180 61b62cd7',
    'PS 8cd03e79': '8cd03e79 ef901067 92ac8136 04d10317 8620d8f2',
    'PS 6f53a857': '6f53a857 2959caeb 0bf9f642 eedcba1d c60b0c03 92c0eac9',
    'PS d35d5267': 'd35d5267 21b4644c 68ba243f 4a456c7c',
}
PIXEL = {s.encode():name for name,ids in FAMILIES.items() for s in ids.split()}


@lru_cache(4096)
def drawing(draws, scene):
    """Ground draws can be outnumbered by other draws on the same pass.
    Keep that family together. For the rest take the largest draw count
    by family or shader pair, resolving ties independently of K order."""
    votes = defaultdict(int)
    for token in draws.split():
        pair,_,count = token.partition(b':')
        g,_,p = pair.partition(b'+')
        if p and count!=b'0':
            label = PIXEL.get(p[:8]) if scene else None
            if label=='ground':
                return label
            votes[label or (g[:8]+b'+'+p[:8]).decode()] += int(count)
    return max(votes,key=lambda name:(votes[name],name),default='')


class Presence:
    """Two names that alternate with the view are weak evidence of two
    passes. Only report names seen together in separate passes in at
    least half the sampled pictures. No times or arm labels enter."""
    def __init__(self):
        self.pictures = 0
        self.counts = defaultdict(int)
        self.together = defaultdict(int)

    def add(self,values):
        self.pictures += 1
        by_target = defaultdict(list)
        for key in values:
            if isinstance(key,tuple):
                self.counts[key] += 1
                by_target[key[0]].append(key)
        for keys in by_target.values():
            for i,key in enumerate(keys):
                for other in keys[:i]:
                    self.together[tuple(sorted((key,other)))] += 1

    def shared(self):
        return sorted({key for pair,n in self.together.items() if 2*n>=self.pictures for key in pair})
