#!/usr/bin/env python3
"""Prepare a finished Gauntlet report for a static host without changing the report."""
import argparse
import base64
import getpass
import html
import json
import math
import re
import socket
import subprocess
import tempfile
from pathlib import Path
from urllib.parse import urlsplit, parse_qs

import report


def read_page(page):
    if page.is_symlink():
        raise ValueError("The report page must be a regular file.")
    text = page.read_text(encoding="utf-8")
    match = re.search(r"\bconst\s+D\s*=\s*", text)
    if not match:
        raise ValueError("No Gauntlet data in index.html.")
    # Read only the literal data. Never run scripts from a report.
    data, _ = json.JSONDecoder().raw_decode(text, match.end())
    if data.get("small") or "clips" in data or "video" in data:
        raise ValueError("Use the original full report with its films.")
    return data


def video_id(value):
    if not value:
        return None
    if re.fullmatch(r"[A-Za-z0-9_-]{11}", value):
        return value
    url = urlsplit(value)
    path = url.path.strip("/").split("/")
    key = ""
    if url.hostname == "youtu.be" and len(path) == 1:
        key = path[0]
    elif url.hostname in ("www.youtube.com", "youtube.com", "m.youtube.com", "www.youtube-nocookie.com"):
        if path == ["watch"]:
            key = parse_qs(url.query).get("v", [""])[0]
        elif len(path) == 2 and path[0] in ("embed", "shorts", "live"):
            key = path[1]
    if url.scheme in ("http", "https") and re.fullmatch(r"[A-Za-z0-9_-]{11}", key):
        return key
    raise ValueError("Give a YouTube URL or an 11-character video ID.")


def number(value, field):
    if not isinstance(value, (int, float)) or not math.isfinite(value) or value < 0:
        raise ValueError(f"Invalid {field} in the report.")
    return value


def recordings(folder, data):
    """Offsets in a place follow the order of the games that have a recording."""
    films = []
    for index, side in enumerate(data["sides"], 1):
        name = side.get("film")
        if not name:
            continue
        if not re.fullmatch(r"[\w .-]+\.(mov|mp4|m4v)", name, re.I):
            raise ValueError("Expected a movie filename inside the report folder.")
        film = folder / name
        if film.is_symlink() or not film.is_file():
            raise ValueError(f"Missing film or link at {name}.")
        info = side["film_info"]
        crop = number(info["crop"], "crop")
        if int(crop) != crop or (info.get("height") and crop >= info["height"]):
            raise ValueError(f"Invalid title bar height for {name}.")
        films.append((index, film, int(crop)))
    seen = set()
    for place in data["places"]:
        key, starts = place["name"], place.get("film")
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_-]*", key) or key.lower() in seen:
            raise ValueError(f"Invalid or repeated place name: {key}")
        seen.add(key.lower())
        if not number(place["seconds"], "duration"):
            raise ValueError(f"Empty place: {key}")
        if starts is None:
            continue
        if len(starts) != len(films):
            raise ValueError(f"Check the film markers at {key}.")
        for start in starts:
            number(start, "start")
    return films


def files(folder, public_root=False):
    for path in sorted(folder.iterdir()):
        if public_root and path.name == ".git":
            continue
        if path.is_symlink():
            raise ValueError(f"Refusing to follow the link {path.name}.")
        if path.is_dir():
            yield from files(path)
        elif path.is_file():
            yield path
        else:
            raise ValueError(f"Expected a regular file at {path.name}.")


# Google's sign-in: its tokens, its client's secret and the files that hold them.
KEYS = [r"ya29\.", r"(?<![\w/+])1//0[\w-]{20}", r"GOCSPX-", r"apps\.googleusercontent\.com", r"client_secret", r"refresh_token",
        r"(?:^|/)(?:client[^/]*|token|uploads)\.json$"]
EMAIL = r"(?<![\w.%+-])[\w.%+-]+@[\w.-]+"
SAVE = re.compile(r"save_play[\w.-]*", re.I)
LOCAL = re.compile(r"(?:file://|[a-z]:[\\/]|(?:^|[\s=(])(?:~/|\.\.?/|/(?!\s)))[^,\n;]*", re.I)
PERSONAL = {"user", "username", "login", "hostname", "host", "machinename", "computername",
            "owner", "email", "runfolder", "rundir", "rundirectory", "runname", "home", "machine"}
DIRECTORY = re.compile(r"(?:^|[_ -])(?:dir|directory|path|folder|file|cache|temp|root|prefix)$", re.I)
FILE_FLAGS = {"XNATIVE_FIRST_PLAY", "XNATIVE_MISSED_LIST", "XNATIVE_CONTROL", "XNATIVE_SHOWN_TSV",
              "WINMAC_SCENE", "WINEPREFIX", "WINEDLLPATH", "--frames-tsv", "--dump-frames"}


def private_field(key):
    field = re.sub("[^a-z0-9]", "", key.lower())
    if field.endswith(("savedir", "savepath", "savefolder", "savename")) or field == "save":
        return "the same save"
    if field in PERSONAL or field.endswith(("hostname", "username", "machinename")):
        return "withheld"
    if DIRECTORY.search(key) or key in FILE_FLAGS:
        return "local"
    return None


def identities():
    host = socket.gethostname()
    return {getpass.getuser(), host, host.split(".")[0]} - {""}


def words(values):
    return "|".join(r"(?<!\w)" + re.escape(x) + r"(?!\w)" for x in sorted(values, key=len, reverse=True) if x)


JPEG = "data:image/jpeg;base64,"


def public_jpeg(value):
    """Drop JPEG comments and application records such as EXIF without changing pixels."""
    raw = base64.b64decode(value[len(JPEG):], validate=True)
    if not raw.startswith(b"\xff\xd8") or not raw.endswith(b"\xff\xd9"):
        raise ValueError("Expected an embedded JPEG.")
    out = bytearray(raw[:2])
    pos = 2
    while pos + 1 < len(raw) and raw[pos] == 255:
        marker = raw[pos + 1]
        if marker in (0xda, 0xd9):  # Start of the picture or end of the file.
            break
        length = int.from_bytes(raw[pos+2:pos+4], "big")
        end = pos + 2 + length
        if length < 2 or end > len(raw):
            raise ValueError("Invalid JPEG header.")
        if marker != 0xfe and not 0xe0 <= marker <= 0xef:
            out.extend(raw[pos:end])
        pos = end
    out.extend(raw[pos:])
    return JPEG + base64.b64encode(out).decode()


class Privacy:
    def __init__(self, forbid=()):
        self.names = identities()
        self.saves = set()
        self.forbid = list(forbid)

    def collect(self, value):
        """Find names in labelled fields before replacing them in notes and flags."""
        if isinstance(value, list):
            for item in value:
                self.collect(item)
        if isinstance(value, dict):
            for key, item in value.items():
                if isinstance(item, str) and item.lower() not in ("", "unknown", "none", "on", "off", "not set"):
                    kind = private_field(key)
                    if kind == "the same save":
                        self.saves.update(item.split(" / "))
                    elif kind == "withheld":
                        self.names.add(item)
                elif isinstance(item, (list, dict)):
                    self.collect(item)

    def prepare(self):
        # The field label and a generic placeholder can both be the word "save".
        self.saves = {s for s in self.saves if s.lower() not in ("save", "unknown", "the same save")}
        self.names.discard("")
        self.names_re = re.compile(words(self.names) or r"(?!)", re.I)
        self.save_re = re.compile(words(self.saves) or r"(?!)", re.I)
        self.save_label = "the same save" if len(self.saves) <= 1 else "save name withheld"
        checks = [r"/Users/", r"/Volumes/", r"/private/", r"/home/", r"file://", r"save_play", EMAIL, *KEYS,
                  words(self.names | self.saves), *(re.escape(x) for x in self.forbid)]
        self.check_re = re.compile("|".join(x for x in checks if x), re.I)

    def clean(self, value, key=""):
        if isinstance(value, dict):
            return {self.clean(k): self.clean(v, k) for k, v in value.items()}
        if isinstance(value, list):
            return [self.clean(v, key) for v in value]
        if not isinstance(value, str):
            return value
        if value.startswith(JPEG):
            return public_jpeg(value)
        kind = private_field(key)
        if key == "WINMAC_REVISION":
            value = value.split(" (")[0]
        if kind == "local" and value.lower() in ("on", "off", "0", "1"):
            return value
        if kind and value.lower() not in ("", "unknown", "none", "not set"):
            return self.save_label if kind == "the same save" else kind
        value = self.save_re.sub(self.save_label, value)
        value = SAVE.sub(self.save_label, value)
        value = re.sub(EMAIL, "withheld", value)
        value = self.names_re.sub("withheld", value)
        return LOCAL.sub(" local", value)

    def check(self, name, text):
        match = self.check_re.search(text)
        if match:
            raise ValueError(f"Privacy check failed in {name}: {match.group()}")


def check_webp(path):
    # A still from cwebp has only image data. Reject EXIF, XMP and other payloads.
    with path.open("rb") as stream:
        header = stream.read(20)
    size = path.stat().st_size
    if (header[:4] != b"RIFF" or header[8:16] not in (b"WEBPVP8 ", b"WEBPVP8L")
            or int.from_bytes(header[4:8], "little") + 8 != size
            or (int.from_bytes(header[16:20], "little") + 1) // 2 * 2 + 20 != size):
        raise ValueError(f"Privacy check failed in {path.name}: invalid WebP or extra metadata")


def check(folder, forbid=(), privacy=None):
    if folder.is_symlink() or not folder.is_dir():
        raise ValueError(f"Expected a real folder at {folder}.")
    if privacy is None:
        privacy = Privacy(forbid)
        privacy.prepare()
    for path in files(folder, public_root=True):
        name = str(path.relative_to(folder))
        privacy.check(name, name)
        if path.suffix == ".webp":
            check_webp(path)
        elif path.name == "cover.jpg":
            raw = path.read_bytes()
            value = JPEG + base64.b64encode(raw).decode()
            if public_jpeg(value) != value:
                raise ValueError(f"Privacy check failed in {name}: unexpected JPEG metadata")
        else:
            text = path.read_text(encoding="utf-8")
            privacy.check(name, text)
            if path.suffix in (".json", ".jsonl", ".html"):
                # JSON can spell a letter as a Unicode escape.
                decoded = re.sub(r"\\u([a-fA-F0-9]{4})", lambda m: chr(int(m[1], 16)), text)
                decoded = html.unescape(decoded.replace(r"\/", "/"))
                if decoded != text:
                    privacy.check(name, decoded)


RUN_FILES = {"info.json", "failures.json", "pictures.csv", "shown.csv", "usage.jsonl"}


def raw_files(folder, privacy, include):
    """Give exported runs neutral folder names and copy only the report's own formats."""
    if folder.is_symlink():
        raise ValueError("Refusing to follow a data link.")
    if not folder.is_dir():
        if include:
            raise ValueError("This report has no data folder.")
        return []
    jobs = []
    for index, run in enumerate(sorted(folder.iterdir()), 1):
        if run.is_symlink():
            raise ValueError("Refusing to follow a link in data.")
        if run.name == "README.txt":
            if include:
                jobs.append((run, Path(run.name)))
            continue
        if not run.is_dir():
            continue
        privacy.names.add(run.name)
        match = re.fullmatch(r"(\d+)-.*?(-without-frame-generation|-extra)?-run(\d+)", run.name)
        dest = f"game-{match[1]}{match[2] or ''}-lap-{match[3]}" if match else f"lap-{index}"
        for src in run.iterdir():
            if src.is_symlink():
                raise ValueError("Refusing to follow a link in a run.")
            if src.name == "info.json":
                privacy.collect(json.loads(src.read_text()))
            if include and src.name in RUN_FILES:
                jobs.append((src, Path(dest) / src.name))
    return jobs


def write_data(jobs, folder, privacy):
    for src, sub in jobs:
        dest = folder / sub
        dest.parent.mkdir(parents=True, exist_ok=True)
        if dest.exists():
            raise ValueError(f"Repeated run at {sub}.")
        text = src.read_text(encoding="utf-8")
        if src.suffix == ".json":
            text = json.dumps(privacy.clean(json.loads(text)), indent=1, ensure_ascii=False) + "\n"
        elif src.suffix == ".jsonl":
            text = "".join(json.dumps(privacy.clean(json.loads(line)), ensure_ascii=False) + "\n"
                           for line in text.splitlines() if line.strip())
        else:
            text = privacy.clean(text)
        dest.write_text(text, encoding="utf-8")


def page_head(title, description, cover, site_at=None, unlisted=False):
    title, description = html.escape(title), html.escape(description)
    image = html.escape((site_at or "") + cover)
    url = f'<meta property="og:url" content="{html.escape(site_at)}">\n' if site_at else ""
    robots = '<meta name="robots" content="noindex, nofollow">\n' if unlisted else ""
    return f"""<title>{title}</title>
{robots}<meta name="description" content="{description}">
<meta property="og:type" content="website">
<meta property="og:title" content="{title}">
<meta property="og:description" content="{description}">
{url}<meta property="og:image" content="{image}">
<link rel="icon" href="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 40 40'%3E%3Crect width='40' height='40' rx='9' fill='%230b0e11'/%3E%3Cpath fill='%23338ced' d='M6 10h28v8H6z'/%3E%3Cpath fill='%23e76624' d='M6 22h21v8H6z'/%3E%3C/svg%3E">"""


def render(data, site_at=None, home=False, unlisted=False):
    title = "The Gauntlet · " + " vs ".join(s["short"] for s in data["sides"])
    description = (f"{data['headline']}. Compare native FPS and frame times across "
                   f"{len(data['places'])} places on the same route.")
    head = page_head(title, description, "cover.jpg", site_at, unlisted)
    page = report.render(data).replace(b"<title>The Gauntlet</title>", head.encode(), 1)
    if home:
        page = page.replace(b'class="wrap split mast">THE GAUNTLET',
                            b'class="wrap split mast"><a href="../index.html">THE GAUNTLET' + b"</a>", 1)
    return page


def picture(film, time, crop, target):
    png = subprocess.check_output(["ffmpeg", "-nostdin", "-v", "error", "-hwaccel", "none",
        "-threads", "1", "-ss", f"{time:.9f}", "-i", str(film), "-frames:v", "1", "-an",
        "-filter_threads", "1", "-vf", f"crop=iw:ih-{crop}:0:{crop}:exact=1,scale=1920:1080:flags=lanczos",
        "-map_metadata", "-1", "-threads", "1", "-c:v", "png", "-f", "image2pipe", "-"])
    if not png:
        raise ValueError(f"No picture at {time} seconds in {film.name}.")
    subprocess.run(["cwebp", "-quiet", "-metadata", "none", "-q", "90", "-o", str(target), "--", "-"],
                   input=png, check=True)


def pictures(src, data, stage):
    films = recordings(src, data)
    for place in data["places"]:
        starts = place.pop("film", None)
        if not starts:
            continue
        key = place["name"]
        offset = number(place.get("still", place["seconds"]/2), "still")
        if offset >= place["seconds"]:
            raise ValueError(f"Still outside {key}.")
        for (i, film, crop), start in zip(films, starts):
            side = data["sides"][i-1]
            path = f"pictures/{key}-{i}.webp"
            (stage / "pictures").mkdir(exist_ok=True)
            picture(film, start + offset, crop, stage / path)
            side.setdefault("pictures", {})[key] = path
            small = side.setdefault("stills", {})
            if not small.get(key):
                small[key] = report.still(stage / path, 0, width=800)
            if key == data["hero"] and not data.get("cover"):
                data["cover"] = report.still(stage / path, 0, width=1600)
    for side in data["sides"]:
        side.pop("film", None)
    if not data.get("cover"):
        images = {k: v for s in reversed(data["sides"]) for k, v in s.get("stills", {}).items() if v}
        data["cover"] = images.get(data["hero"]) or next(iter(images.values()), None)
    if not data["cover"]:
        raise ValueError("No cover picture or film in this report.")
    (stage / "cover.jpg").write_bytes(report.jpeg(public_jpeg(data["cover"])))


def stage_report(options, stage, site_at=None, home=False):
    src = options.report
    data = read_page(src / "index.html")
    privacy = Privacy(options.forbid)
    privacy.collect(data)
    jobs = raw_files(src / "data", privacy, options.data)
    privacy.prepare()
    stage.mkdir()
    write_data(jobs, stage / "data", privacy)
    pictures(src, data, stage)
    data = privacy.clean(data)
    data.update(video=options.video, has_data=options.data, label=getattr(options, "label", None), note=getattr(options, "note", None))
    (stage / "index.html").write_bytes(render(data, site_at, home, getattr(options, "unlisted", False)))
    check(stage, privacy=privacy)
    return data


def separate(src, dest):
    if src.is_symlink() or dest.is_symlink():
        raise ValueError("Use real report and output folders.")
    src, dest = src.resolve(), dest.resolve()
    if src == dest or src in dest.parents or dest in src.parents:
        raise ValueError("Keep the report and output folders separate.")
    return src, dest


def install(pairs):
    """Each staged item lives on the same volume as its destination."""
    moved = []
    try:
        for index, (new, dest) in enumerate(pairs):
            if dest.is_symlink():
                raise ValueError(f"Cannot replace a link at {dest.name}.")
            backup = new.parent / f"backup-{index}"
            if dest.exists():
                dest.rename(backup)
            moved.append((new, dest, backup))
            new.rename(dest)
    except BaseException:
        for new, dest, backup in reversed(moved):
            if dest.exists():
                dest.rename(new)
            if backup.exists():
                backup.rename(dest)
        raise


def publish(options):
    _, out = separate(options.report, options.out)
    if out.exists() and any(out.iterdir()):
        raise ValueError("Choose a new or empty output folder.")
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".gauntlet-", dir=out.parent) as temp:
        stage = Path(temp) / "new"
        stage_report(options, stage)
        install([(stage, out)])
    return out / "index.html"


def arguments(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path, metavar="REPORT_FOLDER")
    parser.add_argument("out", type=Path, metavar="OUT_FOLDER")
    parser.add_argument("--data", action="store_true", help="include the anonymised runs")
    parser.add_argument("--video", type=video_id, metavar="URL_OR_ID")
    parser.add_argument("--forbid", action="append", default=[], metavar="WORD")
    return parser.parse_args(argv)


if __name__ == "__main__":
    try:
        print(publish(arguments()))
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as e:
        raise SystemExit(f"Cannot publish: {e}")

