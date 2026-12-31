#!/usr/bin/env python3
"""Where a frame's time goes, from any recording, in columns that add up to the frame.

  xn_frame.py 1227-010013                          a play session: its slowest fifth against its ordinary frames
  xn_frame.py 1227-010013 --speed 5-               only while moving at 5 m/s or more
  xn_frame.py 1227-010013 --at 12:30-14:00         minutes:seconds since the recording began; with hours (01:12:30-01:14:00) the Mac's clock
  xn_frame.py yard-19-1 --label '^1407.drive$'     a flight: from the label NAME to NAME-end or NAME.end
  xn_frame.py yard-19-1 --label ... --vs yard-17-1       the same frames of two versions
  xn_frame.py yard-19-1 --label ... --vs winmac/yard-wm-1    ours against WinMac
  xn_frame.py 1227-010013 --list 20                the longest frames: when, where, and what they have in common with a known cause
  xn_frame.py 1227-010013 --frame 41230            one frame, step by step (the number of --list, column f of frames.tsv)

Also: --over 50 (slow = over 50 ms, instead of the slowest fifth), --slow 10 (slow = the slowest 10%), --near X,Y,METRES, --rows N, --steps (compute encoders
of WinMac and ours are cut differently: also list them one by one), --json FILE.

How it counts. A GPU frame runs from the start of one upscaler pass to the start of the next: there is exactly one in every picture, and nothing else straddles it.
CUT="number" in this file cuts at the first pass of each frame number instead; without an upscaler pass that is done by itself. It is worse: the ray pass of
the second queue sits right at that border, so one frame in seven holds two of them and one holds none, and ray structures look like the cause of slow frames.
Every moment of it goes to the passes the GPU was running then, shared equally where several overlap, or to one kind of nothing:
  between passes      a command buffer was running, no pass for under 0.3 ms: encoder changes and waits inside our own work
  unstamped before X  the same for 0.3 ms or more. Our start stamp of X came late: count it to X
  not started         the next command buffer was handed over, the GPU had not begun it: it waits for a fence, a page edit or another queue
  encoding            the next command buffer was still being written by our encoding thread
  nothing to encode   our encoding thread had nothing for it yet: the game, or our queue in front of the encoder, was late
Only frames with pass stamps can be split like this (a play session stamps 4 of 60). For every other frame the tool still knows how long the GPU ran.
The last lines say what is left unexplained. Reads only files.
"""
import argparse, bisect, functools, json, math, os, re, statistics as st, subprocess, sys, time
from collections import Counter, defaultdict
from pathlib import Path

HERE = Path(__file__).resolve()
ROOT = Path(subprocess.check_output(["git", "-C", str(HERE.parent), "rev-parse", "--path-format=absolute", "--git-common-dir"], text=True).strip()).parent   # the main checkout, also from a worktree
RUNS, BLOBS = ROOT / "runs", ROOT / "runs/ideas/shader/blobs"
BETWEEN, NOT_STARTED, ENCODING, NO_WORK = "between passes", "not started", "encoding", "nothing to encode"
UNSTAMPED, LATE_S = "unstamped before ", 0.0003
NOTHING = (NOT_STARTED, ENCODING, NO_WORK)
SIZES = {"1120x630": "1120x624", "960x540": "960x544"}      # WinMac's height, and ours without the padding


# Names

@functools.lru_cache(None)
def shader_name(h):
    """The game's own name of a shader, from the kept copy of its container."""
    if not h or not int(h, 16): return ""
    for end in ("c", "p", "g"):
        try: text = (BLOBS / f"{h}.{end}.bin").read_bytes()
        except OSError: continue
        m = re.search(rb"\b[CPVMAGHD]S_([A-Za-z0-9_]{3,})", text)
        if m: return re.sub(r"_[0-9a-f]{8}(_Wrapped)?$", "", m[1].decode()).removesuffix("_Wrapped")
    return ""


def name_pass(kind, w, h, colours, depth, pipes, geom, ps, cs):
    """The same in every version and in WinMac: kind, size, number of colours, and the shader where one names the pass."""
    if kind == "compute": return f"compute {cs[:8]}" if int(cs or "0", 16) else "compute (ours)"
    if kind in ("render", "clear"):
        size = SIZES.get(f"{w}x{h}", f"{w}x{h}")
        if kind == "render" and colours >= 4 and depth and int(w) >= 900: return f"render {size} main scene"      # ours 4 colours, WinMac 6
        what = f"{colours} colour{'s' * (colours != 1)}{'+depth' if depth else ''}" if colours else "depth only"
        one = f" {ps[:8] if int(ps or '0', 16) else geom[:8]}" if kind == "render" and pipes == 1 and int(geom or "0", 16) else ""
        return f"{kind} {size} {what}{one}"
    return kind


# work of WinMac's own that carries a tag in place of a pipeline
WINMAC_OWN = {"0": "blit", "acce10": "rt", "4f7000": "mfx", "4f7100": "mfx (spatial)", "4f7200": "mfx (made-up frames)", "4f7300": "ours: present", "dec0d0": "jobs", "c0b1e0": "rt", "51e3e0": "compute (views)"}


class Pass:
    __slots__ = "name t0 t1 calls groups gpu_sized pipes ticket index hashes geom_end enc_us barriers uses".split()
    def __init__(s, **k):
        for n in s.__slots__: setattr(s, n, k.get(n))


class Ticket:
    __slots__ = "id frame queue commit start end lost n passes enc arrived began asleep fresh".split()
    def __init__(s, id, frame, queue=0, commit=None, start=None, end=None, n=0, lost=0):
        s.id, s.frame, s.queue, s.commit, s.start, s.end, s.n, s.lost = id, frame, queue, commit, start, end, n, lost
        s.fresh = True
        s.passes, s.enc, s.arrived, s.began, s.asleep = [], None, None, None, None


# Reading

def find_run(tag):
    if tag.startswith("winmac/"): return RUNS / tag, True
    for p in (Path(tag), RUNS / "play" / tag, RUNS / "bench" / tag, RUNS / tag):
        if (p / "passes.tsv").exists() or (p / "frames.tsv").exists(): return p, False
        if (p / "stages.tsv").exists(): return p, True
    sys.exit(f"{tag}: no recording under runs/play, runs/bench or runs/winmac")


def grep(what, path):
    return subprocess.run(["/usr/bin/grep", "-aF", what, str(path)], capture_output=True, text=True, errors="replace").stdout


def windows(labels, last):
    """NAME -> (first, end) for every label with an end label; a label without one runs to the next label."""
    out, names = {}, dict(labels)
    for i, (n, at) in enumerate(labels):
        if n.endswith(("-end", ".end")): continue
        end = names.get(n + "-end", names.get(n + ".end"))
        if end is None: end = labels[i + 1][1] if i + 1 < len(labels) else last
        out[n] = (at, end)
    return out


class Run:
    """One recording. frames: row dicts by 3D frame number; tickets of traced frames; spans: every GPU command buffer."""
    def __init__(self, tag):
        self.tag, (self.dir, self.winmac) = tag, find_run(tag)
        self.rows, self.time, self.place, self.labels, self.threads = {}, {}, [], [], {}
        self.has_threads = self.held_all = False; self.full, self.held, self.names = {}, defaultdict(Counter), {}
        self.forget()
        self.notes, self.clock = [], None
        (self.read_winmac if self.winmac else self.read_frames)()

    def forget(self): self.tickets, self.others, self.busy, self.spans, self.blind, self.bad = {}, [], [], [], [], 0

    # ours: the cheap files first, then only the part of passes.tsv that is asked for
    def read_frames(self):
        with open(self.dir / "frames.tsv", errors="replace") as f:
            head = f.readline().rstrip("\n").split("\t")
            rows = [c for l in f if len(c := l.rstrip("\n").split("\t")) == len(head)]
        self.head = head
        trace, self.size = self.dir / "passes.tsv", 0
        if not trace.exists(): sys.exit(f"{self.tag}: no passes.tsv; start the flight with XNATIVE_PASS_TRACE")
        self.size = trace.stat().st_size
        tail = {}
        with open(trace, "rb") as f:
            f.seek(max(0, self.size - 2_000_000))
            for l in f.read().split(b"\n")[1:-1]:
                if l[:2] == b"F\t" and len(c := l.split(b"\t")) > 4: tail[int(c[1])] = (int(c[2]), float(c[4]))
        jf, jd, jw = head.index("f"), head.index("d"), head.index("wall_ms")
        at = next((i for i in range(len(rows) - 1, -1, -1) if int(rows[i][jf]) in tail), None)
        if at is None: sys.exit(f"{self.tag}: frames.tsv and passes.tsv have no frame in common")
        n, t = tail[int(rows[at][jf])]
        n -= 1                                               # a present counts its frame as done: the command buffers of that frame carry one less
        self.anchor = (n, t)
        for c in reversed(rows[:at + 1]):
            if float(c[jd]) >= 50:
                self.rows[n], self.time[n] = c, t          # t: when this frame was presented
                n -= 1
            t -= float(c[jw]) / 1000
        self.t0 = t
        self.jwall = jw
        self.clock = self.wall_clock(trace)
        text = grep("[PLACE] f3d=", self.dir / "log.txt")
        self.place = [(int(a), float(x), float(y)) for a, x, y in re.findall(r"\[PLACE\] f3d=(\d+) player=([-\d.]+),([-\d.]+)", text)]
        text = grep("[CONTROL]", self.dir / "log.txt")
        self.labels = [(b, int(a)) for a, b in re.findall(r"\[CONTROL\] f3d=(\d+) line=\d+ label (\S+)", text)]

    def wall_clock(self, trace):
        """Uptime to clock: the file was last written when its last frame was. A copy has another date, so the name of the session must agree."""
        off = trace.stat().st_mtime - self.anchor[1]
        m = re.search(r"/runs/play/(\d\d)(\d\d)-(\d\d)(\d\d)(\d\d)/", (self.dir / "log.txt").open(errors="replace").read(20000)) if (self.dir / "log.txt").exists() else None
        if m:
            y = time.localtime(trace.stat().st_mtime).tm_year
            began = time.mktime((y, *map(int, m.groups()), 0, 0, -1))
            if not -5 < self.t0 + off - began < 600: return None
        return off

    def speed(self):
        """3D frame -> (metres a second, x, y), from the game's own position about once a second."""
        out = {}
        for (a, x, y), (b, u, v) in zip(self.place, self.place[1:]):
            if a not in self.time or b not in self.time or not 0 < (dt := self.time[b] - self.time[a]) < 5: continue
            s = math.dist((x, y), (u, v)) / dt
            if s > 90: continue                              # a jump to another place
            for n in range(a, b): out[n] = (s, x, y)
        return out

    def read_trace(self, keep):
        """The stamps of these 3D frames. The recordings are in the order of time: only the parts that hold the frames are read."""
        spans = []
        for n in sorted(keep):
            if spans and n - spans[-1][1] < 300: spans[-1][1] = n
            else: spans.append([n, n])
        for a, b in spans: (self.read_stages if self.winmac else self.read_part)(a, b)
        if self.winmac:
            for t in self.tickets.values(): t.start, t.end, t.n = min(p.t0 for p in t.passes), max(p.t1 for p in t.passes), len(t.passes)
            self.busy = sorted((t.start, t.end) for t in self.tickets.values()); self.blind = []; self.clock_err = 0.0
            return
        self.match_clocks()
        self.blind = sorted((s, e) for s, e, w in self.spans if isinstance(w, int) and w not in self.tickets)
        self.others = sorted({(s, e, w) for s, e, w in self.spans if not isinstance(w, int)})
        self.busy = sorted({(s, e) for s, e, w in self.spans})

    def read_part(self, first, last):
        want = lambda n: self.time.get(n) or self.time[min(self.time, key=lambda k: abs(k - n))]
        t0, t1 = want(first) - 0.4, want(last) + 1.5        # stamps come late, with XNATIVE_PASS_TRACE_SLOW by eight frames
        with open(self.dir / "passes.tsv", "rb") as f:
            def stamp(p):
                f.seek(p); f.readline()
                for l in f:
                    if l[:2] == b"F\t" and l.count(b"\t") >= 4: return float(l.split(b"\t")[4])
                return 1e18
            def find(t):
                a, b = 0, self.size
                while b - a > 200_000:
                    m = (a + b) // 2
                    if stamp(m) < t: a = m
                    else: b = m
                return a, b
            a, b = find(t0)[0], find(t1)[1]
            f.seek(a)
            if a: f.readline()
            data = []
            at = f.tell()
            for l in f:                                      # line by line: a flight with thread rows holds a gigabyte
                at += len(l)
                if l[:1] in b"SPETGKUN" and l[1:2] == b"\t" and l[-1:] == b"\n": data.append(l[:-1].decode(errors="replace"))
                elif l[:1] in b"XC": self.has_threads = True
                if at >= b: break
        passes, enc, geo, uses, supply = defaultdict(list), defaultdict(dict), {}, {}, {}
        for l in data:
            k = l[:1]
            c = l.split("\t")
            try:
                if k == "S":
                    self.spans.append((float(c[3]), float(c[4]), int(c[2]) if c[1] == "ticket" else "ours: " + c[1]))
                elif k == "P":
                    colours, depth = c[8].split("/")
                    p = Pass(name=name_pass(c[3], c[6], c[7], colours.count(","), depth != "0", int(c[15].rstrip("+")), c[17], c[18], c[19]), t0=float(c[4]), t1=float(c[5]),
                             calls=int(c[9]), gpu_sized=int(c[10]), groups=int(c[11]), pipes=c[15], barriers=int(c[16]), ticket=int(c[1]), index=int(c[2]), hashes=(c[17], c[18], c[19], c[20]))
                    if len(c) < 22: continue
                    passes[p.ticket].append(p)
                elif k == "E": enc[int(c[1])][int(c[2])] = float(c[3])
                elif k == "G": geo[int(c[1]), int(c[2])] = float(c[3])
                elif k == "K": uses[int(c[1]), int(c[2])] = c[3]
                elif k == "T":
                    i = int(c[1])
                    if i in self.tickets: passes.pop(i, None); continue      # two parts of the file overlap
                    t = self.tickets[i] = Ticket(i, int(c[2]), int(c[3]), float(c[4]), float(c[5]), float(c[6]), int(c[7]), int(c[8]))
                    t.passes, t.enc = passes.pop(i, []), enc.pop(i, {})
                elif k == "U": supply[int(c[1])] = tuple(map(float, c[2:5]))
                elif k == "N": self.threads[c[1]] = c[2]
            except (ValueError, IndexError): continue
        for i, t in self.tickets.items():
            if i not in enc and not t.fresh: continue
            t.fresh = False
            if i in supply: t.arrived, t.began, t.asleep = supply[i]
            for p in t.passes: p.enc_us, p.geom_end, p.uses = t.enc.get(p.index), geo.get((i, p.index)), uses.get((i, p.index))

    def match_clocks(self):
        """Pass stamps are on the GPU's counter, command buffers on the Mac's clock: a buffer starts no later than its first pass and ends no earlier than its last."""
        todo = sorted((t for t in self.tickets.values() if t.passes), key=lambda t: t.start)
        self.clock_err = 0.0
        for i in range(0, len(todo), 200):
            part = todo[i:i + 200]
            low = sorted(t.start - min(p.t0 for p in t.passes) for t in part)
            high = sorted(t.end - max(p.t1 for p in t.passes) for t in part)
            a, b = low[int(len(low) * .95)], high[int(len(high) * .05)]
            self.clock_err = max(self.clock_err, abs(b - a) / 2)
            for t in part:
                for p in t.passes:
                    p.t0 += (a + b) / 2; p.t1 += (a + b) / 2
                    if p.geom_end: p.geom_end += (a + b) / 2

    def read_winmac(self):
        d, at, log = self.dir, {}, {}
        for l in open(d / "winmac.log", errors="replace"):
            if "pipeline made" in l and (m := re.search(r"handle=0x(\w+) shaders=\[([^\]]*)\]", re.sub(r"\x1b\[[0-9;]*m", "", l))):
                log[m[1]] = dict(re.findall(r"(\w+) (\w{16})", m[2]))
        boxes = next((p for p in sorted((ROOT / "refs").glob("winmac-cache*/shader-containers"), key=lambda p: -p.stat().st_mtime)), None)
        @functools.lru_cache(None)
        def ours(blake):
            import xn_passes
            f = next((boxes / blake[:2]).glob(blake + "*.bin"), None) if boxes else None
            if not f: return "0" * 16
            data = f.read_bytes(); h = xn_passes.gfx_hash(data)
            m = re.search(rb"\b[CPVMAGHD]S_([A-Za-z0-9_]{3,})", data)
            if m: self.names[h[:8]] = re.sub(r"_[0-9a-f]{8}(_Wrapped)?$", "", m[1].decode()).removesuffix("_Wrapped")
            return h
        self.by, self.made, self.ours = {}, log, ours
        self.at_byte = {}
        text = subprocess.run(["/usr/bin/grep", "-ab", "^F", str(d / "stages.tsv")], capture_output=True, text=True, errors="replace").stdout
        for l in text.split("\n"):
            c = l.split("\t")
            if len(c) == 3: at[int(c[1])] = int(c[2]); self.at_byte[int(c[1])] = int(c[0].split(":")[0])
        us = sorted((u, n) for n, u in at.items())
        near = lambda u: us[min(bisect.bisect_left(us, (u, 0)), len(us) - 1)][1]
        self.labels = [(a, near(int(b))) for a, b in re.findall(r"label (\S+) world=\d+ unix_ms=(\d+)", (d / "scene.log").read_text(errors="replace"))]
        self.wall = {}
        with open(d / "frames.csv", errors="replace") as f:
            head = f.readline().rstrip("\n").split(",")
            for l in f:
                c = l.rstrip("\n").split(",")
                if len(c) == len(head): self.wall[int(c[0])] = float(c[2])
        self.time = {n: u / 1000 for n, u in at.items()}

    def read_stages(self, first, last):
        log, by, ours = self.made, self.by, self.ours
        a, b = self.at_byte.get(first - 4, 0), self.at_byte.get(last + 5, (self.dir / "stages.tsv").stat().st_size)
        with open(self.dir / "stages.tsv", "rb") as f:
            f.seek(a); data = f.read(b - a).decode(errors="replace").split("\n")
        for l in data[:-1]:
            c = l.split("\t")
            if c[0] != "E" or len(c) < 15: continue
            try: s, e, cb, n = float(c[5]), float(c[6]), int(c[1]), int(c[2])
            except ValueError: self.bad += 1; continue
            if s <= 0 or not s <= e < s + 1: self.bad += 1; continue
            sh = log.get(c[14], {})
            key = (c[4], c[7], c[8], c[9], c[10], c[11] == "0", c[13], c[14])
            nm = by.get(key)
            if not nm:
                kind = "compute" if c[4] != "1" else "clear" if c[14] == "0" and c[11] == "0" else "render"
                h = {k: ours(v) for k, v in sh.items()}
                if kind == "compute" and not sh: nm = WINMAC_OWN.get(c[14], f"compute (no name, pipeline {c[14]})")
                else: nm = name_pass(kind, c[7], c[8], int(c[9]), c[10] != "0", int(c[13]), h.get("mesh", h.get("vertex", "0")), h.get("pixel", "0"), h.get("compute", "0"))
                by[key] = nm
            t = self.tickets.get(cb) or self.tickets.setdefault(cb, Ticket(cb, n))
            g = float(c[15]) if len(c) > 16 and c[15] else 0
            t.passes.append(Pass(name=nm, t0=s, t1=e, calls=int(c[11] or 0), gpu_sized=0, groups=0, pipes=c[13], barriers=0, ticket=cb, index=int(c[3]), geom_end=g if s <= g <= e else None))

    def wall_ms(self, n):
        if self.winmac: return self.wall.get(n)
        r = self.rows.get(n)
        return float(r[self.jwall]) if r else None

    def col(self, n, k):
        r = self.rows.get(n)
        return float(r[self.head.index(k)] or 0) if r and k in self.head else 0.0


# The account

class GpuFrame:
    __slots__ = "n a b share calls groups count own enc geom lost uses gaps".split()
    def __init__(s, n, a, b):
        s.n, s.a, s.b, s.lost, s.gaps = n, a, b, 0, []
        s.share, s.own, s.enc, s.geom = (defaultdict(float) for _ in range(4))
        s.calls, s.groups, s.count, s.uses = Counter(), Counter(), Counter(), Counter()
    @property
    def ms(s): return (s.b - s.a) * 1000


def busy_of(t):
    """When our encoding thread worked on a ticket: from its first item (measured, or counted back from the commit) to the commit."""
    if t.commit is None: return None
    return (t.began if t.began else t.commit - sum(t.enc.values()) * 1e-6 if t.enc else t.commit), t.commit


CUT = "upscaler"


def upscaler_cuts(run):
    """Frame number -> start of its upscaler pass. The number of a command buffer can be one off, so within a stretch without holes the pictures are counted, and the stretch gets the offset most of them agree on."""
    at = sorted((p.t0, t.frame) for t in run.tickets.values() for p in t.passes if p.name == "mfx" and p.t1 > p.t0)
    parts, out = [], {}
    for x in at:
        if parts and x[0] - parts[-1][-1][0] < 1 and 0 <= x[1] - parts[-1][-1][1] <= 2: parts[-1].append(x)
        else: parts.append([x])
    for part in parts:
        off = Counter(n - i for i, (_, n) in enumerate(part)).most_common(1)[0][0]
        for i, (t, _) in enumerate(part): out.setdefault(off + i, t)
    return out


def account(run, keep):
    """GpuFrame for every frame of `keep` that has stamps from end to end."""
    by = defaultdict(list)
    for t in run.tickets.values():
        if t.passes: by[t.frame].append(t)
    first = {n: min(p.t0 for t in ts for p in t.passes) for n, ts in by.items()}
    cuts = upscaler_cuts(run) if CUT == "upscaler" else {}
    if len(cuts) < len(first) / 2: cuts = {}                 # menus, loading, another upscaler: cut by frame number
    passes = sorted(((p.t0, t, p) for t in run.tickets.values() for p in t.passes), key=lambda x: x[0]) if cuts else []
    passes0 = [x[0] for x in passes]
    stamped = first
    if cuts: first = cuts
    tick = sorted(run.tickets.values(), key=lambda t: t.start)
    starts = [t.start for t in tick]
    ends_max, m = [], 0.0
    for t in tick: m = max(m, t.end); ends_max.append(m)
    flat = sorted([(p.t0, p.t1, p.name) for t in tick for p in t.passes if p.t1 > p.t0] + run.others)
    flat0, longest = [x[0] for x in flat], max((x[1] - x[0] for x in flat), default=0)
    inside = sorted((p.t0, t.id, p.name) for t in tick for p in t.passes)
    inside0 = [x[0] for x in inside]
    out = []
    for n in sorted(keep):
        # the frame before must have stamps too: its last passes run into this one
        if n not in first or n + 1 not in first or (n not in stamped or n + 1 not in stamped if cuts else n - 1 not in first) or not 0 < first[n + 1] - first[n] < 2: continue
        a, b = first[n], first[n + 1]
        k = bisect.bisect_right(run.blind, (b, 0))
        if any(e > a for s, e in run.blind[max(0, k - 40):k]): continue      # a command buffer nobody timed
        f = GpuFrame(n, a, b)
        ev = []
        for s, e, nm in flat[bisect.bisect_left(flat0, a - longest):bisect.bisect_left(flat0, b)]:
            if e > a: ev += [(max(s, a), 1, nm), (min(e, b), -1, nm)]
        ev.sort(key=lambda x: (x[0], x[1]))
        live, many, at = Counter(), 0, a
        for t, d, nm in ev + [(b, 0, None)]:
            if t > at:
                if many:
                    for q, v in live.items(): f.share[q] += (t - at) * 1000 * v / many
                else: nothing(run, f, at, t, tick, starts, ends_max, inside, inside0)
                at = t
            if d:
                live[nm] += d; many += d
                if not live[nm]: del live[nm]
        mine = [(t, p) for _, t, p in passes[bisect.bisect_left(passes0, a):bisect.bisect_left(passes0, b)]] if cuts else [(t, p) for t in by[n] for p in t.passes]
        for t in {id(t): t for t, _ in mine}.values(): f.lost += t.lost
        if mine:
            for t, p in mine:
                f.own[p.name] += (p.t1 - p.t0) * 1000; f.calls[p.name] += p.calls; f.groups[p.name] += p.groups; f.count[p.name] += 1
                if p.enc_us: f.enc[p.name] += p.enc_us / 1000
                if p.geom_end: f.geom[p.name] += (p.geom_end - p.t0) * 1000
                if p.uses:
                    for u in p.uses.split(" "):
                        if u: key, calls = u.split(":")[:2]; f.uses[p.name, key] += int(calls)
        out.append(f)
    return out


def nothing(run, f, a, b, tick, starts, ends_max, inside, inside0):
    """No pass ran from a to b: why?"""
    k = bisect.bisect_right(starts, a)
    open_ = []
    while k > 0 and ends_max[k - 1] > a:
        k -= 1
        if tick[k].end > a: open_.append(tick[k])
    inner = max((min(t.end, b) for t in open_), default=a)
    if inner > a:                                             # a command buffer was running
        i = bisect.bisect_left(inside0, a)
        nxt = next((x for x in inside[i:i + 60] if any(x[1] == t.id for t in open_)), None)
        long = inner - a >= LATE_S and nxt is not None and nxt[0] <= inner + 1e-6
        f.share[UNSTAMPED + nxt[2] if long else BETWEEN] += (inner - a) * 1000
        if long: f.gaps.append((a, inner, UNSTAMPED + nxt[2]))
        a = inner
        if a >= b: return
    i = bisect.bisect_left(starts, a - 1e-9)
    t = tick[i] if i < len(tick) else None
    if t is None or t.commit is None:
        f.share[NOT_STARTED if run.winmac else NO_WORK] += (b - a) * 1000; return
    began, commit = busy_of(t)
    cut1, cut2 = min(max(began, a), b), min(max(commit, a), b)
    for s, e, what in ((a, cut1, NO_WORK), (cut1, cut2, ENCODING), (cut2, b, NOT_STARTED)):
        if e > s:
            f.share[what] += (e - s) * 1000
            if e - s > 0.0001: f.gaps.append((s, e, what))


def mean(fs, table, k): return sum(getattr(f, table).get(k, 0) for f in fs) / len(fs)


def split(fs, o, wall=lambda f: f.ms):
    """Slow frames and the ordinary ones to hold them against: the middle fifth of the rest of the same choice."""
    by = sorted(fs, key=wall)
    slow = [f for f in by if wall(f) > o.over] if o.over else by[-max(1, round(len(by) * o.slow / 100)):]
    rest = by[:len(by) - len(slow)] if slow else by
    if not slow or len(rest) < 5: return slow, []
    m, k = len(rest) // 2, max(3, len(rest) // 5)
    return slow, rest[max(0, m - k // 2 - 1):m + (k + 1) // 2]


def names_of(run, n):
    """What a pass name means, in the game's own words."""
    m = re.search(r"\b([0-9a-f]{8})$", n)
    if not m: return ""
    full = run.full.get(m[1])
    return (shader_name(full) if full else "") or getattr(run, "names", {}).get(m[1], "")


def gather(run, keep):
    """The account of all these frames, read and added up 3,000 at a time: the passes of an hour do not fit in memory comfortably."""
    fs, bad, err, run.gpu = [], 0, 0.0, []
    order = sorted(keep)
    for i in range(0, len(order), 3000):
        part = set(order[i:i + 3000])
        run.forget(); run.read_trace(part)
        learn_names(run)
        fs += account(run, part)
        if not run.winmac and run.busy: run.gpu += gpu_empty(run, part)
        bad += run.bad; err = max(err, run.clock_err)
    run.clock_err = err
    run.forget()
    if bad: run.notes.append(f"{bad} WinMac encoders without usable times left out")
    return fs


def learn_names(run):
    """The full hash behind each short one, and which shaders our compute encoders hold: all of them with XNATIVE_PASS_TRACE_PIPES=1 (rows K), else the first two."""
    for t in run.tickets.values():
        for p in t.passes:
            for h in p.hashes or (): run.full.setdefault(h[:8], h)
            if run.winmac or not (p.name == "rt" or p.name.startswith("compute ")): continue
            if p.uses:
                run.held_all = True
                for u in p.uses.split(" "):
                    if u: key, calls = u.split(":")[:2]; run.held[key[:8]][p.name] += int(calls); run.full.setdefault(key[:8], key)
            for h in p.hashes[2:4]:
                if int(h, 16): run.held[h[:8]][p.name] += 0


# Choosing frames

def seconds(text):
    p = [float(x) for x in text.split(":")]
    return sum(x * 60 ** i for i, x in enumerate(reversed(p))), len(p) == 3


def choose(run, o):
    keep = {n for n in run.time if run.wall_ms(n) is not None}
    if o.label:
        w = windows(run.labels, max(run.time))
        hit = [n for n in w if re.search(o.label, n)]
        if not hit: sys.exit(f"{run.tag}: no label matches {o.label!r}. It has: {', '.join(list(w)[:60]) or 'none'}")
        spans = [w[n] for n in hit]
        keep = {n for n in keep if any(a + o.settle <= n < b for a, b in spans)}
        run.notes.append(f"labels {', '.join(hit[:8])}{' ...' if len(hit) > 8 else ''}")
    elif not (getattr(o, "all", False) or o.at or getattr(o, "list", None) or getattr(o, "frame", None)):           # the way from one place to the next is loading, not play, and would fill the slowest fifth
        w = windows(run.labels, max(run.time))
        way = [w[n] for n in w if re.search(r"(^|\.)(jump|timed|done)$", n)]
        if any(n.endswith("jump") for n in w):
            before = len(keep)
            keep = {n for n in keep if n >= run.labels[0][1] and not any(a <= n < b for a, b in way)}
            starts = sorted(a for k, (a, b) in w.items() if (a, b) not in way)
            keep = {n for n in keep if not any(a <= n < a + o.settle for a in starts)}
            run.notes.append(f"{before - len(keep)} frames on the way between places left out; --all takes them in")
    if o.at:
        a, b = o.at.split("-")
        (s, clock), (e, _) = seconds(a), seconds(b)
        base = 0
        if clock:
            if run.clock is None: sys.exit(f"{run.tag}: the Mac's clock isn't known for this recording; give minutes:seconds since its start")
            z = time.localtime(run.t0 + run.clock)
            midnight = time.mktime((z.tm_year, z.tm_mon, z.tm_mday, 0, 0, 0, 0, 0, -1)) - run.clock
            base = midnight if midnight + s >= run.t0 - 1 else midnight + 86400
            if e < s: e += 86400
        else: base = getattr(run, "t0", min(run.time.values()))
        keep = {n for n in keep if base + s <= run.time[n] <= base + e}
    if (o.speed or o.near) and not run.winmac:
        v = run.speed()
        if not v: sys.exit(f"{run.tag}: its log has no [PLACE] lines, so no speed and no place")
        if o.speed:
            a, _, b = o.speed.partition("-")
            keep = {n for n in keep if n in v and float(a or 0) <= v[n][0] <= float(b or 1e9)}
        if o.near:
            x, y, r = map(float, o.near.split(","))
            keep = {n for n in keep if n in v and math.dist((x, y), v[n][1:]) <= r}
    if not keep: sys.exit(f"{run.tag}: no frame fits this choice")
    return keep


def when(run, n):
    t = run.time[n] - (run.t0 if not run.winmac else min(run.time.values()))
    s = f"{int(t // 60)}:{t % 60:04.1f}"
    return s + (time.strftime(" (%H:%M:%S)", time.localtime(run.time[n] + run.clock)) if run.clock else "")


def union(spans, a, b):
    """Seconds of [a, b] covered by sorted (start, end) spans, and the longest hole."""
    i = bisect.bisect_left(spans, (a - 0.5, 0)); u = hole = 0.0; at = a
    while i < len(spans) and spans[i][0] < b:
        s, e = max(spans[i][0], a), min(spans[i][1], b)
        if e > at: hole = max(hole, s - at); u += e - max(s, at); at = e
        i += 1
    return u, max(hole, b - at)


# What is printed

def head(run, keep, fs):
    w = [run.wall_ms(n) for n in keep]
    print(f"{run.tag}: {len(keep)} frames chosen, mean {st.fmean(w):.2f} ms" + (f" ({'; '.join(run.notes)})" if run.notes else ""))
    if not fs: return
    own = [run.wall_ms(f.n) for f in fs]
    print(f"  {len(fs)} of them have stamps from end to end: {st.fmean(f.ms for f in fs):.2f} ms as the GPU ran them, {st.fmean(own):.2f} ms between pictures")


def table(run, slow, mid, rows, title=("slow", "ordinary"), other=None):
    """Two columns that add up. `other`: the second column's run, if it is another one."""
    A, B = slow, mid
    keys = {k for f in A + B for k in f.share}
    a, b = ({k: mean(fs, "share", k) for k in keys} for fs in (A, B))
    passes = sorted((k for k in keys if k not in NOTHING and k != BETWEEN and not k.startswith(UNSTAMPED)), key=lambda k: -max(a[k], b[k]))
    if other or rows < len(passes): passes = sorted(passes, key=lambda k: (-max(a[k], b[k], 3 * abs(a[k] - b[k]))))
    print(f"\n{title[0][:9]:>9} {title[1][:9]:>9} {'more':>7}  {'jobs/draws':>13} {'GPU groups':>15} {'encode ms':>11}  what the GPU did, ms a frame")
    def row(k, x, y, detail=True, text=""):
        tail = " " * 41
        if detail:
            j, g, e = ((mean(A, t, k), mean(B, t, k)) for t in ("calls", "groups", "enc"))
            tail = f"{j[0]:6.0f} {j[1]:6.0f} {g[0]:7.0f} {g[1]:7.0f} {e[0]:5.2f} {e[1]:5.2f}"
        print(f"{x:9.2f} {y:9.2f} {x - y:+7.2f}  {tail}  {text or k}")
    for k in passes[:rows]:
        says = names_of(run, k) or (names_of(other, k) if other else "")
        row(k, a[k], b[k], text=f"{k}  {says}".rstrip())
    if rest := passes[rows:]: row("", sum(a[k] for k in rest), sum(b[k] for k in rest), False, f"{len(rest)} smaller passes")
    for k in sorted((k for k in keys if k.startswith(UNSTAMPED)), key=lambda k: -a[k] - b[k]):
        if max(a[k], b[k]) >= 0.05: row(k, a[k], b[k], False, f"{k}  (late start stamp: count it to that pass)")
    small = [k for k in keys if k.startswith(UNSTAMPED) and max(a[k], b[k]) < 0.05]
    if small: row("", sum(a[k] for k in small), sum(b[k] for k in small), False, "unstamped, in small pieces")
    for k, says in ((BETWEEN, "between passes, inside a running command buffer"), (NOT_STARTED, "EMPTY: handed over, but the GPU had not started it" if not (run.winmac or (other and other.winmac)) else "EMPTY: no command buffer ran (WinMac: cause not recorded)"),
                    (ENCODING, "EMPTY: our encoding thread was still writing the next work"), (NO_WORK, "EMPTY: our encoding thread had nothing for it yet (game or queue late)")):
        row(k, a.get(k, 0), b.get(k, 0), False, says)
    sa, sb, fa, fb = sum(a.values()), sum(b.values()), st.fmean(f.ms for f in A), st.fmean(f.ms for f in B)
    row("", sa, sb, False, "SUM")
    row("", fa, fb, False, "GPU frame")
    return a, b


def cpu(run, slow, mid):
    """The encoding thread's side of the same frames, and the counters of frames.tsv."""
    if run.winmac: return
    e = [sum(f.enc.values()) for f in slow], [sum(f.enc.values()) for f in mid]
    if any(e[0]) and mid:
        x, y = map(st.fmean, e)
        print(f"\nour encoding thread, ms a frame: writes passes for {x:.2f} (ordinary {y:.2f}); not in a pass {st.fmean(f.ms for f in slow) - x:.2f} ({st.fmean(f.ms for f in mid) - y:.2f}): idle, hand-over, or texture work outside a pass")
    if run.has_threads: threads(run, slow, mid)
    print("\ncounters of those frames (mean of slow, of ordinary); only what differs by a fifth and matters")
    out = []
    for k in run.head:
        if k in ("f", "displayed", "wall_ms", "cadence_ms"): continue
        x, y = (st.fmean(run.col(f.n, k) for f in fs) if fs else 0 for fs in (slow, mid))
        if abs(x - y) > 0.2 * max(abs(x), abs(y), 1e-9) and max(abs(x), abs(y)) > 0.05: out.append(f"{k} {x:.4g} / {y:.4g}")
    print("  " + (", ".join(out) or "none"))


def threads(run, slow, mid):
    """With XNATIVE_STALL_XRAY=1: what each thread did meanwhile. Stretches overlap (a call holds waits), so they do not add up."""
    res, give_to = [], []
    for fs in (slow, mid):
        got = Counter()
        iv = sorted((f.a, f.b) for f in fs)
        lo = [i[0] for i in iv]
        def give(s, e, key, val=None, iv=iv, lo=lo, got=got):
            k = max(0, bisect.bisect_right(lo, s) - 1)
            while k < len(iv) and iv[k][0] < e:
                o = min(e, iv[k][1]) - max(s, iv[k][0])
                if o > 0: got[key] += (o if val is None else val * o / (e - s)) * 1000 / len(iv)
                k += 1
        give_to.append(give); res.append(got)
    named = lambda who: "game" if run.threads.get(who, "?") == "?" else run.threads[who]
    with open(run.dir / "passes.tsv", "rb") as f:
        for l in f:
            k = l[:2]
            if k == b"N\t": c = l.decode(errors="replace").rstrip("\n").split("\t"); run.threads[c[1]] = c[2] if len(c) > 2 else "?"
            if k not in (b"X\t", b"C\t"): continue
            c = l.decode(errors="replace").rstrip("\n").split("\t")
            try:
                if k == b"X\t":
                    s, e = float(c[4]), float(c[5])
                    for give in give_to: give(s, e, (named(c[1]), c[1], c[2]))
                else:
                    s, e, inside, used = float(c[2]), float(c[3]), float(c[4]), float(c[6])
                    if e > s:
                        for give in give_to: give(s, e, (named(c[1]), c[1], "processor time"), used); give(s, e, (named(c[1]), c[1], "inside our Direct3D calls"), inside)
            except (ValueError, IndexError): continue
    print("\nthreads in the same frames, ms a frame (stretches of 50 us and more; they overlap)")
    print(f"{'slow':>9} {'ordinary':>9} {'more':>7}")
    for k in sorted(res[0] | res[1], key=lambda k: -abs(res[0][k] - res[1][k]))[:18]:
        print(f"{res[0][k]:9.2f} {res[1][k]:9.2f} {res[0][k] - res[1][k]:+7.2f}  {k[0]} {k[1]}: {k[2]}")


def pipelines(run, slow, mid):
    """What the passes with many pipelines are made of: needs XNATIVE_PASS_TRACE_PIPES=1 (rows K)."""
    keys = {k for f in slow + mid for k in f.uses}
    if not keys: return
    print("\npipelines inside passes that have several: draws or jobs a frame, not time")
    by = defaultdict(list)
    for p, k in keys: by[p].append(k)
    for p in sorted(by, key=lambda p: -mean(slow, "share", p))[:4]:
        print(f"  {p}: {len(by[p])} pipelines")
        for k in sorted(by[p], key=lambda k: -sum(f.uses[p, k] for f in slow))[:12]:
            says = " + ".join(filter(None, (shader_name(h) or h[:8] for h in k.split("+") if int(h, 16))))
            print(f"    {sum(f.uses[p, k] for f in slow) / len(slow):7.1f} {sum(f.uses[p, k] for f in mid) / max(1, len(mid)):7.1f}  {'+'.join(h[:8] for h in k.split('+') if int(h, 16))}  {says}")


def open_points(run, fs, keep):
    """What this account cannot say."""
    print("\nnot explained")
    lost, n = sum(f.lost for f in fs), sum(sum(f.count.values()) for f in fs)
    gap = st.fmean(run.wall_ms(f.n) for f in fs) - st.fmean(f.ms for f in fs)
    late = st.fmean(sum(v for k, v in f.share.items() if k.startswith(UNSTAMPED)) for f in fs)
    print(f"  {lost / len(fs):.1f} of {n / len(fs) + lost / len(fs):.0f} passes a frame have no time; clocks matched to {run.clock_err * 1000:.3f} ms; {late:.2f} ms a frame lie before a late start stamp")
    print(f"  GPU frames and pictures differ by {gap:+.2f} ms in the mean of these frames" + (": too few or too uneven frames, read the shares with care" if abs(gap) > 1 else ""))
    if run.winmac: print("  a WinMac encoder is named by its first shader only and may hold more: neighbouring compute rows can trade time, so add them up before calling one a gap")
    if run.winmac: print("  WinMac writes its ray structure builds into the same encoders as other compute work: they count as rt only where the encoder begins with a shader of the ray structure pass")
    if not run.winmac:
        traced = {f.n for f in fs}
        edge = [run.wall_ms(n) for f in fs for n in (f.n - 5, f.n - 6, f.n + 5, f.n + 6) if n in keep and n not in traced and not any(m in traced for m in (n - 1, n + 1))]
        if len(edge) > 20:
            d, e = st.fmean(run.wall_ms(f.n) for f in fs) - st.fmean(edge), (st.pvariance([run.wall_ms(f.n) for f in fs]) / len(fs) + st.pvariance(edge) / len(edge)) ** .5
            print(f"  frames with stamps against their neighbours without: {d:+.2f} +-{e:.2f} ms: the price of the stamps, and it is in every number here")


def slow_against_ordinary(run, o):
    keep = choose(run, o)
    fs = gather(run, keep)
    head(run, keep, fs)
    if not run.winmac: all_frames(run, o)
    if len(fs) < 8:
        sys.exit(f"only {len(fs)} frames with stamps from end to end: too few to compare. Widen the choice, or --frame N for one frame")
    slow, mid = split(fs, o)
    if not slow or not mid: sys.exit("no slow frames by that rule, or none to hold them against")
    print(f"  slow: {len(slow)} frames of {min(f.ms for f in slow):.1f} ms and more; ordinary: {len(mid)} frames of {mid[0].ms:.1f} to {mid[-1].ms:.1f} ms")
    a, b = table(run, slow, mid, o.rows)
    pipelines(run, slow, mid)
    cpu(run, slow, mid)
    open_points(run, fs, keep)
    if o.json: Path(o.json).write_text(json.dumps(dict(slow=a, ordinary=b, frames=[len(slow), len(mid)])))


def gpu_empty(run, keep):
    """(ms between pictures, ms the GPU was empty meanwhile) of every frame, with or without stamps."""
    lo, hi, q = run.busy[0][0], run.busy[-1][1], []
    for n in keep:
        w = run.wall_ms(n) / 1000; b = run.time[n]; a = b - w
        if a > lo and b < hi: u, _ = union(run.busy, a, b); q.append((w * 1000, (w - u) * 1000))
    return q


def all_frames(run, o):
    q = sorted(run.gpu)
    if len(q) < 20: return
    k = max(1, round(len(q) * o.slow / 100)) if not o.over else max(1, sum(x[0] > o.over for x in q))
    m = q[len(q) * 2 // 5:len(q) * 3 // 5]
    f = lambda v: f"{st.fmean(x[0] for x in v):.1f} ms, the GPU empty for {st.fmean(x[1] for x in v):.1f}"
    print(f"  all chosen frames, between pictures: slow {f(q[-k:])}; ordinary {f(m)}")


def second_error(run, fs, k):
    """Standard error of a mean share, from blocks of one second: neighbouring frames are alike."""
    by = defaultdict(list)
    for f in fs: by[int(f.a)].append(f.share.get(k, 0) if k else f.ms)
    v = [st.fmean(x) for x in by.values()]
    return st.stdev(v) / len(v) ** .5 if len(v) > 2 else float("nan")


def compare(ra, rb, o):
    out = []
    for r in (ra, rb):
        keep = choose(r, o)
        fs = gather(r, keep)
        head(r, keep, fs)
        if len(fs) < 8: sys.exit(f"{r.tag}: only {len(fs)} frames with stamps from end to end")
        out.append((keep, fs))
    (ka, A), (kb, B) = out
    if ra.winmac or rb.winmac:
        if not o.steps and ra.winmac != rb.winmac:
            mine, W = (ra, B) if rb.winmac else (rb, A)
            if mine.held_all:
                lost = line_up_compute(mine, W)
                print(f"\nCompute is lined up by shader; {st.fmean(sum(f.share.get(k, 0) for k in lost) for f in W):.2f} ms of WinMac's found no encoder of ours")
            else:
                for fs in (A, B): join_compute(fs)
                print("\nCompute is one row: ours packs many shaders into an encoder and this recording names two of them. Fly ours with XNATIVE_PASS_TRACE_PIPES=1 to split it (--steps: as recorded)")
    print(f"\nALL {len(A)} and {len(B)} frames, mean: {ra.tag} against {rb.tag}")
    a, b = table(ra, A, B, o.rows, (ra.tag.split("/")[-1], rb.tag.split("/")[-1]), rb)
    d = sorted(((a[k] - b[k], (second_error(ra, A, k) ** 2 + second_error(rb, B, k) ** 2) ** .5, k) for k in a), key=lambda x: -abs(x[0]))
    print("\nlargest differences with their standard error (over seconds; another drive of the same road can differ by more)")
    for x, e, k in d[:15]: print(f"  {x:+6.2f} +-{e:.2f}  {'?' if not abs(x) > 2 * e else ' '} {k}  {names_of(ra, k) or names_of(rb, k)}")
    sa, sb = split(A, o)[0], split(B, o)[0]
    print(f"\nSLOWEST {o.slow:g}% of each: {st.fmean(f.ms for f in sa):.2f} against {st.fmean(f.ms for f in sb):.2f} ms")
    table(ra, sa, sb, o.rows, (ra.tag.split("/")[-1], rb.tag.split("/")[-1]), rb)
    for r, fs, k in ((ra, A, ka), (rb, B, kb)): print(f"\n== {r.tag}", end=""); open_points(r, fs, k)
    if o.json: Path(o.json).write_text(json.dumps(dict(a=a, b=b, frames=[len(A), len(B)])))


def join_compute(fs):
    """One row for all compute, ray, blit and conversion encoders."""
    is_c = lambda k: k.split(" ")[0] in ("compute", "jobs", "rt", "blit", "mfx", "clamp") or k.startswith(UNSTAMPED + "compute")
    for f in fs:
        for t in (f.share, f.own, f.enc, f.calls, f.groups, f.count):
            for k in [k for k in t if is_c(k)]: t["all compute, rays, copies and upscaling"] += t.pop(k)


def line_up_compute(ours, B):
    """Both cut compute into encoders in their own way, ours into fewer. A WinMac encoder goes to the one of ours that holds its first shader.
    Returns WinMac's names that found no place."""
    where = {h: c.most_common(1)[0][0] for h, c in ours.held.items()}
    lost = set()
    for f in B:
        for t in (f.share, f.own, f.calls, f.groups, f.count):
            for k in list(t):
                pre = UNSTAMPED if k.startswith(UNSTAMPED) else ""
                n = k[len(pre):]
                if not n.startswith("compute "): continue
                to = where.get(n[8:])
                if to is None: lost.add(n)
                elif to != n: t[pre + to] += t.pop(k)
    return lost


def causes(run, n, u, w):
    """Known marks of a long picture; a mark beside it is a lead, not a proof."""
    c = run.col
    out = []
    jobs = sum(c(m, "tex_conv_jobs") for m in range(n - 2, n + 1))
    if c(n, "pso_gate_ms") > 5: out.append(f"waited {c(n, 'pso_gate_ms'):.0f} ms for a pipeline")
    if jobs > 3000: out.append(f"texture burst, {jobs:.0f} jobs in 3 frames")
    if c(n, "readback_ms") > 3: out.append(f"read back {c(n, 'readback_ms'):.0f} ms")
    d, e = c(n, "d"), c(n - 3, "d")
    if e and abs(d - e) > 0.25 * e: out.append(f"cut, draws {e:.0f} to {d:.0f}")
    if c(n, "blk_ms") + c(n, "settle_ms") > 3: out.append("memory waits")
    out.append("GPU full" if u > 0.9 * w else f"GPU empty for {w - u:.0f} ms")
    return ", ".join(out)


def longest(run, o):
    keep = choose(run, o)
    top = sorted(keep, key=lambda n: -run.wall_ms(n))[:o.list]
    v = run.speed()
    print(f"{run.tag}: the {len(top)} longest of {len(keep)} frames\n{'ms':>7} {'frame':>8}  {'since start (clock)':21} {'m/s':>4}  {'place':>13}  stamps  what is known")
    stamped = {}
    for n in sorted(top):
        run.forget(); run.read_trace({n - 2, n + 2})
        w = run.wall_ms(n)
        u, _ = union(run.busy, run.time[n] - w / 1000, run.time[n])
        stamped[n] = (n in {t.frame for t in run.tickets.values()}, causes(run, n, u * 1000, w))
    for n in top:
        s = v.get(n); f = run.rows[n][0]
        print(f"{run.wall_ms(n):7.1f} {f:>8}  {when(run, n):21} {f'{s[0]:4.0f}' if s else '   -'}  {f'{s[1]:.0f},{s[2]:.0f}' if s else '-':>13}  {'yes   ' if stamped[n][0] else 'no    '}  {stamped[n][1]}")
    print("Marks beside a frame are leads, not proof. One frame: --frame N")


def one_frame(run, o):
    n = next((k for k, r in run.rows.items() if int(r[0]) == o.frame), None)
    if n is None: sys.exit(f"{run.tag}: no 3D frame {o.frame}")
    run.read_trace({n - 3, n + 3}); learn_names(run)
    w, b = run.wall_ms(n), run.time[n]; a = b - w / 1000
    u, hole = union(run.busy, a, b)
    print(f"{run.tag}, frame {o.frame} (3D frame {n}), {when(run, n)}: {w:.1f} ms between pictures; the GPU ran {u * 1000:.1f} ms, empty {w - u * 1000:.1f}, longest hole {hole * 1000:.1f}")
    print(f"  known marks: {causes(run, n, u * 1000, w)}")
    print("  its neighbours: " + "  ".join(f"{run.rows[m][0]}: {run.wall_ms(m):.1f}{'*' if m == n else ''}" for m in range(n - 4, n + 5) if m in run.rows))
    base = [m for m in range(n - 60, n + 61) if m in run.rows and abs(m - n) > 4]
    big = []
    for k in run.head:
        if k in ("f", "displayed", "wall_ms", "cadence_ms"): continue
        x, y = run.col(n, k), st.median(run.col(m, k) for m in base) if base else 0
        if x > 1.5 * y + 0.05 * abs(x) and x > 0.5: big.append(f"{k} {x:.4g} (usually {y:.4g})")
    print("  counters above their usual value: " + (", ".join(big) or "none"))
    # holes, for every frame
    i, at, holes = bisect.bisect_left(run.busy, (a - .5, 0)), a, []
    while i < len(run.busy) and run.busy[i][0] < b:
        s, e = run.busy[i]
        if s - at > 0.0005: holes.append((at, s))
        at = max(at, e); i += 1
    if b - at > 0.0005: holes.append((at, b))
    if holes: print("  GPU empty, ms after the picture before: " + ", ".join(f"{(s - a) * 1000:.1f} to {(e - a) * 1000:.1f}" for s, e in holes[:14]) + (f" and {len(holes) - 14} more" if len(holes) > 14 else ""))
    fs = [f for f in account(run, {n - 1, n, n + 1})]
    me = next((f for f in fs if f.n == n), None)
    if not me:
        print("  This frame has no pass stamps, so the GPU's work in it can't be split. For the frames around it: --at. To catch such frames next time: XNATIVE_PASS_TRACE_SLOW=50")
    else:
        print(f"\nas the GPU ran it: {me.ms:.2f} ms. Start, length, jobs, writing time, pass (over {o.least} ms; holes as they come)")
        steps = [(p.t0, p.t1, p) for t in run.tickets.values() if t.frame == n for p in t.passes] + [(s, e, x) for s, e, x in me.gaps if e - s >= 0.0001]
        small, k = 0.0, 0
        for s, e, p in sorted(steps, key=lambda x: x[0]):
            if (e - s) * 1000 < o.least and isinstance(p, Pass): small += e - s; k += 1; continue
            if isinstance(p, Pass): print(f"  {(s - me.a) * 1000:7.2f} {(e - s) * 1000:6.2f} {p.calls:6d} {(p.enc_us or 0) / 1000:6.2f}  {p.name}  {names_of(run, p.name)}")
            else: print(f"  {(s - me.a) * 1000:7.2f} {(e - s) * 1000:6.2f}                {'EMPTY: ' if p in NOTHING else ''}{p}")
        print(f"  {k} smaller passes, {small * 1000:.2f} ms together")
        tot = sum(me.share.values()); print("  adds up: " + ", ".join(f"{k} {me.share[k]:.2f}" for k in (BETWEEN, *NOTHING)) + f", passes {tot - sum(me.share.get(k, 0) for k in (BETWEEN, *NOTHING)):.2f}, sum {tot:.2f} of {me.ms:.2f} ms")
    logs = [l for l in grep(f"={n}", run.dir / "log.txt").split("\n") if re.search(rf"\bf(3d)?={n}\b", l)][:8]
    if logs: print("\nlog lines of this frame\n  " + "\n  ".join(l[:220] for l in logs))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("run"); p.add_argument("--vs"); p.add_argument("--at"); p.add_argument("--speed"); p.add_argument("--label"); p.add_argument("--near")
    p.add_argument("--slow", type=float, default=20); p.add_argument("--over", type=float); p.add_argument("--rows", type=int, default=25)
    p.add_argument("--list", type=int); p.add_argument("--frame", type=int); p.add_argument("--steps", action="store_true")
    p.add_argument("--settle", type=int, default=31, help="frames left out after a label (default 31, as the yardstick)")
    p.add_argument("--all", action="store_true", help="also the frames on the way between the places of a test drive")
    p.add_argument("--least", type=float, default=0.1); p.add_argument("--json")
    o = p.parse_args()
    r = Run(o.run)
    if o.frame is not None: return one_frame(r, o)
    if o.list: return longest(r, o)
    if o.vs: return compare(r, Run(o.vs), o)
    slow_against_ordinary(r, o)


if __name__ == "__main__":
    try: main()
    except BrokenPipeError: os.dup2(os.open(os.devnull, os.O_WRONLY), 1)
