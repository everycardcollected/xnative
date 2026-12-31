"""side_by_side.py LEFT.mov RIGHT.mov OUT.mov [PLACE...]: both films next to each other, cut to the same places of the route, every place starting at the same moment; 60 pictures a second.
The title bar is cut off. Places that one film lacks are left out and named."""
import json, subprocess, sys
from pathlib import Path


def places(info):
    t = {}
    for m in info["labels"]:
        if m["label"].endswith((".drive", ".drive-end")): t.setdefault(m["label"], m["s"])
    return {k[:-6]: (s, t[k + "-end"]) for k, s in t.items() if k.endswith(".drive") and k + "-end" in t}


def plan(a, b, only=()):
    """[(place, start left, start right, seconds)] in the order of the left film, and what is missing."""
    A, B = places(a), places(b); names = [n for n in A if n != "warm" and (not only or n in only)]
    return [(n, A[n][0], B[n][0], min(A[n][1] - A[n][0], B[n][1] - B[n][0])) for n in names if n in B], sorted((set(A) ^ set(B)) - {"warm"})


def main():
    left, right, out, *only = sys.argv[1:]; I = [json.loads(Path(f).with_suffix(".json").read_text()) for f in (left, right)]
    P, missing = plan(*I, only)
    if missing: print("not in both films:", ", ".join(missing))
    if not P: sys.exit("no place is in both films")
    H = min(1080, *(i["height"] for i in I)) // 2 * 2; f = []
    for s, i in enumerate(I):
        f.append(f"[{s}:v]crop={i['width']}:{H}:0:{i['height'] - H},fps=60,split={len(P)}" + "".join(f"[s{s}_{k}]" for k in range(len(P))))
        for k, p in enumerate(P): f.append(f"[s{s}_{k}]trim={p[1 + s]:.3f}:{p[1 + s] + p[3]:.3f},setpts=PTS-STARTPTS[c{s}_{k}]")
        f.append("".join(f"[c{s}_{k}]" for k in range(len(P))) + f"concat=n={len(P)}:v=1:a=0[v{s}]")
    f.append("[v0][v1]hstack[v]")
    subprocess.run(["ffmpeg", "-v", "error", "-n", "-i", left, "-i", right, "-filter_complex", ";".join(f), "-map", "[v]", "-c:v", "hevc_videotoolbox", "-b:v", "120M", "-tag:v", "hvc1",
                    "-color_primaries", "bt709", "-color_trc", "bt709", "-colorspace", "bt709", out], check=True)
    t = 0
    for n, *_, d in P: print(f"{int(t) // 60}:{int(t) % 60:02}  {n}"); t += d


if __name__ == "__main__": main()
