#!/usr/bin/env python3
"""Walks back from each present of a wake trace (include/xn_waketrace.h) to what the frame really waited on.

  wake_report.py <file.bin> [--worst N] [--frame F] [--json]

Start at the present and go back in time on the thread that made it. While that thread ran, the time is its own. Where
it was blocked, jump to the thread that woke it, at that moment, and go on there. A fence leads to the GPU work it stood
behind; GPU work leads to the work before it on the same queue, or, when the GPU was idle, to our commit and the exec
thread. So every microsecond between two presents gets exactly one name, and only work on that chain can shorten the
frame.

  run      a thread used the CPU: it worked, or it was spinning
  off      it was not marked as waiting, yet used no CPU: a wait the trace does not know (see the header), or no free CPU.
           Recordings of version 1 have no CPU time: there all of this is called "run"
  wake     from the signal until the woken thread ran again: scheduling
  wait     blocked, and nothing says who ended it: a timeout, a sleep, pipelines, or a waker outside the trace
  gpu      the GPU ran this ticket           done     from the GPU's end until our completion code signalled
  start    from commit until the GPU began   lost     the ring no longer holds what happened then

"title+0x..." are return addresses in the title, innermost first: tools/title_dis.py reads them. "woken from" is the title
code that ended the wait. A thread is named by its start function where the name is proved.
"Recording" says how long the title's render thread waits for its five recording threads, and whether those
were all busy meanwhile. The walk names the chain; this counts the waits whether or not they are on it.
A page fault stops a title thread while one of our fault threads serves it: the walk goes through that thread.
Exit status: 0, or 2 for a file that cannot be used.
"""
import argparse, bisect, collections, json, statistics, struct, sys

EVENT = struct.Struct("<QQQQIBBHI4II")
HEAD, PART = {1: struct.Struct("<8sIIIIQQ"), 2: struct.Struct("<8sIIIIQQQ")}, {1: struct.Struct("<IIIIQQQQ4I32s"), 2: struct.Struct("<IIIIQQQQ4I32sIIQQ")}
WAIT, SIGNAL, PRESENT, COMMIT, GPU, DUE, FAULT = 1, 2, 3, 4, 5, 6, 7
UNTRUSTED = .05                     # share of the render thread's fence waits without a known release
CPU_NS, WRAP = 256, 1 << 32         # the unit of CPU time, and where it wraps: after 1,099 s
SLACK_NS = 100_000                  # clock and CPU time are read one after the other
KIND = [None, "event", "semaphore", "mutex", "thread end", "timer", "file", "SRW lock", "critical section", "condition variable",
        "_Mtx", "sleep", "frame in flight", "fence", "GPU ticket", "pipelines", "exec idle", "exec full",
        "memory gate", "memory lock", "busy page", "texture store lock", "texture store change", "texture upload", "page map", "fence watched with Sleep",
        "page fault"]                       # the last one is made here, from the FAULT events of our fault threads
FIRST_OURS, FENCE_POLL, PAGE_FAULT = 18, len(KIND) - 2, len(KIND) - 1   # from here on the waker is stamped but writes no SIGNAL event
KINDS_IN = {1: FIRST_OURS, 2: PAGE_FAULT}
TICKET_KINDS = (14, 17, 23)
# Return addresses of the title's calls to its wait function +0x1784d0: the render thread's two waits after it handed out
# the recording jobs, and a recording thread with nothing to do.
JOB, IDLE, NO_WORK, RECORDERS = 0x43c3d5d, 0x43c3da5, 0x43c421e, 5
# Start functions whose name is proved by its hash: tools/trace/title_threads.py --table.
NAMES = {
    0x23cefb0: 'Render',
    0x2481e90: 'RageGpuSubmit',
    0x3da3d60: 'RageNet Update',
    0x43c4140: 'Subrender',
}
Ev = collections.namedtuple("Ev", "t0 t1 obj wake who type kind flags aux site cpu poll", defaults=(None,))   # poll: (sleeps, value, how it ended, release)
Release = collections.namedtuple("Release", "t value ticket num")


class Bad(Exception):
    pass


class Thread:
    def __init__(self, num, tid, entry, name, written, open_wait, events):
        self.num, self.tid, self.entry, self.name, self.open = num, tid, entry, name, open_wait
        self.lost = written - len(events)
        self.known_from = min((e.t1 for e in events if e.type != GPU), default=0) if self.lost else 0
        self.waits, self.serves, self.brief, self.brief_ns, self.port = [e for e in events if e.type == WAIT], [], 0, 0, 0
        self.ct, self.cc, self.cpu_bad = [], [], 0
        self.dues = [e for e in events if e.type == DUE]
        self.signals = {(e.t0, e.obj): e.site for e in events if e.type == SIGNAL}
        self.index()

    def index(self):
        self.w1, self.d0 = [e.t1 for e in self.waits], [e.t0 for e in self.dues]

    def cpu_points(self, points):
        """points: (time, CPU time in the file's unit). Undoes the wrap. A gap that is too long, or CPU time that cannot be,
        starts a new block: (block, CPU ns)."""
        block = at = 0
        for i, (t, c) in enumerate(sorted(points)):
            if i:
                gap, d = t - self.ct[-1], (c - last) % WRAP
                if d > WRAP - SLACK_NS // CPU_NS:         # the two clocks were read in the other order
                    d = 0
                if gap >= WRAP * CPU_NS or d * CPU_NS > gap + SLACK_NS:
                    self.cpu_bad += gap < WRAP * CPU_NS
                    block, at = block + 1, 0
                else:
                    at += d * CPU_NS
            last = c
            self.ct.append(t)
            self.cc.append((block, at))

    def on_cpu(self, a, b):
        """(CPU ns in a..b, how far off that may be). None: not known at all."""
        lo = hi = 0
        i, known = max(0, bisect.bisect_right(self.ct, a) - 1), False
        while i + 1 < len(self.ct) and self.ct[i] < b:
            x, y, (b0, c0), (b1, c1) = self.ct[i], self.ct[i + 1], self.cc[i], self.cc[i + 1]
            part, i = min(y, b) - max(x, a), i + 1
            if part <= 0:
                continue
            if b0 != b1:
                hi += part
                continue
            known, d = True, min(c1 - c0, y - x)
            lo, hi = lo + max(0, d - (y - x - part)), hi + min(d, part)
        if not known:
            return None
        hi += max(0, self.ct[0] - a) + max(0, b - self.ct[-1])
        return min((lo + hi) / 2, b - a), (hi - lo) / 2

    @staticmethod
    def cell(e):
        return e.site[0] | e.site[1] << 32, e.site[2] | e.site[3] << 32

    def label(self):
        if self.entry:
            return f"title thread {self.tid} ({NAMES.get(self.entry) or 'title+0x%x' % self.entry})"
        return self.name or f"host thread #{self.num}"


class Trace:
    def __init__(self, data):
        if len(data) < HEAD[1].size:
            raise Bad("too short")
        magic, version, esize = struct.unpack_from("<8sII", data)
        if magic != b"XNWAKE1\0" or version not in HEAD or esize != EVENT.size:
            raise Bad("not a wake trace of a version this reader knows")
        head, part = HEAD[version], PART[version]
        if len(data) < head.size:
            raise Bad("too short")
        h = head.unpack_from(data)
        n, self.no_ring, self.t0, self.t1, self.version = h[3], h[4], h[5], h[6], version
        self.dropped = h[7] if version > 1 else 0
        at, self.threads, self.bad, served = head.size, {}, 0, []
        released = collections.defaultdict(list)
        self.gpu, self.commit, self.presents = {}, {}, []
        for _ in range(n):
            if at + part.size > len(data):
                raise Bad("cut short")
            p = part.unpack_from(data, at)
            at += part.size
            num, tid, entry, okind, written, kept, ot0, oobj = p[:8]
            if at + kept * EVENT.size > len(data):
                raise Bad("cut short")
            evs, points = [], []
            for f in EVENT.iter_unpack(memoryview(data)[at:at + kept * EVENT.size]):
                e = Ev(*f[:9], tuple(s for s in f[9:13] if s) if f[5] != DUE else f[9:13], f[13])
                if e.type == WAIT and e.kind == FENCE_POLL and version > 1:
                    e = e._replace(site=f[9:10], poll=(f[10], f[11] | f[12] << 32, "", None))
                elif e.type == DUE and version > 1 and (c := Thread.cell(e))[0]:
                    released[c[0]].append(Release(e.t0, c[1], e.obj, num))
                if e.t1 < e.t0 or not 1 <= e.type <= (6 if version == 1 else 7) or e.kind >= KINDS_IN[version]:
                    self.bad += 1
                    continue
                evs.append(e)
                if version > 1:
                    points.append((e.wake if e.type in (GPU, FAULT) else e.t1, e.cpu))
                    if e.type == WAIT and not e.flags & 2:
                        points.append((e.t0, (e.cpu - e.aux) % WRAP))
                if e.type == FAULT:
                    served.append((num, e))
                elif e.type == GPU:
                    self.gpu[e.obj] = e
                elif e.type == COMMIT:
                    self.commit[e.obj] = (e.t0, num)
                elif e.type == PRESENT:
                    self.presents.append((e.t0, num, e.obj, e.aux))
            at += kept * EVENT.size
            self.threads[num] = Thread(num, tid, entry, p[12].split(b"\0")[0].decode("utf-8", "replace"), written,
                                       (okind, ot0, oobj, tuple(s for s in p[8:12] if s)) if okind else None, evs)
            if version > 1:
                th = self.threads[num]
                th.port, open_cpu, th.brief, th.brief_ns = p[13:17]
                if okind and ot0 >= self.t0:
                    points.append((ot0, open_cpu))
                th.cpu_points(points)
        if at != len(data):
            raise Bad("longer than it says")
        ports = {t.port: t for t in self.threads.values() if t.port}
        self.lone_faults = 0                        # of threads that recorded nothing themselves
        for num, e in served:
            t = ports.get(e.aux)
            self.threads[num].serves.append((e.t0, e.t1, t.num if t else None))
            if t:
                t.waits.append(Ev(e.t0, e.t1, e.obj, e.t1, num, WAIT, PAGE_FAULT, 0, 0, (), 0))
            else:
                self.lone_faults += 1
        if served:
            for t in self.threads.values():
                t.waits.sort(key=lambda w: w.t1)
                t.serves.sort()
                t.index()
        self.match(released)
        self.presents.sort()
        self.by_queue = collections.defaultdict(list)
        for g in self.gpu.values():
            self.by_queue[g.aux].append((g.t1, g.obj))
        for v in self.by_queue.values():
            v.sort()

    def match(self, released):
        """Which signal ended each watch of a fence: the first one on that fence, from just before the first sleep to just
        after the last one, that reaches the value. After: a wait ends when its last sleep returned, and the title looks at
        the fence a moment later. But not past the thread's next wait, and a wait that was cut off never got that look. The title compares 56 bits: it goes on when bit 55 of (value - wanted) is clear."""
        self.polls = collections.Counter()
        for v in released.values():
            v.sort()
        for t in self.threads.values():
            for i, w in enumerate(t.waits):
                if not w.poll:
                    continue
                n, want, _, _ = w.poll
                v = released.get(w.obj, ()) if w.obj else ()
                end = w.t1 if w.flags & 4 else min([w.t1 + SLACK_NS] + [max(x.t0, w.t1) for x in t.waits[i + 1:i + 2]])
                k = bisect.bisect_left(v, (w.t0 - SLACK_NS,))
                r = next((r for r in v[k:] if r.t > end or not (r.value - want) >> 55 & 1), None)
                r = r if r and r.t <= end else None
                how = "matched" if r else "unknown" if not w.obj else "cut" if w.flags & 4 else "unmatched"
                self.polls[how] += 1
                t.waits[i] = w._replace(poll=(n, want, how, r))

    def edges(self):
        """Checks every waker against the signal it claims: (confirmed, not checkable, contradicted). Our own locks' wakers
        write no signal, so theirs are left out."""
        good = lost = wrong = 0
        for t in self.threads.values():
            for w in t.waits:
                if not w.who or w.kind >= FIRST_OURS:
                    continue
                s = self.threads.get(w.who)
                if s and (w.wake, w.obj) in s.signals:
                    good += 1
                elif not s or (s.lost and w.wake <= s.known_from):
                    lost += 1
                else:
                    wrong += 1
        return good, lost, wrong

    def walk(self, num, hi, lo):
        """[(from, to, what, who, detail, thread number)] from hi back to lo, without gaps or overlaps."""
        segs, t, limit = [], hi, {}

        def seg(frm, what, who, detail=""):
            nonlocal t
            frm = max(frm, lo)
            if frm < t:
                segs.append((frm, t, what, who, detail, num))
                t = frm

        def sites(e):
            return " < ".join(f"title+0x{s:x}" for s in e.site)

        def through_gpu(k):
            """From t back through GPU ticket k. The thread to go on with, or None when the trace does not hold it."""
            g = self.gpu.get(k)
            if not g or g.t0 >= t:
                return None
            seg(g.t1, "done", f"queue {g.aux}")
            while t > lo:
                seg(g.t0, "gpu", f"queue {g.aux}")
                c, q = self.commit.get(g.obj), self.by_queue[g.aux]
                i = bisect.bisect_right(q, (min(g.t0, t), 1 << 63)) - 1
                while i >= 0 and self.gpu[q[i][1]].t0 >= g.t0:
                    i -= 1
                if i >= 0 and (not c or q[i][0] > c[0]):       # it was queued behind the ticket before
                    g = self.gpu[q[i][1]]
                    seg(g.t1, "start", f"queue {g.aux}", "behind the ticket before")
                    continue
                if not c:
                    seg(lo, "lost", "", "a ticket's commit is not in the trace")
                    return num
                seg(c[0], "start", f"queue {g.aux}", "GPU idle until our commit")
                return c[1]
            return num

        while t > lo:
            th = self.threads.get(num)
            if not th:
                seg(lo, "lost", "", "a thread that is not in the trace")
                break
            who = th.label()
            i = min(bisect.bisect_right(th.w1, t), limit.get(num, 1 << 62)) - 1
            w = th.waits[i] if i >= 0 else None
            ran_from = w.t1 if w else lo
            j = bisect.bisect_right(th.d0, t) - 1
            if j >= 0 and th.d0[j] >= ran_from:
                g = self.gpu.get(th.dues[j].obj)
                if g and g.t1 <= t and (not w or g.wake > w.t1):
                    nxt = through_gpu(g.obj)
                    if nxt is not None:
                        num = nxt
                        continue
            if th.serves:                                      # a fault thread: before the fault it had nothing to do with this
                k = bisect.bisect_left(th.serves, (t,)) - 1
                sv = th.serves[k] if k >= 0 and th.serves[k][1] >= t else None
                if not sv and not (th.lost and t <= th.known_from):
                    seg(lo, "lost", who, "between two page faults")
                    break
                if sv and sv[0] >= ran_from:
                    seg(sv[0], "run", who, "serving a page fault")
                    if sv[2] is None:
                        seg(lo, "lost", "", "a page fault of a thread that is not in the trace")
                        break
                    num = sv[2]
                    continue
            if th.lost and ran_from < th.known_from:
                seg(th.known_from, "run", who)
                seg(lo, "lost", who, "older than its ring")
                break
            seg(ran_from, "run", who, "after " + KIND[w.kind] + (" " + sites(w) if w.site else "") if w else "")
            if not w or t <= lo:
                continue
            limit[num] = i
            if w.kind in TICKET_KINDS and not w.who:
                nxt = through_gpu(w.obj)
                if nxt is not None:
                    num = nxt
                    continue
            if w.poll:
                n, want, how, r = w.poll
                detail = f"fence {w.obj:#x} watched for {want}, {n} sleeps {sites(w)}" if w.obj else f"unknown fence watched for {want}, {n} sleeps {sites(w)}"
                if not r:                                      # not known what released it: not the GPU's time
                    seg(w.t0, "wait", who, detail + {"unknown": "", "cut": ", cut off by the end", "unmatched": ", no signal in the trace released it"}[how])
                    continue
                g = self.gpu.get(r.ticket)
                if r.ticket and not (g and g.t1 <= r.t and g.t0 < min(t, max(r.t, w.t0))):
                    seg(w.t0, "wait", who, detail + f", released behind ticket {r.ticket}, which is not in the trace")
                    continue
                # r.t may lie just after w.t1, where we already are: seg never goes forward, so nothing counts twice.
                seg(max(r.t, w.t0), "wake", who, detail + (f", released behind ticket {r.ticket}" if r.ticket else ", released by a CPU signal"))
                if r.t > w.t0:                                 # else it was released before the first sleep: never held up
                    num = r.num
                    if r.ticket:
                        num = through_gpu(r.ticket)
                continue
            detail = KIND[w.kind] + (f" {w.obj} ms" if w.kind == 11 else f" at 0x{w.obj:x}" if w.kind == PAGE_FAULT else "") + (" " + sites(w) if w.site else "")
            if w.aux * CPU_NS > (w.t1 - w.t0) / 10:
                detail += f", {w.aux * CPU_NS / 1e6:.2f} ms of it spinning"
            if not w.who:
                seg(w.t0, "wait", who, detail + (", timed out" if w.flags & 1 else ""))
            elif w.wake <= w.t0:                               # signalled before it slept: it was never held up
                seg(w.t0, "run", who, detail)
            else:
                by = self.threads.get(w.who)
                if not by or (not by.entry and not by.dues and not by.serves and all(x.kind >= FIRST_OURS for x in by.waits)):   # one of ours that records nothing else
                    seg(w.t0, "wait", who, detail + ", ended by " + (by.label() if by else f"thread #{w.who}, not in the trace"))
                else:
                    from_ = by.signals.get((w.wake, w.obj))
                    seg(w.wake, "wake", who, detail + (", woken from " + " < ".join(f"title+0x{s:x}" for s in from_) if from_ else ""))
                    num = w.who
        return segs

    def frames(self):
        return [(b[2], b[3], a[0], b[0], b[1]) for a, b in zip(self.presents, self.presents[1:])]

    def recording(self):
        """Per frame, the render thread's two waits, how much of them all recording threads were busy, and the longest
        stretch one of them worked without going idle: no job in that frame was longer. None: the trace has no such wait."""
        def spans(t, sites):                       # merged [(from, to, site)]; a wait that had not ended counts to the end
            v = [(w.t0, w.t1, s) for w in t.waits for s in sites if s in w.site]
            if t.open:
                v += [(max(t.open[1], self.t0), self.t1, s) for s in sites if s in t.open[3]]
            return sorted(v)
        rec = {t.num: v for t in self.threads.values() if (v := spans(t, (NO_WORK,)))}
        rend = {t.num: v for t in self.threads.values() if (v := spans(t, (JOB, IDLE)))}
        if not rec and not rend:
            return None
        known = max([self.threads[n].known_from for n in (*rec, *rend)], default=0)
        waits, rows = sorted(x for v in rend.values() for x in v), []
        ends = {n: [x[1] for x in v] for n, v in rec.items()}
        for f, f3d, a, b, _ in self.frames():
            if a < known:
                continue
            job = idle = busy = 0
            longest = 0
            for x, y, s in waits:
                x, y = max(x, a), min(y, b)
                if x >= y:
                    continue
                job, idle = job + (y - x) * (s == JOB), idle + (y - x) * (s == IDLE)
                cut = []                           # when at least one recording thread had no work
                for n, v in rec.items():
                    for p, q, _ in v[bisect.bisect_right(ends[n], x):]:
                        if p >= y:
                            break
                        cut.append((max(p, x), min(q, y)))
                    longest = max(longest, self.stretch(v, ends[n], x, y))
                free, at = 0, x
                for p, q in sorted(cut):
                    free += max(0, q - max(p, at))
                    at = max(at, q)
                busy += y - x - free
            rows.append({"f": f, "f3d": f3d, "ms": (b - a) / 1e6, "job_ms": job / 1e6, "idle_ms": idle / 1e6, "both_ms": (job + idle) / 1e6,
                         "all_busy_ms": busy / 1e6 if len(rec) == RECORDERS else None, "longest_work_ms": longest / 1e6})
        r = {"recording_threads": len(rec), "render_threads": len(rend), "frames": len(rows), "frames_skipped": len(self.frames()) - len(rows)}
        if not rows:
            return r | {"verdict": "no answer: no frame with a whole record"}
        slow = sorted(rows, key=lambda x: -x["ms"])[:max(1, round(len(rows) / 20))]
        keys = [k for k in ("job_ms", "idle_ms", "both_ms", "all_busy_ms") if rows[0][k] is not None]
        r["mean"] = {k: round(statistics.fmean(x[k] for x in rows), 3) for k in keys}
        r["slowest_5pct"] = {k: round(statistics.fmean(x[k] for x in slow), 3) for k in keys}
        r["max"] = {k: round(max(x[k] for x in rows), 3) for k in keys}
        both, n = r["slowest_5pct"]["both_ms"], len(slow)
        share = r["slowest_5pct"].get("all_busy_ms", 0) / both if both else 0
        r["slow_all_busy_share"], r["slow_frames"] = round(share, 3), n
        r["slow_frames_with_a_long_stretch"] = sum(x["longest_work_ms"] >= x["both_ms"] > 0 for x in slow)
        r["per_frame"] = [{k: round(v, 3) if isinstance(v, float) else v for k, v in x.items()} for x in rows]
        if len(rec) != RECORDERS:
            r["verdict"] = f"no answer: {len(rec)} recording threads seen, not {RECORDERS}"
        elif both < 1:
            r["verdict"] = "stop: under 1 ms in the slowest 5% of frames"
        elif share < 0.5:
            r["verdict"] = "stop: for most of the wait a recording thread had no work"
        elif both <= 3:
            r["verdict"] = "between the limits (1 and 3 ms)"
        elif r["slow_frames_with_a_long_stretch"] * 2 > n:
            r["verdict"] = "over 3 ms and busy, but one thread worked as long as the wait: perhaps one long job (jobs run back to back look the same)"
        else:
            r["verdict"] = "worth a design: over 3 ms, all five busy, no single job that long"
        if len(rows) < 200:
            r["verdict"] += f" ({len(rows)} frames: too few for a slowest 5%)"
        return r

    @staticmethod
    def stretch(idle, ends, x, y):
        """The longest time between two idle waits that touches x..y. Before the first and after the last: as far as known."""
        i, best = bisect.bisect_right(ends, x), 0
        prev = ends[i - 1] if i else idle[0][0] if idle[0][0] < x else x
        for p, q, _ in idle[i:]:
            best = max(best, p - prev)
            prev = q
            if p >= y:
                return best
        return max(best, y - prev)


def trust(tr):
    """Can the render thread's fence waits be read? By thread: those named Render, else the ones that present."""
    presents = {p[1] for p in tr.presents}
    who = [t for t in tr.threads.values() if NAMES.get(t.entry) == "Render"] or [t for t in tr.threads.values() if t.num in presents]
    how = collections.Counter(w.poll[2] for t in who for w in t.waits if w.poll)
    n, bad = sum(how.values()), how["unknown"] + how["unmatched"]
    r = {"threads": [t.label() for t in who], "fence_waits": n, "without_release": bad, "limit": UNTRUSTED}
    if n:
        r["share"], r["trusted"] = round(bad / n, 4), bad / n <= UNTRUSTED
    return r


def report(tr, worst=5, only=None):
    good, lost, wrong = tr.edges()
    r = {"ms": round((tr.t1 - tr.t0) / 1e6, 1), "threads": len(tr.threads), "version": tr.version, "threads_without_ring": tr.no_ring, "events_dropped": tr.dropped, "bad_events": tr.bad,
         "brief_waits": sum(t.brief for t in tr.threads.values()), "brief_ms": round(sum(t.brief_ns for t in tr.threads.values()) / 1e6, 3),
         "lost_events": sum(t.lost for t in tr.threads.values()), "wakers": {"confirmed": good, "not_checkable": lost, "contradicted": wrong},
         "fence_watches": {k: tr.polls[k] for k in ("matched", "unmatched", "unknown", "cut")}, "trust": trust(tr), "frames": [], "warnings": []}
    full = sorted((t for t in tr.threads.values() if t.lost), key=lambda t: -t.lost)
    if full:
        r["warnings"].append(f"{r['lost_events']} events lost, a ring was full: " + ", ".join(f"{t.label()} {t.lost}" for t in full[:5]))
    if tr.no_ring or tr.dropped:
        r["warnings"].append(f"{tr.no_ring} threads got no ring" + (f": {tr.dropped} events dropped" if tr.dropped else ""))
    if tr.bad:
        r["warnings"].append(f"{tr.bad} events were damaged and left out")
    if n := sum(t.cpu_bad for t in tr.threads.values()):
        r["warnings"].append(f"{n} CPU times cannot be right and were not used")
    if tr.polls["unmatched"]:
        r["warnings"].append(f"{tr.polls['unmatched']} watches of a fence ended without a signal in the trace: not counted as GPU time")
    if tr.lone_faults:
        r["warnings"].append(f"{tr.lone_faults} page faults of threads that are not in the trace")
    fr = tr.frames()
    if not fr:
        r["warnings"].append("no two presents: nothing to walk")
        return r
    med = statistics.median(b - a for _, _, a, b, _ in fr)
    r["median_ms"] = round(med / 1e6, 3)
    sums = {"typical": collections.Counter(), "slow": collections.Counter()}
    count = collections.Counter()
    unsure, total = 0, sum(b - a for _, _, a, b, _ in fr)
    for f, f3d, a, b, num in fr:
        segs = tr.walk(num, b, a)
        kind = "slow" if b - a > 1.25 * med else "typical" if b - a < 1.1 * med else None
        if kind:
            count[kind] += 1
        off = {}
        for i, (x, y, what, who, _, th) in enumerate(segs):
            c = tr.threads[th].on_cpu(x, y) if what == "run" and tr.version > 1 and th in tr.threads else None
            if c:
                off[i], unsure = y - x - c[0], unsure + c[1]
            if kind:
                sums[kind][(what, who)] += y - x - off.get(i, 0)
                if off.get(i):
                    sums[kind][("off", who)] += off[i]
        r["frames"].append({"f": f, "f3d": f3d, "ms": round((b - a) / 1e6, 3), "chain":
                            [{"ms": round((y - x) / 1e6, 3), "end_ms": round((y - a) / 1e6, 3), "what": what, "who": who, "detail": d}
                             | ({"off_ms": round(off[i] / 1e6, 3)} if i in off else {}) for i, (x, y, what, who, d, _) in enumerate(segs)]})
    r["typical_frames"], r["slow_frames"] = count["typical"], count["slow"]
    per = lambda k, key: sums[k][key] / count[k] / 1e6 if count[k] else 0.0
    r["table"] = sorted(({"what": k[0], "who": k[1], "typical_ms": round(per("typical", k), 3), "slow_ms": round(per("slow", k), 3)}
                         for k in sums["typical"] | sums["slow"]), key=lambda x: -max(x["typical_ms"], x["slow_ms"]))
    lost_share = sum(c["ms"] for x in r["frames"] for c in x["chain"] if c["what"] == "lost") / max(sum(x["ms"] for x in r["frames"]), 1e-9)
    if lost_share > 0.02:
        r["warnings"].append(f"{lost_share:.0%} of the time is lost: record fewer presents")
    if wrong:
        r["warnings"].append(f"{wrong} wakers contradict the signals: do not trust the chains")
    if unsure > .1 * total:
        r["warnings"].append(f"run and off are unsure by {unsure / total:.0%} of the frame time")
    r["frames"] = [x for x in r["frames"] if x["f"] == only] if only is not None else sorted(r["frames"], key=lambda x: -x["ms"])[:worst]
    r["recording"] = tr.recording()
    return r


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("file")
    ap.add_argument("--worst", type=int, default=5)
    ap.add_argument("--frame", type=int)
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()
    try:
        with open(a.file, "rb") as fh:
            r = report(Trace(fh.read()), a.worst, a.frame)
    except (Bad, OSError) as e:
        print(f"{a.file}: {e}", file=sys.stderr)
        return 2
    if a.json:
        print(json.dumps(r, indent=1))
        return 0
    k = r["wakers"]
    print(f"{r['ms']} ms, {r['threads']} threads, {r['lost_events']} events lost; wakers: {k['confirmed']} confirmed, "
          f"{k['not_checkable']} not checkable, {k['contradicted']} contradicted")
    for w in r["warnings"]:
        print("WARNING:", w)
    if r["version"] < 2:
        print("an old recording without CPU time: \"run\" includes every wait that is not marked")
    if any(r["fence_watches"].values()):
        print("fences watched with Sleep: " + ", ".join(f"{n} {k}" for k, n in r["fence_watches"].items()))
    q = r["trust"]
    who = ", ".join(q["threads"]) or "no render or presenting thread in the trace"
    if not q["fence_waits"]:
        print(f"Render thread ({who}): no fence waits recorded, so nothing can be said about them")
    else:
        print(f"Render thread ({who}): {q['without_release']} of {q['fence_waits']} fence waits ({q['share']:.1%}) unknown or without a signal; limit {q['limit']:.0%}")
        if not q["trusted"]:
            print("THE CONCLUSION CANNOT BE TRUSTED: too many of the render thread's fence waits have no known release")
    if r["brief_waits"]:
        print(f"{r['brief_waits']} waits of ours under 5 us are only counted: {r['brief_ms']} ms over all threads")
    if "table" not in r:
        return 0
    print(f"\nmedian frame {r['median_ms']} ms. On the chain, ms per frame, in {r['typical_frames']} typical frames (under 1.1 x) and {r['slow_frames']} slow ones (over 1.25 x):")
    print(f"  {'typical':>8} {'slow':>8} {'extra':>8}")
    for x in r["table"][:25]:
        print(f"  {x['typical_ms']:>8.2f} {x['slow_ms']:>8.2f} {x['slow_ms'] - x['typical_ms'] if r['slow_frames'] and r['typical_frames'] else 0:>+8.2f}  {x['what']:<5} {x['who']}")
    for f in r["frames"]:
        print(f"\nframe f={f['f']} f3d={f['f3d']}: {f['ms']} ms, back from the present")
        small = 0.0
        for c in f["chain"]:
            if c["ms"] < 0.05:
                small += c["ms"]
                continue
            print(f"  {c['end_ms']:>8.2f}  {c['ms']:>7.2f} ms  {c['what']:<5} {c['who']}{f"  ({c['off_ms']:.2f} ms off)" if c.get('off_ms', 0) >= .05 else ''}{'  [' + c['detail'] + ']' if c['detail'] else ''}")
        if small:
            print(f"            {small:>7.2f} ms  in pieces under 0.05 ms")
    q = r["recording"]
    if not q:
        print(f"\nRecording: no wait at title+0x{JOB:x}, +0x{IDLE:x} or +0x{NO_WORK:x} in this trace")
        return 0
    print(f"\nRecording: {q['recording_threads']} recording threads, {q['frames']} frames, {q['frames_skipped']} skipped as incomplete; ms per frame")
    if "mean" in q:
        print(f"  {'':<34} {'mean':>7} {'slow 5%':>8} {'max':>7}")
        for key, name in (("job_ms", f"job not finished (+0x{JOB:x})"), ("idle_ms", f"threads not idle (+0x{IDLE:x})"), ("both_ms", "both"), ("all_busy_ms", "of both, all five busy")):
            if key in q["mean"]:
                print(f"  {name:<34} {q['mean'][key]:>7.2f} {q['slowest_5pct'][key]:>8.2f} {q['max'][key]:>7.2f}")
        print(f"  slow frames where one thread worked as long as the wait: {q['slow_frames_with_a_long_stretch']} of {q['slow_frames']}")
    print("  " + q["verdict"])
    return 0


if __name__ == "__main__":
    sys.exit(main())
