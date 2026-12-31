#!/usr/bin/env python3
"""Make the upload movie and its accompanying text from a full Gauntlet report."""
import argparse
from contextlib import contextmanager
from dataclasses import dataclass
from decimal import Decimal, ROUND_HALF_UP
import json
import math
import os
from pathlib import Path
import subprocess
import tempfile

import publish
import report


RATE = 60
CLOCK = 60_000_000
WIDTH = 3840
DARK = "0b0e11"
INK = "f3f6f8"
QUIET = "9aa7b1"
BLUE, ORANGE = "429aff", "ff843e"
TINT = ("83c1ff", "ffad73")
ENCODERS = ("libx264", "libx265", "hevc_videotoolbox", "h264_videotoolbox")
FFMPEG = ["ffmpeg", "-nostdin", "-hide_banner", "-v", "error", "-filter_threads", "1"]


def half_seconds(side, place):
    """Match samples() and halfSeconds() in report.html, including exact boundaries."""
    sums = {}
    for run in side["frames"][place["name"]]:
        t = 0
        for ms in run:
            t += ms / 1000
            if t > place["seconds"] + 1e-7:
                break
            slot = max(0, math.ceil(t * 2 - 1e-7) - 1)
            count, elapsed = sums.get(slot, (0, 0))
            sums[slot] = count + 1, elapsed + ms
    return {k: 1000 * count / ms for k, (count, ms) in sums.items() if ms}


def frame(t):
    return math.ceil(t * RATE - 1e-8)


@dataclass
class Part:
    place: dict
    start: float
    end: float
    scores: list

    @property
    def title(self):
        return self.place.get("title") or self.place["name"]

    @property
    def count(self):
        return frame(self.end) - frame(self.start)


def route(data, only=None, seconds=None):
    if seconds is not None and (not math.isfinite(seconds) or seconds <= 0):
        raise ValueError("Give a positive number of seconds.")
    parts, start = [], 0.
    for p in data["places"]:
        if only and p["name"] != only:
            continue
        if not p.get("film"):
            raise ValueError(f"No film markers at {p['name']}.")
        end = start + p["seconds"]
        if seconds is not None:
            end = min(end, seconds)
        scores = [half_seconds(s, p) for s in data["sides"]]
        parts.append(Part(p, start, end, scores))
        if end == seconds:
            break
        start = end
    if not parts:
        raise ValueError(f"Unknown place: {only}")
    return parts


def chapters(parts):
    groups = []
    for part in parts:
        second = math.floor(part.start + 1e-7)
        if groups and second - groups[-1][0] < 10:
            groups[-1][1].append(part.title)
        else:
            groups.append((second, [part.title]))
    if len(groups) > 1 and parts[-1].end - groups[-1][0] < 10:
        _, names = groups.pop()
        groups[-1][1].extend(names)
    return [f"{t//60}:{t%60:02d} " + " / ".join(names) for t, names in groups]


def captions(data, parts):
    sides = data["sides"]
    names = " vs ".join(s["short"] for s in sides)
    machine = sides[0]["details"]["Machine"]
    chip = machine.get("Chip", "")
    title = f"{names} | The Gauntlet" + (f" on {chip}" if chip else "")
    lines = [f"Game performance along route {data['version']} of The Gauntlet.",
             "The numbers come from timed runs. A different run was filmed.",
             "Native FPS counts pictures drawn by the game before frame generation.",
             "The live figures average half a second at a time.", "",
             " · ".join(("macOS " if k == "macOS" else "") + str(machine[k])
                        for k in ("Mac", "Chip", "Memory", "macOS") if k in machine)]
    for s in sides:
        settings = s["details"].get("What was drawn", {})
        lines.extend(["", s["short"]])
        for key in ("Drawn size", "Shown size", "Upscaler", "Frame generation", "Kind of frame generation",
                    "Frame limit", "Vsync", "Console mode"):
            if settings.get(key, "unknown") != "unknown":
                lines.append(f"{key} · {settings[key]}")
        for k, label in (("typical", "Typical play"), ("worst", "Hard places")):
            score = s.get(k)
            if score:
                value = f'{score["fps"]:.1f} native FPS'
                if score.get("shown") is not None:
                    value += f', {score["shown"]:.1f} shown'
            else:
                value = "No valid run"
            lines.append(f"{label} · {value}")
    lines.extend(["", "Full report · [REPORT URL]", "", *chapters(parts)])
    tags = ["The Gauntlet", "game performance", "native FPS", "macOS", chip, *(s["short"] for s in sides)]
    return {"title.txt": title[:100], "description.txt": "\n".join(lines), "tags.txt": ", ".join(filter(None, tags))}


def decoder_args(films, part):
    # Seek to a whole second, keeping the preceding keyframe. Count a new
    # picture at the first output tick on or after its actual presentation time.
    # The time limit starts at that keyframe, so leave room: -frames:v ends it.
    args = [*FFMPEG, "-filter_complex_threads", "1"]
    filters = []
    for i, ((_, movie, crop), start) in enumerate(zip(films, part.place["film"])):
        t = start + frame(part.start) / RATE - part.start
        seek = math.floor(t)
        delay = round((t - seek) * CLOCK)
        args.extend(["-hwaccel", "none", "-threads", "1", "-ss", str(seek), "-noaccurate_seek",
                     "-t", str(part.count/RATE + 15), "-i", str(movie)])
        size = "1920:1080" if len(films) == 2 else "2880:1620"
        filters.append(f"[{i}:v:0]settb=1/{CLOCK},setpts=PTS-{delay},fps=60:start_time=0:round=up,"
                       f"crop=iw:ih-{crop}:0:{crop}:exact=1,scale={size}:flags=lanczos:out_color_matrix=bt709,"
                       f"setsar=1,format=yuv420p[v{i}]")
    filters.append("[v0][v1]hstack=inputs=2:shortest=1[out]" if len(films) == 2
                   else "[v0]pad=3840:1620:480:0:color=0x0b0e11[out]")
    return args + ["-filter_complex", ";".join(filters), "-map", "[out]", "-frames:v", str(part.count),
                   "-an", "-threads", "1", "-c:v", "rawvideo", "-f", "rawvideo", "-"]


def raw_input(width, height):
    return ["-f", "rawvideo", "-pixel_format", "yuv420p", "-video_size", f"{width}x{height}",
            "-framerate", str(RATE), "-threads", "1", "-i", "pipe:0"]


def encoder_args(encoder, duration, target):
    # Keep the last picture only for the remaining fraction of a tick.
    last = frame(duration) - 1
    tail = max(1, round(duration * CLOCK) - last * (CLOCK // RATE))
    timing = f"setts=time_base=1/{CLOCK}:prescale=1:duration=if(eq(N\\,{last})\\,{tail}\\,DURATION)"
    args = [*FFMPEG, *raw_input(WIDTH, 2160), "-an", "-map_metadata", "-1", "-map_metadata:s:v", "-1",
            "-map_chapters", "-1", "-vf", "setparams=range=limited:color_primaries=bt709:color_trc=bt709:colorspace=bt709",
            "-c:v", encoder, "-pix_fmt", "yuv420p", "-bf", "0", "-g", "120",
            "-b:v", "120M", "-color_primaries", "bt709", "-color_trc", "bt709", "-colorspace", "bt709",
            "-fflags", "+bitexact", "-metadata:s:v", "encoder=", "-video_track_timescale", str(CLOCK),
            "-movie_timescale", "1000000", "-bsf:v", timing]
    if encoder in ("libx264", "libx265"):
        args.extend(["-threads", "4", "-preset", "fast", "-maxrate", "150M", "-bufsize", "240M"])
    if encoder == "libx265":
        args.extend(["-x265-params", "pools=4:frame-threads=4:log-level=error:info=0"])
    if encoder in ("libx265", "hevc_videotoolbox"):
        args.extend(["-tag:v", "hvc1"])
    return args + [str(target)]


@contextmanager
def process(args, **pipes):
    with subprocess.Popen(args, **pipes) as proc:
        try:
            yield proc
            if proc.stdin:
                proc.stdin.close()
            if proc.wait():
                raise subprocess.CalledProcessError(proc.returncode, args)
        finally:
            if proc.poll() is None:
                proc.kill()


def compile_art(work):
    exe = work / "draw"
    subprocess.run(["xcrun", "--sdk", "macosx", "clang++", "-std=c++17", "-O2", "-framework", "CoreGraphics",
                    "-framework", "CoreText", "-framework", "CoreFoundation",
                    str(Path(__file__).with_name("film_art.cpp")), "-o", str(exe)],
                   check=True, env={**os.environ, "TMPDIR": str(work)})
    return exe


def planes(buf, height):
    n = WIDTH * height
    view = memoryview(buf)
    return view[:n], view[n:n+n//4], view[n+n//4:]


class Art:
    def __init__(self, proc):
        self.proc = proc

    def draw(self, *args):
        self.proc.stdin.write((" ".join(map(str, args)) + "\n").encode())

    def size(self, width, height):
        self.width, self.height = width, height
        self.draw("size", width, height)
        self.draw("rect", DARK, 0, 0, width, height)

    def text(self, label, x, y, size, limit, colour=INK, align=.5):
        self.draw("text", colour, x, y, size, limit, align, " ".join(str(label).split()))

    def read(self):
        self.draw("show")
        self.proc.stdin.flush()
        buf = bytearray(self.width * self.height * 3 // 2)
        if self.proc.stdout.readinto(buf) != len(buf):
            raise ValueError("Could not draw the film labels.")
        return buf


def header(art, sides, part, index, count, height):
    art.size(WIDTH, height)
    single = len(sides) == 1
    centre = 2570 if single else WIDTH / 2
    art.text(f"THE GAUNTLET     /     {index:02} of {count:02}", centre, height * .31, 52, 1100, QUIET)
    art.text(part.title, centre, height * .62, 116 if not single else 90, 1450)
    for i, side in enumerate(sides):
        x = 604 if not i else WIDTH - 604
        art.text(side["short"], x, height * (.36 if not single else .56), 88, 930, TINT[i])
        art.text("NATIVE FPS", 1400 if single else x, height * (.74 if single else .87), 44, 430, QUIET)
        art.draw("rect", (BLUE, ORANGE)[i], 1920*i, height-10, WIDTH/len(sides), 10)
    art.draw("save")


def display_fps(value):
    # JavaScript's toFixed rounds an exact tie upwards.
    if value is None:
        return "–"
    return str(Decimal(value).quantize(Decimal("0.1"), rounding=ROUND_HALF_UP))


def readout(art, part, slot, height):
    art.draw("restore")
    for i, scores in enumerate(part.scores):
        x = (604 if not i else WIDTH - 604) if len(part.scores) == 2 else 1400
        value = scores.get(slot)
        art.text(display_fps(value), x, height * (.73 if height == 540 else .55),
                 208 if height == 540 else 144, 880, TINT[i])
    return planes(art.read(), height)


LEFT, RIGHT = 164, WIDTH - 70


def chart(art, parts, height):
    art.size(WIDTH, height)
    values = [v for part in parts for scores in part.scores for v in scores.values()]
    peak = math.ceil(max([40, *values]) / 10) * 10
    low = max(0, math.floor(min([25, *values]) / 5) * 5)
    roof, base = 36, height - (141 if height == 540 else 98)
    def y(v):
        return base - (base - roof) * (v-low) / (peak-low)
    def x(t):
        return LEFT + (RIGHT-LEFT)*t/parts[-1].end

    art.draw("rect", "14191e", LEFT, roof, RIGHT-LEFT, base-roof)
    art.draw("rect", "271f1c", LEFT, y(30), RIGHT-LEFT, base-y(30))
    for j, part in enumerate(parts):
        a, b = x(part.start), x(part.end)
        art.draw("rect", "20282f", a, roof, min(x(part.start+1), b)-a, base-roof)
        art.draw("rect", "20282f" if j%2 else "14191e", a+2, base+20, max(1, b-a-4), height-base-40)
        words = part.title.split()
        if len(part.title) > 11 and len(words) > 1:
            split = min(range(1, len(words)), key=lambda k: abs(len(" ".join(words[:k]))-len(part.title)/2))
            lines = [" ".join(words[:split]), " ".join(words[split:])]
        else:
            lines = [part.title]
        for k, line in enumerate(lines):
            size = 34 if height == 540 else 26
            art.text(line, (a+b)/2, (height+base)/2 + size*(k+.35-(len(lines)-1)/2), size, max(1, b-a-24))
    for v in (low, 30, peak):
        art.text(str(v), LEFT-26, y(v)+11, 34, 104, INK if v == 30 else QUIET, 1)
    for i in range(LEFT, RIGHT, 40):
        art.draw("line", QUIET, i, y(30), i+20, y(30), 3)
    for part in parts:
        for i, scores in enumerate(part.scores):
            prev = None
            span = part.end - part.start
            for slot, value in sorted(scores.items()):
                if slot/2 >= span:
                    break
                if not slot:
                    prev = (x(part.start), y(value))
                point = x(part.start+min(span, slot/2+.25)), y(value)
                if prev:
                    art.draw("line", (BLUE, ORANGE)[i], *prev, *point, 8)
                prev = point
            if prev:
                end = min(part.end, part.start + (max(scores)+1)/2)
                art.draw("line", (BLUE, ORANGE)[i], *prev, x(end), prev[1], 8)
    return art.read(), base


def needle(foot, original, old, new, base):
    # Change just the six columns under the playhead.
    for i in range(-3, 3):
        if old is not None:
            prev = slice(18*WIDTH+old+i, (base+12)*WIDTH, WIDTH)
            foot[prev] = original[prev]
        foot[18*WIDTH+new+i:(base+12)*WIDTH:WIDTH] = b"\xeb" * (base-6)


def thumbnail(art, data, films, part, target):
    sides = data["sides"]
    image = data.get("cover") or sides[0].get("stills", {}).get(part.place["name"])
    if not image:
        _, path, crop = films[0]
        image = report.still(path, part.place["film"][0]+part.place["seconds"]/2, 2, 1600, crop)
    if not image:
        raise ValueError("Could not take the thumbnail.")
    art.size(1280, 260)
    art.text("THE GAUNTLET    /    TYPICAL PLAY    /    NATIVE FPS", 640, 63, 36, 1170, QUIET)
    for i, side in enumerate(sides):
        x = (i+.5)*1280/len(sides)
        art.draw("rect", (BLUE, ORANGE)[i], i*1280/len(sides), 0, 1280/len(sides), 7)
        art.text(side["short"], x, 129, 55, 570, TINT[i])
        value = side.get("typical")
        art.text(f'{value["fps"]:.1f}' if value else "–", x, 229, 110, 570)
    band = target.with_suffix(".yuv")
    band.write_bytes(art.read())
    for quality in (2, 4, 7):
        subprocess.run([*FFMPEG, "-y", "-filter_complex_threads", "1", "-threads", "1", "-i", "pipe:0",
            *raw_input(1280, 260)[:-1], str(band), "-filter_complex",
            "[0:v]scale=1280:720:flags=lanczos,crop=1280:460:0:120,format=yuv420p[top];[top][1:v]vstack",
            "-map_metadata", "-1", "-frames:v", "1", "-c:v", "mjpeg", "-threads", "1", "-q:v", str(quality),
            "-f", "image2", "-update", "1", str(target)], input=report.jpeg(image), check=True)
        if 0 < target.stat().st_size < 2_000_000:
            return
    raise ValueError("Thumbnail exceeds 2 MB.")


def movie(art, data, films, parts, encoder, target):
    height = 540 if len(films) == 2 else 270
    duration = parts[-1].end
    original, base = chart(art, parts, height)
    foot = bytearray(original)
    bottom = planes(foot, height)
    body = bytearray(WIDTH * (2160 - 2*height) * 3 // 2)
    middle = planes(body, 2160 - 2*height)
    old = None
    with process(encoder_args(encoder, duration, target), stdin=subprocess.PIPE) as out:
        for j, part in enumerate(parts):
            if not part.count:
                continue
            print(f"{j+1}/{len(parts)}  {part.title}", flush=True)
            header(art, data["sides"], part, j+1, len(parts), height)
            previous = None
            with process(decoder_args(films, part), stdout=subprocess.PIPE) as source:
                for tick in range(frame(part.start), frame(part.end)):
                    if source.stdout.readinto(body) != len(body):
                        raise ValueError(f"Recording ended early at {part.title}.")
                    t = tick / RATE
                    slot = math.floor((t-part.start)*2)
                    if slot != previous:
                        top = readout(art, part, slot, height)
                        previous = slot
                    position = round(LEFT + t/duration*(RIGHT-LEFT))
                    needle(foot, original, old, position, base)
                    old = position
                    for plane in zip(top, middle, bottom):
                        for region in plane:
                            out.stdin.write(region)


def verify(target, duration):
    raw = subprocess.check_output(["ffprobe", "-v", "error", "-show_entries",
        "stream=codec_type,width,height,duration,nb_frames,color_space,color_transfer,color_primaries",
        "-of", "json", str(target)])
    streams = json.loads(raw)["streams"]
    s = streams[0]
    if (len(streams) != 1 or s["codec_type"] != "video" or (s["width"], s["height"]) != (WIDTH, 2160)
            or any(s.get(k) != "bt709" for k in ("color_space", "color_transfer", "color_primaries"))
            or int(s["nb_frames"]) != frame(duration) or abs(float(s["duration"])-duration) > .000002):
        raise ValueError("The finished movie does not match the route or picture format.")


def make(args):
    src, out = publish.separate(args.report, args.out)
    data = publish.read_page(src / "index.html")
    films = publish.recordings(src, data)
    if not 1 <= len(films) <= 2 or len(films) != len(data["sides"]):
        raise ValueError("Give a report with one or two games and one recording per game.")
    privacy = publish.Privacy()
    privacy.collect(data)
    privacy.prepare()
    data = privacy.clean(data)
    parts = route(data, args.only, args.seconds)
    files = captions(data, parts)
    names = [*files, "thumbnail.jpg", "film.mp4"]
    out.mkdir(parents=True, exist_ok=True)
    for name in names:
        path = out / name
        if path.is_symlink() or (path.exists() and not path.is_file()):
            raise ValueError(f"Cannot replace {name}.")
    with tempfile.TemporaryDirectory(prefix=".film-", dir=out.parent) as temp:
        work = Path(temp)
        for name, value in files.items():
            privacy.check(name, value)
            (work / name).write_text(value + "\n", encoding="utf-8")
        with process([str(compile_art(work))], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as draw:
            art = Art(draw)
            thumbnail(art, data, films, parts[0], work / "thumbnail.jpg")
            movie(art, data, films, parts, args.encoder, work / "film.mp4")
        verify(work / "film.mp4", parts[-1].end)
        publish.install([(work / name, out / name) for name in names])
    return out / "film.mp4"


def arguments(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path, metavar="REPORT_FOLDER")
    parser.add_argument("out", type=Path, metavar="OUT_FOLDER")
    parser.add_argument("--only", metavar="PLACE", help="one place by its route name")
    parser.add_argument("--seconds", type=float, metavar="N", help="stop after N seconds")
    parser.add_argument("--encoder", choices=ENCODERS, default="libx264")
    return parser.parse_args(argv)


if __name__ == "__main__":
    try:
        print(make(arguments()))
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"Cannot make film: {error}")
