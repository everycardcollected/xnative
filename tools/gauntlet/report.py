#!/usr/bin/env python3
"""report.py OUT --game NAME RUN[,RUN..] [FILM.mov] [--game ...] [--note TEXT ...]

One page about one or more games, or versions of a game, on the gauntlet: OUT/index.html, which opens in a browser without a server; the films lie beside it. The first --game is what the others are compared with.
RUN: a run folder from a saved report, gauntlet.py run, or of any program that writes the files named in README.md. Beside log and frame list a run may hold usage.jsonl (usage.py) and info.json (written by usage.py).
FILM, for all, some or none of them, comes from recorder/film.sh: another run, because the numbers only come from runs without a recording.
--note: something that makes the comparison unfair; it is shown after the results. Nothing in the page names a user, a folder or a save."""
import argparse, base64, copy, csv, gzip, json, math, random, re, shutil, statistics as st, subprocess, sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent)); sys.path.insert(0, str(Path(__file__).resolve().parent / "recorder"))
import gauntlet as G
import side_by_side

from report_stats import bootstrap, combine, interval, moments, smoothness, spread, verdict

HEAT = {0: "normal", 1: "slightly raised", 2: "raised, macOS slows the Mac down", 3: "high, macOS slows the Mac down", 4: "critical"}


def stutters(W):
    """Pictures that took at least 50 ms and at least 1.8 times the middle one of the place, per minute."""
    m = st.median(W); return 60000 * sum(w >= 50 and w >= 1.8 * m for w in W) / sum(W)


def usage(R, route):
    """{place: (GPU ms and cores of the game per second)} and the state of the Mac over all places."""
    f = R / "usage.jsonl"
    if not f.exists(): return {}, None
    rows = [json.loads(l) for l in f.read_text().splitlines() if l.startswith("{") and l.endswith("}")]; at = {}
    for r in rows:
        if "label" in r: at.setdefault(r["label"], r["t"])
    P, all_, timed = {}, [], []
    for p in route["places"]:
        a, b = (at.get(p["name"] + x) for x in (".drive", ".drive-end")); timed += [a, b] if a and b else []
        q = [r for r in rows if a and b and "gpu_ms" in r and a + 1 <= r["t"] - r["s"] and r["t"] <= b + .1]; all_ += q
        if q: P[p["name"]] = [st.fmean(r[k].get("game", 0) for r in q) for k in ("gpu_ms", "cores")]
    if not all_: return P, None
    return P, {"others_gpu": st.fmean(r["gpu_ms"].get("others", 0) for r in all_), "desktop_gpu": st.fmean(r["gpu_ms"].get("screen", 0) + r["gpu_ms"].get("others", 0) for r in all_), "others_cores": st.fmean(r["cores"].get("screen", 0) + r["cores"].get("others", 0) for r in all_),
               "heat": max(r["heat"] for r in all_), "mains": all(r["mains"] for r in all_), "use": machine_use(all_, [r for r in rows if "gpu_ms" in r and min(timed) <= r["t"] <= max(timed)])}


def machine_use(rows, stretch):
    """What the game and its helpers took from the Mac. rows: inside the places. stretch: from the first place to the end of the last one, for what is counted only now and then. A key is missing where nothing was recorded."""
    both = lambda r, k: r[k].get("game", 0) + r[k].get("helpers", 0)
    cores = [both(r, "cores") for r in rows]; mem = [both(r, "mem_gb") for r in rows if "mem_gb" in r]
    U = {"cores": st.fmean(cores), "cores_high": max(cores), "gpu": st.fmean(r["gpu_ms"].get("game", 0) for r in rows) / 10}
    if mem: U |= {"memory": st.fmean(mem), "memory_high": max(mem)}
    if swap := [r["swap_mb"] for r in stretch if "swap_mb" in r]: U["swap"] = max(swap) / 1024
    E = [r["mac_mw"] for r in stretch if "mac_mw" in r]
    if E and E[-1][1] - E[0][1] >= 50: U["watts"] = (E[-1][0] - E[0][0]) / (E[-1][1] - E[0][1]) / 1000
    return U


def exported(R, route):
    """Read an earlier report's picture times and screen summaries at their saved precision."""
    frames, shown = {}, {}
    names = {p["name"] for p in route["places"]}
    with (R / "pictures.csv").open() as f:
        rows = csv.reader(f); next(rows)
        for p, _, ms in rows:
            if p in names: frames.setdefault(p, []).append(float(ms))
    if (R / "shown.csv").exists():
        with (R / "shown.csv").open() as f:
            rows = csv.reader(f); next(rows)
            for p, *v in rows:
                if p in names: shown[p] = dict(zip(("shown", "made", "uneven", "gap99"), map(float, v)))
    checks = R / "failures.json"
    return frames, json.loads(checks.read_text()) if checks.exists() else [], 0, shown


def one(run, route, rnd):
    R = Path(run); gaps = {}
    archive = (R / "pictures.csv").exists() and not any((R / log).exists() for log in ("log.txt", "scene.log"))
    if archive: F, bad, new, shown = exported(R, route)
    else:
        R = G.find(run); F, bad, new = G.frames(R, route); shown = G.shown(R, route, gaps)
    places, bad, _ = G.scores(F, bad, new, route)
    # Keep the source files and the run number, but do not sample any part of a failed lap.
    if bad: places = {}
    U, state = usage(R, route); info = json.loads((R / "info.json").read_text()) if (R / "info.json").exists() else {}
    timings = {}
    for n, p in places.items():
        W, t, i = F[n], 0, 0
        while i < len(W) and t < 1000: t += W[i]; i += 1
        timings[n] = t, W[i:]
        p["samples"] = bootstrap(W[i:], rnd)
        if n in gaps: p["samples"]["shown"] = bootstrap(gaps[n], rnd, False)
        p["stutters"] = stutters(W[i:])
        p.update(shown.get(n, {}))
        if n in U: p["gpu_ms"], p["cpu_ms"] = U[n][0] / p["fps"], U[n][1] * 1000 / p["fps"]
    def total(rows):
        if not rows: return None
        t = G.together(rows); k = sum(q for q, _ in rows); t["stutters"] = sum(q * p["stutters"] for q, p in rows) / k
        for key in ("shown", "made", "uneven"):
            if all(key in p for _, p in rows): t[key] = sum(q * p[key] for q, p in rows) / k
        if all("gap99" in p for _, p in rows): t["gap99"] = max(p["gap99"] for _, p in rows)
        for key in ("gpu_ms", "cpu_ms"):
            if all(key in p for _, p in rows): t[key] = sum(q * p[key] * p["fps"] for q, p in rows) / k / t["fps"]
        t["samples"] = combine(rows)
        return t
    get = lambda f, w: [(w(p), places[p["name"]]) for p in route["places"] if f(p) and p["name"] in places]
    return {"timings": timings, "archive": archive, "places": places, "typical": total(get(lambda p: p["weight"], lambda p: p["weight"])), "worst": total(get(lambda p: p["worst"], lambda p: 1)), "bad": bad, "info": info, "state": state, "shown": shown, "usage": (R / "usage.jsonl").read_text() if (R / "usage.jsonl").exists() else "",
            "frames": {n: [round(w, 1) for w in W] for n, W in F.items()}}


KEYS = ("fps", "ms", "below30", "low1", "stutters", "gpu_ms", "cpu_ms", "shown", "made", "uneven", "gap99", "pictures", "longest_ms")


def mean(rows):
    """The runs of one side as one row, with the FPS of each run."""
    runs = rows; rows = [r for r in rows if r]
    if not rows: return None
    out = {k: round(st.fmean(r[k] for r in rows), 2) for k in KEYS if all(k in r for r in rows)}
    for k in ("fps", "low1", "shown"):
        if k in out: out["range" if k == "fps" else k + "_range"] = interval(rows, k)
    out["each"] = [round(r["fps"], 2) for r in rows]
    out["each_range"] = [interval([r]) if r else None for r in runs]
    return out


GROUPS = (("Machine", "machine"), ("Build", "build"), ("What was drawn", "picture"), ("Shaders", "shaders"), ("Game", "game"))


def short_name(name, version=""):
    base = re.split(r"[,\[({]", name, maxsplit=1)[0].strip() or name
    version = str(version).strip()
    if not version or version == "unknown" or " / " in version: return base
    version = re.sub(r"^v(?=\d)", "", version.split(" (")[0])
    return base if re.search(r"(?:^|\s)v?" + re.escape(version) + "$", base) else f"{base} {version}"


def headline(sides):
    """The first game against the second where it's hardest, or its own rate there: slow moments decide how a game feels."""
    if any(not s["worst"] for s in sides): return "No valid run"
    a = sides[0]["worst"]
    if len(sides) != 2: return f"{a['fps']:.1f} FPS in the hard places"
    b = sides[1]["worst"]
    if verdict(a, b)["close"]: return "Too close to call"
    percent = 100 * (a["fps"] / b["fps"] - 1)
    size = f"{abs(percent):.0f}%" if abs(percent) >= 1 else "under 1%"
    return f"{sides[0]['short']} is {size} {'faster' if percent > 0 else 'slower'} in the hard places"


def side(name, runs, route=None):
    route = route or G.PLACES
    rnd = random.Random(74)
    R = [one(r, route, rnd) for r in runs.split(",")]
    if any(r["info"].get("filmed") for r in R): sys.exit(f"No report: a run of {name} was filmed, and recording takes time from the game. Give it as the film and measure without one.")
    valid = [r for r in R if not r["bad"]]
    I = [r["info"] for r in valid or R]; S = [r["state"] for r in valid if r["state"]]
    span = lambda k, unit: f"{min(s[k] for s in S):.1f} to {max(s[k] for s in S):.1f}{unit}" if S else "unknown"
    def said(*way):   # one value, or every different one of the runs
        v = []
        for i in I:
            for w in way: i = i.get(w, {}) if isinstance(i, dict) else {}
            v.append(str(i) if i != {} else "unknown")
        return " / ".join(dict.fromkeys(v))
    det = {title: {k: said(key, k) for k in dict.fromkeys(k for i in I for k in i.get(key, {}))} for title, key in GROUPS}
    if "Version" not in det["Build"] and any("version" in i for i in I): det["Build"]["Version"] = said("version")
    if S: det["Machine"]["Power"] = "mains" if all(s["mains"] for s in S) else "BATTERY for a part"
    det["While it ran"] = {"Heat": HEAT.get(max(s["heat"] for s in S), "critical") if S else "unknown", "GPU used by macOS to show windows, and by other programs": span("desktop_gpu", " ms a second"), "Processor cores used by other programs": span("others_cores", "")}
    flags = {k: said("flags", k) for k in dict.fromkeys(k for i in I for k in i.get("flags", {}))}
    timings = {p["name"]: [r["timings"].get(p["name"], (0, [])) for r in R] for p in route["places"]}
    return {"name": name, "short": short_name(name, det["Build"].get("Version", "")), "details": det, "timings": timings,
            "smooth": smoothness(timings), "archive": any(r["archive"] for r in R),
            "date": max((i.get("date", "") for i in I), default=""), "spread": {n: spread(w for _, w in v) for n, v in timings.items()}, "flags": flags, "state": S, "use": together_use([s["use"] for s in S]), "bad": [f"Run {k + 1}: {b}" for k, r in enumerate(R) for b in r["bad"]], "typical": mean([r["typical"] for r in R]), "worst": mean([r["worst"] for r in R]),
            "started": [r["info"].get("started") for r in R], "valid": [not r["bad"] for r in R],
            "raw": [{k: r[k] for k in ("info", "usage", "shown", "frames", "bad")} for r in R],
            "places": {p["name"]: mean([r["places"].get(p["name"]) for r in R]) for p in route["places"]},
            "frames": {p["name"]: [r["frames"].get(p["name"], []) if not r["bad"] else [] for r in R] for p in route["places"]}}


def together_use(rows):
    """Mean over the laps; of the highest values the highest."""
    return {k: (max if k.endswith("_high") or k == "swap" else st.fmean)(r[k] for r in rows) for k in (rows[0] if rows else ()) if all(k in r for r in rows)}


def state_of(S, want=None):
    """Explain differences in frame generation."""
    fg = {s["name"]: s["details"]["What was drawn"].get("Frame generation", "unknown") for s in S}; v = set(fg.values()) | ({want} if want else set())
    if len(v) > 1 or " / " in next(iter(fg.values())): return "frame generation was not the same everywhere: " + ", ".join(f"{x} ({k})" for k, x in fg.items()) + (f", it has to be {want}" if want else "")


def generation(sides):
    if state_of(sides): return "mixed"
    return sides[0]["details"]["What was drawn"].get("Frame generation", "unknown")


def camera_paths(places, file=G.HERE / "compare.txt"):
    """A scene point gives seconds, x, y, height and two angles. Keep stationary cameras too."""
    paths = {}
    try:
        points = []
        for line in file.read_text().splitlines():
            fields = line.split()
            if fields[:2] == ["scene", "clear"]: points = []
            if fields[:2] == ["scene", "point"]:
                x, y = float(fields[3]), float(fields[4])
                if not math.isfinite(x) or not math.isfinite(y): return None
                points.append([x, y])
            if fields[:1] == ["label"] and fields[1].endswith(".drive"):
                if len(points) >= 2: paths[fields[1][:-6]] = points
                points = []
        return [paths[p["name"]] for p in places]
    except (KeyError, IndexError, ValueError, OSError):
        return None


def window_crop(film, width, height, scale, at):
    """Check one picture when the window is almost 16:9 but still has a title bar."""
    crop = max(0, height - round(width * 9 / 16)) if width and height else 0
    if not (scale and 0 < crop < 16 * scale and shutil.which("ffmpeg")): return crop
    # Some windows squeeze the game to fit below the title. Look for flat rows
    # on the right, away from the title text, and a clear change to the game.
    rows = min(height, int(52 * scale))
    try:
        sample = subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-hwaccel", "none", "-threads", "1",
            "-ss", f"{at:.4f}", "-i", str(film), "-frames:v", "1", "-an", "-filter_threads", "1",
            "-vf", f"crop=iw:{rows}:0:0,format=gray", "-c:v", "rawvideo", "-threads", "1", "-f", "rawvideo", "-"],
            capture_output=True, timeout=12)
    except (OSError, subprocess.TimeoutExpired):
        return crop
    if sample.returncode or len(sample.stdout) != width * rows: return crop
    def texture(y):
        row = sample.stdout[y*width + width//2:y*width + 9*width//10:8]
        return st.pstdev(row)
    edge = next((y for y in range(2, rows-4) if texture(y) > 4), 0)
    if edge >= 16 * scale and all(texture(y) > 4 for y in range(edge, edge+4)): return edge
    return crop


def film_of(f):
    """What one film shows, from the files the recorder left beside it."""
    j = json.loads(Path(f).with_suffix(".json").read_text()); i = Path(f).with_suffix(".info.json"); q = json.loads(i.read_text()).get("picture", {}) if i.exists() else {}; at = side_by_side.places(j)
    w, h = j.get("width", 0), j.get("height", 0)
    a, b = next((v for name, v in at.items() if name != "warm"), (0, 0))
    crop = window_crop(f, w, h, j.get("scale") if j.get("window") else None, (a+b)/2)
    return at, {"fg": q.get("Frame generation", "unknown"), "kind": q.get("Kind of frame generation", "unknown"),
                "rate": round(j["pictures"] / j["seconds"], 1) if j.get("seconds") and j.get("pictures") else None,
                "crop": crop, "height": h}


def raw(out, S, more=""):
    """The numbers behind the page: data/N-NAME-runK/ with every picture time, the usage samples and info.json."""
    for n, s in enumerate(S, 1):
        for k, r in enumerate(s.pop("raw")):
            d = out / "data" / f"{n}-{re.sub(r'[^A-Za-z0-9]+', '-', s['name']).strip('-').lower() or 'game'}{more}-run{k + 1}"; d.mkdir(parents=True)
            (d / "pictures.csv").write_text("place,picture,ms\n" + "".join(f"{p},{i},{w}\n" for p, F in r["frames"].items() for i, w in enumerate(F)))
            if r["bad"]: (d / "failures.json").write_text(json.dumps(r["bad"]))
            (d / "info.json").write_text(json.dumps(r["info"], indent=1))
            if r["usage"]: (d / "usage.jsonl").write_text(r["usage"])
            if r["shown"]: (d / "shown.csv").write_text("place,shown_fps,made_percent,uneven_ms,longest_1_percent_ms\n" + "".join(f"{p},{q['shown']:.2f},{q['made']:.1f},{q['uneven']:.2f},{q['gap99']:.2f}\n" for p, q in r["shown"].items()))
    (out / "data" / "README.txt").write_text("pictures.csv: time of every picture from its place's first moment, in milliseconds (the page leaves out the first second of a place).\nshown.csv: what reached the screen at each place.\nusage.jsonl: once a second, GPU time and processor cores as macOS counts them, and when each place began.\ninfo.json: machine, build, flags and settings of the run.\n")


def unfair(S, notes):
    N = list(notes)
    archived = [s["name"] for s in S if s["archive"]]
    if archived:
        N.append("Saved results for " + ", ".join(archived) + " use rounded picture times. This can change the time below 30 FPS. Shown FPS ranges can only use differences between runs. The original logs are needed to repeat all run checks.")
    for s in S:
        N += [f"{s['name']}, {b}. This run does not count." for b in s["bad"]]
        if any(not x["mains"] for x in s["state"]): N.append(f"{s['name']} ran on battery for a part.")
        if any(x["heat"] for x in s["state"]): N.append(f"The Mac was hot while {s['name']} ran, so macOS may have slowed it down.")
        if any(x["others_gpu"] > 20 for x in s["state"]): N.append(f"Other programs used the GPU while {s['name']} ran (more than 20 ms a second).")
    if len(S) > 1:
        for g, k in (("Machine", "Mac"), ("Machine", "Chip"), ("Machine", "macOS"), ("Machine", "Power mode"), ("What was drawn", "Drawn size"), ("What was drawn", "Shown size"), ("What was drawn", "Upscaler"), ("What was drawn", "Frame generation"),
                     ("What was drawn", "Frame limit"), ("Game", "Game version"), ("Game", "Save")):
            v = [s["details"][g].get(k, "unknown") for s in S]
            if len(set(v)) > 1: N.append(f"{k}: " + ", ".join(f"{x} ({s['name']})" for x, s in zip(v, S)) + ".")
        for s in S:
            n = s["details"]["Shaders"].get("Shaders built while playing the route", "unknown")
            if any(x.isdigit() and int(x) > 20 for x in n.split(" / ")): N.append(f"{s['name']} still built shaders on the route ({n}), which makes stutters.")
        once = [s["name"] for s in S if s["typical"] and len(s["typical"]["each"]) == 1]
        if once: N.append(f"Only one run counted: {', '.join(once)}. There is no repeat to check how much the result varies.")
    return N


def steps_for(file, places):
    steps = json.loads(Path(file).read_text())["places"]; out = {}
    for p, rows in steps.items():
        if p not in places: sys.exit(f"Unknown place in GPU steps: {p}")
        if any(not isinstance(n, str) or not isinstance(t, (int, float)) or not math.isfinite(t) or t < 0 for n, t in rows):
            sys.exit(f"Expected a step name and a non-negative time at {p}")
        rows.sort(key=lambda row: -row[1])
        if rows: out[p] = rows[:7] + [["All others", sum(t for _, t in rows[7:])]]
    return out


def history_rows(file):
    rows = json.loads(Path(file).read_text())
    if not isinstance(rows, list): sys.exit("History must be a list of versions.")
    for r in rows:
        if not isinstance(r, dict) or not {"version", "date", "commit", "route", "typical", "worst"} <= r.keys():
            sys.exit("Missing version, date, commit, route or FPS in history.")
        for k in ("typical", "worst"):
            a, b = r.get(k + "_range") or (r[k], r[k])
            if not all(isinstance(x, (int, float)) and math.isfinite(x) for x in (a, b, r[k])) or not 0 <= a <= r[k] <= b:
                sys.exit(f"Check the {k} FPS and range for version {r['version']}.")
    return rows


def entry(s):
    if s["bad"] or not s["typical"] or not s["worst"]: sys.exit("Cannot add an incomplete run to history.")
    b = s["details"]["Build"]
    if any(" / " in b.get(k, "") for k in ("Version", "Commit")): sys.exit("Use just one build for a history entry.")
    row = {"version": b.get("Version", "unknown"), "date": s["date"] or "unknown", "commit": b.get("Commit", "unknown")[:8], "route": G.PLACES["version"]}
    for k in ("typical", "worst"): row[k] = s[k]["fps"]; row[k + "_range"] = s[k]["range"]
    return row


def extra_runs(extra, file, names):
    run = extra[0][1].split(",")[0]
    d = Path(run) if (Path(run) / "pictures.csv").exists() else G.find(run)
    if not file: file = next((p for p in (d / "extra.json", d.parent / "extra.json", Path("extra.json"), G.HERE / "extra.json") if p.is_file()), None)
    if not file: sys.exit("Give the rarer places in extra.json beside the runs or use --extra-file.")
    route = json.loads(Path(file).read_text())
    if not route["places"] or len({p["name"] for p in route["places"]}) != len(route["places"]): sys.exit("Give each extra place a different name.")
    for p in route["places"]: p.update(weight=1, worst=False)
    sides = [side(name, runs, route) for name, runs in extra]
    return sides, {"version": route["version"], "places": route["places"], "notes": unfair(sides, ()),
        "sides": [dict(i=names.index(s["name"]), score=s["typical"], places=s["places"], spread=s["spread"],
                       frames=s["frames"], started=s["started"], valid=s["valid"]) for s in sides]}


def still(film, t, quality=5, width=480, crop=0):
    """Seek once for a film. Make smaller copies from the resulting JPEG in memory."""
    source = isinstance(film, bytes)
    read = ["-i", "pipe:0"] if source else ["-ss", f"{t:.4f}", "-i", str(film)]
    filters = (f"crop=iw:ih-{crop}:0:{crop}:exact=1," if crop else "") + f"scale={width}:{width * 9 // 16}"
    try:
        r = subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-hwaccel", "none", "-threads", "1", *read,
            "-frames:v", "1", "-an", "-filter_threads", "1", "-vf", filters, "-c:v", "mjpeg", "-threads", "1",
            "-q:v", str(quality), "-f", "image2pipe", "-"], input=film if source else None, capture_output=True, timeout=12)
        if not r.returncode and r.stdout.startswith(b"\xff\xd8"): return "data:image/jpeg;base64," + base64.b64encode(r.stdout).decode()
    except (OSError, subprocess.TimeoutExpired): pass


def add_stills(D, out, quality=5):
    if not shutil.which("ffmpeg"): return
    for s in (s for s in D["sides"] if "film" in s):
        cuts = s.pop("cuts")
        film = out / s["film"]
        crop = s["film_info"]["crop"]
        s["stills"] = {}
        for p in [*D["places"], *((D["extra"] or {}).get("places", []))]:
            name = p["name"]
            if name not in cuts: continue
            start, end = cuts[name]
            offset = p.get("still", (end - start) / 2)
            if not 0 <= offset < end - start: continue
            hero = name == D["hero"] and "cover" not in D
            image = still(film, start + offset, quality, 1600 if hero else 800, crop)
            if image:
                if hero:
                    D["cover"] = image
                    image = still(jpeg(image), 0, quality, 800) or image
                s["stills"][name] = image
        for m in s["slow"]:
            if m["place"] not in cuts: continue
            start, end = cuts[m["place"]]
            if start + m["second"] < end:
                t = min(start + m["second"] + .5, end - .01)
                image = still(film, t, quality, 640, crop)
                if image: m["still"] = image


def jpeg(image):
    return base64.b64decode(image.split(",", 1)[1])


def render(D):
    data = json.dumps(D, separators=(",", ":"), allow_nan=False).replace("<", "\\u003c")
    html = (G.HERE / "report.html").read_text()
    if html.count("/*DATA*/null") != 1: sys.exit("The report template needs one data placeholder.")
    page = html.replace("/*DATA*/null", data).encode()
    if not D.get("small") or len(page) < 3_000_000: return page
    # Keep every picture time even when there are many runs.
    packed = base64.b64encode(gzip.compress(data.encode(), compresslevel=5, mtime=0)).decode()
    read = """JSON.parse(await new Response(new Blob([Uint8Array.from(atob('%s'),x=>x.charCodeAt(0))]).stream().pipeThrough(new DecompressionStream('gzip'))).text())""" % packed
    return html.replace("<script>", "<script>(async()=>{").replace("</script>", "})();</script>").replace("/*DATA*/null", read).encode()


def phone(D, out):
    d = copy.deepcopy(D); d["small"] = True
    for p in d["places"]: p["film"] = None
    for s in d["sides"]: s.pop("film", None)
    # Always start with the original JPEG, even on the last compression pass.
    for quality in (6, 14, 25, 31):
        if "cover" in D:
            d["cover"] = still(jpeg(D["cover"]), 0, quality, 1600) or D["cover"]
        for src, dst in zip(D["sides"], d["sides"]):
            for name, image in src.get("stills", {}).items():
                dst["stills"][name] = still(jpeg(image), 0, quality, 480) or image
            for m, n in zip(src["slow"], dst["slow"]):
                if "still" in m: n["still"] = still(jpeg(m["still"]), 0, quality, 480) or m["still"]
        page = render(d)
        if len(page) < 3_000_000: return page
    pictured = [s for s in d["sides"] if s.get("stills")]
    for s in reversed(pictured[1:]):
        s.pop("stills", None)
        for m in s["slow"]: m.pop("still", None)
        page = render(d)
        if len(page) < 3_000_000: return page
    d.pop("cover", None)
    for s in d["sides"]:
        for m in s["slow"]: m.pop("still", None)
    page = render(d)
    if len(page) < 3_000_000: return page
    sys.exit("The phone page is still 3 MB or more. Use fewer runs or leave out --stills.")


def build(out, games, notes=(), mixed=False, without=(), *, stills=False, steps=(), history=None, append_history=None,
          extra=(), extra_file=None, small=None, short=(), hero=None, also_places=None):
    """games: [(name, runs, film or None)], the main comparison; without: a second set of the same games with frame generation off, while it was on in the main one. mixed: also when it was not the same in all of a set."""
    names = [name for name, *_ in games]
    route = G.PLACES["places"]
    if not 1 <= len(names) <= 8: sys.exit("Give one to eight games.")
    if len(set(names)) != len(names): sys.exit("Give each game a different name.")
    for group in (steps, extra, short):
        if len(dict(group)) != len(group) or set(dict(group)) - set(names): sys.exit("Use each --game name at most once for --steps, --short or --extra.")
    if not hero: hero = next((p["name"] for p in route if p["worst"]), route[0]["name"])
    if hero not in {p["name"] for p in route}: sys.exit(f"Unknown opening place: {hero}")
    out = Path(out)
    targets = [Path(p).resolve() for p in (out / "index.html", small, append_history) if p]
    if (out / "data").is_symlink(): sys.exit("Choose an output folder without a data link.")
    if len(set(targets)) < len(targets): sys.exit("Give the report, phone page and history different names.")
    for _, runs, *_ in [*games, *without, *extra]:
        if any((out / "data").resolve() in Path(r).resolve().parents for r in runs.split(",")): sys.exit("Choose an output folder away from the input runs.")
    S = [side(name, runs) for name, runs, _ in games]; cut = []; N2 = []; second = None
    for name, label in dict(short).items(): S[names.index(name)]["short"] = label
    also = None
    if also_places:
        old = json.loads(Path(also_places).read_text())
        also = {"version": old["version"], "count": len(old["places"]), "sides": []}
        for name, runs, _ in games:
            s = side(name, runs, old)
            also["sides"].append({k: s[k] for k in ("typical", "worst", "bad")})
    if without:
        by = {g[0]: g[1] for g in without}
        if set(by) != {g[0] for g in games} or len(by) != len(without): sys.exit("No report: the runs without frame generation need the same games as the others: " + ", ".join(g[0] for g in games))
        second = [side(g[0], by[g[0]]) for g in games]
    moments(S)
    for name, file in steps:
        s = S[names.index(name)]; s["steps"] = steps_for(file, s["places"])
    extras, rare = extra_runs(extra, extra_file, names) if extra else ([], None)
    if extras and (why := state_of(extras)):
        if not mixed: sys.exit(f"No report: {why}.")
        rare["notes"].append(why)
    past = []
    if append_history:
        path = Path(append_history)
        updated = (history_rows(path) if path.exists() else []) + [entry(S[0])]
        past = updated
    if history and (not append_history or Path(history).resolve() != path.resolve()): past = history_rows(history)
    films = [film_of(f) if f and Path(f).is_file() and Path(f).with_suffix(".json").is_file() else None for *_, f in games]; seen = {f[1]["fg"] for f in films if f}
    why = state_of(S, "on" if without else None) or (state_of(second, "off") if without else None) or ("the films differ in frame generation: " + ", ".join(sorted(seen)) if len(seen) > 1 else None)
    if why:
        if not mixed: sys.exit(f"No report: {why}. Measure again, or add --mixed-frame-generation.")
        N2.append(why[0].upper() + why[1:] + ".")
    out.mkdir(parents=True, exist_ok=True)
    for i, (s, (*_, f)) in enumerate(zip(S, games)):
        if not films[i]: continue
        cut.append(films[i][0]); s["film_info"] = films[i][1]; to = out / f"film-{i + 1}{Path(f).suffix}"
        if stills: s["cuts"] = films[i][0]
        if to.resolve() == Path(f).resolve(): s["film"] = to.name; continue
        if to.exists(): to.unlink()
        if subprocess.run(["cp", "-c", f, to], capture_output=True).returncode: sys.exit(f"Could not clone {f}. Choose a folder on the same volume.")
        s["film"] = to.name
    def against(get, group=S):
        return [None] + [verdict(get(group[0]), get(s)) for s in group[1:]]
    P = []
    for p in route:
        name = p["name"]
        take = lambda s: s["places"][name]
        durations = [c[name][1] - c[name][0] for c in cut if name in c]
        has_film = cut and len(durations) == len(cut) and min(durations) > 0
        P.append(dict(p, typical=p["weight"] > 0, seconds=min(durations) if has_film else p["seconds"],
                      film=[c[name][0] for c in cut] if has_film else None,
                      diff=against(take), offdiff=second and against(take, second)))
    shutil.rmtree(out / "data", ignore_errors=True); raw(out, S)
    if second: raw(out, second, "-without-frame-generation")
    if extras: raw(out, extras, "-extra")
    N = unfair(S, notes)
    if N2 and not any(x.startswith("Frame generation:") for x in N): N += N2
    if second: N += ["Without frame generation: " + x for x in unfair(second, ()) if x not in N]
    if cut and any(not p["film"] for p in P): N.append("Not in every film: " + ", ".join(p["title"] for p in P if not p["film"]) + ".")
    D = {"version": G.PLACES["version"], "places": P, "hero": hero, "headline": headline(S), "also": also, "paths": camera_paths(P),
         "sides": [{k: v for k, v in s.items() if k not in ("state", "bad")} for s in S], "unfair": N,
         "off": second and [{**{k: s[k] for k in ("typical", "worst", "places", "started", "valid", "use")}, "cost": {k: verdict(s[k], o[k]) for k in ("typical", "worst")}} for o, s in zip(S, second)],
         "offdiff": second and {k: [None] + [verdict(second[0][k], s[k]) for s in second[1:]] for k in ("typical", "worst")}, "kinds": [s["details"]["What was drawn"].get("Kind of frame generation", "unknown") for s in S],
         "state": generation(S), "off_state": second and generation(second), "made": max(s["date"] for s in S) or "unknown",
         "extra": rare, "history": [r for r in past if r["route"] == G.PLACES["version"]],
         "omitted": [r["version"] for r in past if r["route"] != G.PLACES["version"]],
         "diff": {k: against(lambda s: s[k]) for k in ("typical", "worst")}}
    if stills: add_stills(D, out)
    for s in D["sides"]: s.pop("cuts", None)
    (out / "index.html").write_bytes(render(D))
    if small:
        small = Path(small); small.parent.mkdir(parents=True, exist_ok=True); small.write_bytes(phone(D, out))
    if append_history:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(updated, indent=2) + "\n")
    return D


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter); p.add_argument("out")
    p.add_argument("--game", nargs="+", action="append", required=True, metavar="NAME RUNS [FILM]"); p.add_argument("--note", action="append", default=[])
    p.add_argument("--without-frame-generation", nargs=2, action="append", default=[], metavar=("NAME", "RUNS"), help="a second, smaller set: runs of the same games with frame generation off; then the runs of --game must have it on")
    p.add_argument("--mixed-frame-generation", action="store_true", help="make the page although frame generation was not the same in a set; the page says so")
    p.add_argument("--stills", action="store_true", help="include JPEGs from the films when ffmpeg is available")
    p.add_argument("--short", nargs=2, action="append", default=[], metavar=("NAME", "SHORT"), help="short name on charts and pictures")
    p.add_argument("--hero", metavar="PLACE", help="place name for the opening picture")
    p.add_argument("--also-places", metavar="FILE.json", help="score the same laps on a second route for the fairness notes")
    p.add_argument("--steps", action="append", nargs=2, default=[], metavar=("NAME", "FILE.json"), help="GPU times from a separate run")
    p.add_argument("--history", metavar="FILE.json", help="show earlier versions on this route")
    p.add_argument("--append-history", metavar="FILE.json", help="add the first game's result to this history and show it")
    p.add_argument("--extra", action="append", nargs=2, default=[], metavar=("NAME", "RUNS"), help="score a separate set of rarer places")
    p.add_argument("--extra-file", metavar="FILE.json", help="where to find extra.json")
    p.add_argument("--small", metavar="OUT.html", help="also make one phone page without films")
    a = p.parse_args()
    if any(len(g) not in (2, 3) for g in a.game): p.error("--game takes a name, runs and perhaps a film")
    if len(a.game) > 8: p.error("eight games at most")
    build(a.out, [(*g, None)[:3] for g in a.game], a.note, a.mixed_frame_generation, a.without_frame_generation,
          stills=a.stills, steps=a.steps, history=a.history, append_history=a.append_history, extra=a.extra, extra_file=a.extra_file, small=a.small,
          short=a.short, hero=a.hero, also_places=a.also_places)
    print(Path(a.out) / "index.html")
