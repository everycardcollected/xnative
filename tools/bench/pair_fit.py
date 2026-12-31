"""Fixed effects for matched turns. No assumption that frames are independent."""
from collections import defaultdict
from functools import lru_cache
from itertools import combinations
import math
import statistics

try:
    from math import sumprod as dot
except ImportError:
    def dot(a, b):
        return sum(x*y for x,y in zip(a,b))


@lru_cache(None)
def critical(df, family):
    """Two-sided Student t, with a Bonferroni bound for the whole family.

    Substitute t = sqrt(df) tan(angle) in the density. The remaining
    integral of cos(angle) ** (df-1) reduces by two powers at a time.
    """
    def integral(angle):
        c, s = math.cos(angle), math.sin(angle)
        v = s if df % 2 == 0 else angle
        for n in range(2 + (df+1)%2, df, 2):
            v = (s*c**(n-1) + (n-1)*v)/n
        return v

    low, high = 0., math.pi/2
    target = (1 - .05/family)*integral(high)
    for _ in range(48):
        mid = (low+high)/2
        if integral(mid) < target:
            low = mid
        else:
            high = mid
    return math.sqrt(df)*math.tan(high)


def inverse(matrix):
    """Small symmetric normal equations, at most 15 columns."""
    n = len(matrix)
    a = [list(row) + [float(i == j) for j in range(n)] for i,row in enumerate(matrix)]
    for j in range(n):
        i = max(range(j,n), key=lambda k: abs(a[k][j]))
        a[j], a[i] = a[i], a[j]
        pivot = a[j][j]
        if abs(pivot) < 1e-8:
            raise ValueError('columns cannot be separated with these groups')
        a[j] = [x/pivot for x in a[j]]
        for i,row in enumerate(a):
            if i != j and row[j]:
                a[i] = [x-row[j]*y for x,y in zip(row,a[j])]
    return [row[n:] for row in a]


def center(rows):
    means = list(map(statistics.fmean, zip(*rows)))
    return [[x-m for x,m in zip(row,means)] for row in rows]


class Fit:
    """Prepare once, then apply exactly the same fit to every time column.

    blocks[g] contains one or more sets of road positions. Each set has
    its own intercept, so subtracting its mean removes place as well.
    Delete a whole randomized block at a time for the cluster jackknife.
    """
    def __init__(self, blocks, minimum=6):
        self.parts = []
        design, spans = [], []
        for block in blocks:
            start = len(design)
            for rows in block:
                self.parts.append(slice(len(design), len(design)+len(rows)))
                design.extend(center(rows))
            spans.append(slice(start, len(design)))
        self.groups = len(spans)
        if self.groups < minimum:
            raise ValueError(f'need at least {minimum} matched groups')
        cols = list(zip(*design))
        n = len(design) - len(self.parts)
        if not cols or n <= len(cols):
            raise ValueError('too few matched positions')
        self.adjust = n/(n-len(cols))
        normal = [[dot(x,y) for y in cols] for x in cols]
        inv = inverse(normal)
        self.weights = [[dot(row,x) for x in design] for row in inv]
        self.design = design
        self.delete = []
        for span in spans:
            sub = [x[span] for x in cols]
            leave = inverse([[v-dot(x,y) for v,y in zip(row,sub)] for row,x in zip(normal,sub)])
            self.delete.append((span, [[dot(row,x) for x in design[span]] for row in leave]))
        self.df = []
        for w in self.weights:
            # A few almost empty groups should not buy a large t denominator.
            power = [dot(w[s],w[s]) for s in spans]
            effective = sum(power)**2 / dot(power,power)
            if effective < 4 - 1e-8:
                raise ValueError('too few groups carry one of the effects')
            self.df.append(int(effective+1e-8)-1)

    def estimate(self, values, family):
        """Return change, wider half range, cluster error and shuffle error."""
        if len(values) != len(self.design):
            raise ValueError('mismatched outcomes')
        beta = [dot(w,values) for w in self.weights]
        error = [y-dot(row,beta) for row,y in zip(self.design,values)]
        variances = []
        for s in self.parts:
            mean = statistics.fmean(error[s])
            e = [x-mean for x in error[s]]
            error[s] = e
            variances.append(dot(e,e)/(len(e)-1))
        # Exact variance over all within-set label permutations of residuals.
        # Centered weights sum to zero. Sampling without replacement gives
        # sum(w*w) times the sample variance in that set. Pay for fitted slopes.
        shifts = [[dot(w,error[s]) for w in weights] for s,weights in self.delete]
        answer = []
        for b,w,df,delta in zip(beta,self.weights,self.df,zip(*shifts)):
            perm = math.sqrt(self.adjust*sum(v*dot(w[s],w[s]) for s,v in zip(self.parts,variances)))
            mean = statistics.fmean(delta)
            jack = math.sqrt((self.groups-1)/self.groups * sum((x-mean)**2 for x in delta))
            half = max(1e-10, critical(df,family)*max(jack,perm))
            answer.append((b,half,jack,perm))
        return answer


def main_fit(groups):
    return Fit([[[x for _,x,_,_ in group]] for group in groups])


def joints(groups,n):
    """Reversing every sign cancels all two-way effects in a difference.
    In twice the sum their coefficients are differences of differences.
    With four drives we can difference the sums at the same turn. Otherwise
    use the random order within short stretches, a noisier comparison.
    """
    pairs = list(combinations(range(n),2))
    repeated = defaultdict(dict)
    for group in groups:
        for (place,d,start,k),x,_,v in group:
            repeated[place,d//4,start].setdefault(d%4,{})[k] = ([x[a]*x[b] for a,b in pairs],v['wall'])
    blocks,values = [],[]
    for drives in repeated.values():
        left,right = drives.get(0,{}),drives.get(2,{})
        common = sorted(left.keys() & right.keys())
        if len(common) >= 2:
            blocks.append([[[u-v for u,v in zip(left[k][0],right[k][0])] for k in common]])
            values.extend(left[k][1]-right[k][1] for k in common)
    if len(blocks) >= 5:
        try:
            return Fit(blocks,minimum=5),values,'same turn over four drives'
        except ValueError:
            # Choose the fallback on the design alone, before seeing a result.
            pass
    blocks,values = [],[]
    for group in groups:
        parts = defaultdict(list)
        for (_,_,_,k),x,_,totals in group:
            parts[k//4].append(([x[a]*x[b] for a,b in pairs],totals['wall']))
        block = []
        for rows in parts.values():
            if len(rows) > 1:
                block.append([row for row,_ in rows])
                values.extend(v for _,v in rows)
        if block:
            blocks.append(block)
    return Fit(blocks),values,'nearby randomized positions'
