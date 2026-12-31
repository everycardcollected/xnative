"""Ranges, picture times and slow seconds for the gauntlet page."""
import bisect, itertools, math, random, statistics as st

# Student's t for a two-sided 95% range, by degrees of freedom.
T95 = (0, 12.706, 4.303, 3.182, 2.776, 2.571, 2.447, 2.365, 2.306, 2.262, 2.228)
DRAWS = 400


def bootstrap(w, rnd, tail=True):
    """Keep neighbours together. Draw whole half seconds with replacement, including a short last block."""
    blocks, order, ms, count = [], [], 0, 0
    for x in w:
        if tail: order.append((x, len(blocks)))
        ms += x; count += 1
        if ms >= 500: blocks.append((ms, count)); ms = count = 0
    if count: blocks.append((ms, count))
    order.sort(reverse=True)
    fps, low = [], []
    for _ in range(DRAWS):
        ids = rnd.choices(range(len(blocks)), k=len(blocks))
        t = n = 0
        for i in ids:
            a, b = blocks[i]; t += a; n += b
        fps.append(1000 * n / t)
        if not tail: continue
        # Read just the slow end of the sorted pictures, counting repeated blocks.
        copies = [0] * len(blocks)
        for i in ids: copies[i] += 1
        left = k = max(1, n // 100); t = 0
        for x, i in order:
            c = min(left, copies[i]); t += x * c; left -= c
            if not left: break
        low.append(1000 * k / t)
    return {"fps": fps, "low1": low} if tail else fps


def combine(rows):
    """Repeat the usual place weights and the slowest-place rule for each draw."""
    weight = sum(q for q, _ in rows)
    out = {}
    for key in ("fps", "shown", "low1"):
        if all(key in p["samples"] for _, p in rows):
            if key == "low1": out[key] = list(map(min, zip(*(p["samples"][key] for _, p in rows))))
            else: out[key] = [sum(x) / weight for x in zip(*([q * v for v in p["samples"][key]] for q, p in rows))]
    return out


def interval(rows, key="fps"):
    """Cover both estimates. Adding the two variances would count within-run noise twice."""
    x = [r[key] for r in rows]; m = st.fmean(x); df = len(x) - 1
    t = T95[df] if df < len(T95) else 1.96 + 2.38 / df + 3.1 / df ** 2
    width = t * st.stdev(x) / math.sqrt(len(x)) if df else 0
    a, b = m - width, m + width
    if all(key in r["samples"] for r in rows):
        draws = sorted(sum(v) / len(rows) for v in zip(*(r["samples"][key] for r in rows)))
        i = len(draws) // 40
        a, b = min(a, draws[i]), max(b, draws[-i-1])
    elif not df: return None
    return [max(0, round(a, 2)), round(b, 2)]


def verdict(a, b):
    """Only separate two estimates when both have repeats and their ranges are apart."""
    if not a or not b: return None
    d = round(st.fmean(b["each"]) - st.fmean(a["each"]), 2)
    left, right = (a, b) if d >= 0 else (b, a)
    if not left.get("range") or not right.get("range"):
        return {"fps": d, "limit": None, "close": True, "range": None}
    limit = round(left["range"][1] - left["fps"] + right["fps"] - right["range"][0], 2)
    repeat = min(len(a["each"]), len(b["each"])) > 1
    # The extremes of the two score ranges give the widest possible gap between them.
    band = [round(b["range"][i] - a["range"][1-i], 2) for i in (0, 1)]
    return {"fps": d, "limit": limit if repeat else None, "close": not repeat or left["range"][1] >= right["range"][0], "range": band}


def smoothness(timings):
    """Use the same complete half seconds as gauntlet.spans. A cut or a new run breaks a streak."""
    bins, longest, total = {}, 0, 0
    for runs in timings.values():
        for _, times in runs:
            count = ms = streak = 0
            for w in times:
                count += 1
                ms += w
                if ms < 500: continue
                fps = count * 1000 / ms
                streak = streak + ms if fps < 30 else 0
                longest = max(streak, longest)
                bins[int(fps)] = bins.get(int(fps), 0) + ms
                total += ms
                ms = count = 0
    return {"longest": round(longest / 1000, 3) if total else None,
            "shares": [[k, round(100 * v / total, 5)] for k, v in sorted(bins.items())]}


def spread(runs):
    """Two milliseconds per bin. The last one holds everything at or above 80 ms."""
    w = sorted(x for r in runs for x in r)
    if not w: return None
    counts = [0] * 41
    for x in w: counts[max(0, min(40, int(x / 2)))] += 1
    return {"counts": counts, "median": round(st.median(w), 2), "p95": round(w[math.ceil(.95 * len(w)) - 1], 2)}


def pictures(times, t):
    """Count the fraction of a picture at a window edge in proportion to its time there."""
    i = bisect.bisect_right(times, t) - 1
    return i if i + 1 == len(times) else i + (t - times[i]) / (times[i + 1] - times[i])


def second(times, t):
    return pictures(times, t + 1000) - pictures(times, t)


def same_second(runs, t):
    """Estimate the mean at this point in the route separately from the single slow reading."""
    rows = []; rnd = random.Random(74)
    for r in runs:
        if not r[0] <= t <= r[-1] - 1000: continue
        mid = pictures(r, t + 500)
        a, b = mid - pictures(r, t), pictures(r, t + 1000) - mid
        # Two half seconds have four possible ordered draws.
        rows.append({"fps": a+b, "samples": {"fps": rnd.choices([2*a, a+b, a+b, 2*b], k=DRAWS)}})
    return {"fps": round(st.fmean(r["fps"] for r in rows), 2), "range": interval(rows), "runs": len(rows)}


def moments(sides):
    """A one-second window can be slowest when either edge meets a picture boundary."""
    clocks = [{p: [list(itertools.accumulate(w, initial=start)) for start, w in runs] for p, runs in s.pop("timings").items()} for s in sides]
    for j, (side, places) in enumerate(zip(sides, clocks)):
        candidates = []
        for name, runs in places.items():
            for k, times in enumerate(runs, 1):
                for edge in times:
                    for t in (edge, edge - 1000):
                        if times[0] <= t <= times[-1] - 1000:
                            candidates.append((second(times, t), name, t, k))
        picked = {}; side["slow"] = []
        for fps, name, t, k in sorted(candidates):
            starts = picked.setdefault(name, [])
            if len(starts) == 2 or any(abs(t - a) < 1000 for a in starts): continue
            starts.append(t)
            others = []
            for i, runs in enumerate(clocks):
                if i == j: continue
                values = [second(r, t) for r in runs[name] if r[0] <= t <= r[-1] - 1000]
                others.append({"side": i, "slow": sum(x < 30 - 1e-9 for x in values), "runs": len(values)})
            side["slow"].append({"place": name, "run": k, "second": round(t / 1000, 4), "ms": round(1000 / fps, 2), "fps": round(fps, 2), "others": others, "same": same_second(places[name], t)})
            if len(side["slow"]) == 8: break
