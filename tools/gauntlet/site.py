#!/usr/bin/env python3
"""Add a Gauntlet report to a static site or check the public files."""
import argparse
from html import escape
import json
import math
from pathlib import Path
import re
import subprocess
import tempfile
from urllib.parse import urlsplit

import publish
import youtube


METRICS = (("worst", "Hard places"), ("typical", "Typical play"))


def game_named(games, name):
    return next((g for g in games if any(g[k].lower().startswith(name) for k in ("name", "short"))), None)


def summary(name, data, unlisted=False):
    games = []
    for side in data["sides"]:
        build = side.get("details", {}).get("Build", {})
        game = dict(name=side["name"], short=side["short"], version=build.get("Version"),
                    commit=build.get("Commit"))
        for key, _ in METRICS:
            score = side.get(key)
            game[key] = {"fps": score["fps"], "range": score.get("range")} if score else None
        games.append(game)
    ours = game_named(games, "xnative") or games[0]
    return dict(name=name, version=ours["version"] or name, commit=ours["commit"],
                date=data.get("made", ""), route=data.get("version"), hero=f"{name}/cover.jpg",
                headline=data["headline"], link=f"{name}/index.html", games=games, video=data["video"], unlisted=unlisted,
                label=data.get("label"), note=data.get("note"), state=data.get("state"))


def text(value):
    return escape(str(value))


def label(entry):
    version = str(entry["version"])
    if version.isdecimal():
        return "v" + version
    return text(entry["name"])


def number(score):
    return f'{score["fps"]:.1f}' if score else "–"


def detail(score):
    if not score:
        return "No valid run"
    bounds = score.get("range")
    return text(score["fps"]) + (f' ({text(bounds[0])}–{text(bounds[1])})' if bounds else "")


def scores(entry):
    groups = []
    state = f", frame generation {entry['state']}" if entry.get("state") in ("on", "off") else ""
    for key, title in METRICS:
        rows = []
        for i, game in enumerate(entry["games"]):
            score = game[key]
            rows.append(f'<div class="score" style="--color:var(--c{i})" title="{detail(score)}">'
                        f'<b>{number(score)}</b><span>{text(game["short"])}</span></div>')
        groups.append(f'<section><h2>{title} <small>Native FPS{state}</small></h2>'
                      f'<div class="values">{"".join(rows)}</div></section>')
    return "".join(groups)


def card(entry):
    game = game_named(entry["games"], "xnative") or entry["games"][0]
    return f"""<a class="card" href="{entry['link']}">
      <img src="{entry['hero']}" alt="" loading="lazy">
      <div><span>{label(entry)} · Route {text(entry['route'])} · {text(entry['date'])}</span>
      <h3>{text(entry['headline'])}</h3>
      <span>{number(game['worst'])} hard · {number(game['typical'])} typical · FPS</span></div></a>"""


def plot(entries, games, reference, key, title):
    points = [game[key] if game else None for game in games]
    baseline = reference and reference[key]
    values = [s for s in [*points, baseline] if s]
    high = max([max(s.get("range") or [s["fps"]]) for s in values] + [1])
    ceiling = max(5, math.ceil(high * 1.14 / 5) * 5)
    legend = (f'<span class="level">{text(reference["short"])} · {number(baseline)}</span>'
              if baseline else "")
    heading = f'<h3>{title}{legend}</h3>'
    if len(points) == 1:
        score = points[0]
        width = score["fps"] * 100 / ceiling if score else 0
        tick = f'<i style="left:{baseline["fps"]*100/ceiling:.2f}%"></i>' if baseline else ""
        return f'''<section>{heading}<div class="bar"><div class="track">
          <div style="width:{width:.2f}%"></div>{tick}</div><b>{number(score)}</b></div></section>'''

    # A line needs no zero. Start just below the slowest score, so a gain can be seen.
    # Keep one scale within a plot. A missing result breaks the line.
    floor = max(0, math.floor((min(min(s.get("range") or [s["fps"]]) for s in values) - 2) / 5) * 5) if values else 0
    ceiling = math.ceil((high + 1.5) / 5) * 5
    graph, labels = [], []
    def y(fps):
        return 186 - (fps - floor) * 162 / (ceiling - floor)

    for value in range(floor, ceiling + 1, 5):
        graph.append(f'<path class="grid" d="M0 {y(value)}h1000"/>')
        labels.append(f'<span class="axis" style="top:{y(value)}px">{value:g}</span>')
    if baseline:
        graph.append(f'<path class="ref" d="M0 {y(baseline["fps"])}h1000"/>')
    previous = None
    for i, (entry, score) in enumerate(zip(entries, points)):
        x = (i + .5) / len(entries)
        left = f"left:{x*100:.3f}%"
        labels.append(f'<a href="{entry["link"]}" style="{left}">{label(entry)}</a>')
        if not score:
            previous = None
            continue
        top = y(score["fps"])
        here = f"{x*1000:.2f} {top:.2f}"
        if previous:
            graph.append(f'<path class="trend" d="M{previous}L{here}"/>')
        previous = here
        if score["range"]:
            low, high = score["range"]
            graph.append(f'<path class="range" d="M{x*1000} {y(low)}V{y(high)}"/>')
        labels.append(f'<b title="{detail(score)}" style="{left};top:{top:.2f}px">{number(score)}</b>')
    return f'''<section>{heading}<div class="scroll"><div class="plot" style="min-width:{len(points)*78}px">
      <svg aria-hidden="true" viewBox="0 0 1000 186" preserveAspectRatio="none">{"".join(graph)}</svg>
      {"".join(labels)}</div></div></section>'''


def progress(entries):
    latest = entries[0]
    route = latest["route"]
    same = [e for e in reversed(entries) if route is not None and e["route"] == route] or [latest]
    native = game_named(latest["games"], "xnative")
    ours = native or latest["games"][0]
    product = "xnative" if native else ours["name"].split(",")[0].strip().lower()
    games = [game_named(e["games"], product) for e in same]
    reference = game_named(latest["games"], "winmac")
    if reference is ours:
        reference = None
    caption = f'{text(ours["short"])} · Native FPS · Route {text(route) if route is not None else "unknown"}'
    if len(same) < len(entries):
        caption += " · Other routes excluded"
    charts = "".join(plot(same, games, reference, k, t) for k, t in METRICS)
    rows = []
    for entry in reversed(same):
        for game in entry["games"]:
            rows.append(f'<tr><th>{label(entry)}</th><td>{text(game["short"])}</td>'
                        f'<td>{detail(game["worst"])}</td><td>{detail(game["typical"])}</td></tr>')
    return f"""<p>{caption}</p><div class="plots">{charts}</div>
    <details><summary>Scores and 95% ranges</summary><div class="scroll"><table>
    <thead><tr><th>Report</th><th>Game</th><th>Hard places</th><th>Typical play</th></tr></thead>
    <tbody>{''.join(rows)}</tbody></table></div></details>"""


def render(entries, site_at):
    current = entries[0]
    unlisted = any(e.get("unlisted") for e in entries)   # one such report keeps search engines away from the start page
    older = ""
    if len(entries) > 1:
        older = '<section id="older"><h2>Earlier reports</h2><div class="cards">' + "".join(
            card(e) for e in entries[1:]) + "</div></section>"
    fields = dict(head=publish.page_head("The Gauntlet · Game performance", current["headline"],
                                         current["hero"], site_at, unlisted),
                  hero=current["hero"], link=current["link"], headline=text(current["headline"]),
                  note=f'<p class="note">{text(current["note"])}</p>' if current.get("note") else "",
                  version=text(current.get("label") or "Latest") + " · " + label(current), date=text(current["date"]), route=text(current["route"]),
                  reports='<a href="#older">Reports</a>' if older else "",
                  scores=scores(current), progress=progress(entries), older=older)
    template = Path(__file__).with_name("site.html").read_text(encoding="utf-8")
    return re.sub(r"{{(\w+)}}", lambda m: fields[m[1]], template)


def validate_name(name):
    if (not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9._-]*", name)
            or name.lower() in ("index.html", "reports.json")):
        raise ValueError("Choose a simple report name such as v74.")


def read_index(site):
    index = site / "reports.json"
    for path in (index, site / "index.html", site / ".nojekyll"):
        if path.is_symlink() or (path.exists() and not path.is_file()):
            raise ValueError(f"Expected a regular file at {path}.")
    if not index.exists():
        if (site / "index.html").exists():
            raise ValueError("There is already a start page without a reports.json file.")
        return []
    entries = json.loads(index.read_text(encoding="utf-8"))
    for e in entries:
        name = e["name"]
        validate_name(name)
        if e["hero"] != name + "/cover.jpg" or e["link"] != name + "/index.html":
            raise ValueError(f"Unexpected link in reports.json for {name}.")
    return entries


def order(entry):
    # Use the report date even when an older build is added later.
    return entry["date"], [int(n) for n in re.findall(r"\d+", str(entry["version"]))]


def write_index(path, entries):
    path.write_text(json.dumps(entries, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")


def add(args):
    name = args.name
    validate_name(name)
    src, site = publish.separate(args.report, args.site)
    destination = site / name
    entries = read_index(site)
    known = next((e for e in entries if e["name"].lower() == name.lower()), None)
    if known and (not args.replace or known["name"] != name):
        raise ValueError(f'{known["name"]} already exists. Use its exact name with --replace.')
    if destination.is_symlink() or (destination.exists() and not known):
        raise ValueError(f"Cannot replace an unrelated folder or link at {destination}.")
    if known:
        if args.video is None:
            args.video = known.get("video")
        if destination.exists():
            run_files = "|".join(map(re.escape, publish.RUN_FILES))
            runs = r"data/(README\.txt|[a-z0-9-]*lap-\d+/(" + run_files + "))"
            pattern = r"index\.html|cover\.jpg|pictures/[A-Za-z0-9_-]+-\d+\.webp|" + runs
            for path in publish.files(destination):
                if not re.fullmatch(pattern, str(path.relative_to(destination))):
                    raise ValueError(f"Unrecognised file in {name}: {path.name}")
    site_at = None
    if args.site_at:
        url = urlsplit(args.site_at)
        if (url.scheme not in ("http", "https") or not url.hostname or url.username is not None
                or url.query or url.fragment or any(c.isspace() for c in args.site_at)):
            raise ValueError("Use an absolute HTTP(S) directory for --site-at.")
        site_at = args.site_at.rstrip("/") + "/"
    args.data = not (src / "data").is_symlink() and (src / "data").is_dir()
    site.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".gauntlet-", dir=site.parent) as temp:
        work = Path(temp)
        stage = work / "report"
        data = publish.stage_report(args, stage, site_at and site_at + name + "/", home=True)
        entries = [summary(name, data, args.unlisted)] + [e for e in entries if e["name"] != name]
        entries.sort(key=order, reverse=True)
        public = work / "public"
        public.mkdir()
        write_index(public / "reports.json", entries)
        (public / "index.html").write_text(render(entries, site_at), encoding="utf-8")
        (public / ".nojekyll").touch()
        publish.check(public, args.forbid)
        pairs = [(stage, destination)]
        for filename in ("reports.json", ".nojekyll", "index.html"):
            pairs.append((public / filename, site / filename))
        publish.install(pairs)
    return site / "index.html"


def video(site, name, key):
    validate_name(name)
    page = site / name / "index.html"
    if site.is_symlink() or page.parent.is_symlink() or page.is_symlink():
        raise ValueError("Use a real site and report.")
    entries = read_index(site)
    entry = next((e for e in entries if e["name"] == name), None)
    if not entry or "video" not in entry:
        raise ValueError("Choose a report made with the YouTube publisher.")
    # Keep the original template and preview addresses, even after a tool update.
    source = page.read_text(encoding="utf-8")
    begin = source.index("const D=") + len("const D=")
    data, end = json.JSONDecoder().raw_decode(source, begin)
    if "video" not in data or data["video"] != entry["video"]:
        raise ValueError("The page and reports.json disagree about this film.")
    entry["video"] = data["video"] = key
    literal = json.dumps(data, separators=(",", ":"), allow_nan=False).replace("<", "\\u003c")
    with tempfile.TemporaryDirectory(prefix=".gauntlet-", dir=site.parent) as temp:
        work = Path(temp)
        (work / "index.html").write_text(source[:begin] + literal + source[end:], encoding="utf-8")
        write_index(work / "reports.json", entries)
        publish.check(work)
        publish.install([(work / "index.html", page), (work / "reports.json", site / "reports.json")])
    return page


def upload(site, name, film, privacy="unlisted", site_at=None, forbid=()):
    """Put the film on the owner's channel and its link into the page. The only thing here that uses the network."""
    validate_name(name)
    entry = next((e for e in read_index(site) if e["name"] == name), None)
    if not entry:
        raise ValueError(f"There is no report {name} in this site.")
    publish.check(site, forbid)
    report = site_at.rstrip("/") + f"/{name}/" if site_at else ""
    key = youtube.upload(youtube.Keys(), film, privacy, report=report)
    return video(site, name, key)


def size_report(site):
    total, warnings = 0, []
    for path in publish.files(site, public_root=True):
        size = path.stat().st_size
        total += size
        if size > 50_000_000:
            warnings.append(f"Warning: {path.relative_to(site)} exceeds 50 MB ({size/1e6:.2f} MB).")
    if total > 800_000_000:
        warnings.append("Warning: the site exceeds 800 MB.")
    return "\n".join([f"Site size: {total/1e6:.2f} MB", *warnings])


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    create = commands.add_parser("add", help="publish one version and rebuild the start page")
    create.add_argument("report", type=Path, metavar="REPORT_FOLDER")
    create.add_argument("site", type=Path, metavar="SITE_FOLDER")
    create.add_argument("--name", required=True, help="permanent folder name, for example v74")
    create.add_argument("--replace", action="store_true", help="replace this one published version")
    create.add_argument("--video", type=publish.video_id, metavar="URL_OR_ID")
    create.add_argument("--site-at", metavar="URL", help="absolute site URL for link previews")
    create.add_argument("--forbid", action="append", default=[], metavar="WORD")
    create.add_argument("--unlisted", action="store_true", help="ask search engines to stay away")
    create.add_argument("--label", metavar="TEXT", help='a few words above the result, such as "First test report"')
    create.add_argument("--note", metavar="TEXT", help="how it was measured, and what a reader should know first")
    create.add_argument("--film", type=Path, metavar="FILM_FOLDER", help="made by film.py, for --upload")
    create.add_argument("--upload", action="store_true", help="also put the film on YouTube, unlisted (off by default)")
    send = commands.add_parser("upload", help="put a film on YouTube, unlisted, and its link into the report")
    send.add_argument("site", type=Path, metavar="SITE")
    send.add_argument("name", metavar="NAME")
    send.add_argument("film", type=Path, metavar="FILM_FOLDER")
    send.add_argument("--site-at", metavar="URL", help="the site's address, for the film's description")
    send.add_argument("--forbid", action="append", default=[], metavar="WORD")
    for command in (create, send):
        command.add_argument("--public", action="store_true", help="everyone can find the uploaded film")
    attach = commands.add_parser("video", help="attach a YouTube film to a published report")
    attach.add_argument("site", type=Path, metavar="SITE")
    attach.add_argument("name", metavar="NAME")
    attach.add_argument("video", type=publish.video_id, metavar="URL_OR_ID")
    check = commands.add_parser("check", help="check privacy and size")
    check.add_argument("site", type=Path, metavar="SITE")
    check.add_argument("--forbid", action="append", default=[], metavar="WORD")
    args = parser.parse_args(argv)
    privacy = "public" if getattr(args, "public", False) else "unlisted"
    if args.command == "add":
        if args.upload != bool(args.film) or (args.public and not args.upload) or (args.upload and args.video):
            raise ValueError("An upload needs --film and --upload together, and no --video.")
        page = add(args)
        if args.upload:
            upload(args.site, args.name, args.film, privacy, args.site_at, args.forbid)
        return page
    if args.command == "upload":
        return upload(args.site, args.name, args.film, privacy, args.site_at, args.forbid)
    if args.command == "video":
        return video(args.site, args.name, args.video)
    publish.check(args.site, args.forbid)
    return "Privacy check passed. " + size_report(args.site)


if __name__ == "__main__":
    try:
        print(main())
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError, youtube.Problem) as e:
        raise SystemExit(f"Cannot publish: {e}")
