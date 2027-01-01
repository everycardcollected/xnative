"""Compare both compute forms on the CPU. Run from the worktree root."""
import argparse
from collections import Counter
import hashlib
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).absolute().parents[2]
WORK = ROOT / "runs/wide"
BUILD = WORK / "build"
INPUT = WORK / "in/blobs"
D = Path("/Applications/Xcode-27.1.0.app/Contents/Developer")
BIN = D / "Toolchains/XcodeDefault.xctoolchain/usr/bin"
CC = [BIN / "clang++", "-isysroot", D / "Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk",
      "--driver-mode=gcc", "-arch", "arm64", "-mmacosx-version-min=26.4"]
ENV = dict(DEVELOPER_DIR=str(D), PATH=f"{BIN}:{D}/usr/bin:/usr/bin:/bin",
           TMPDIR=str(BUILD), XNATIVE_ROOT=str(BUILD), XNATIVE_METAL_TOOLS="0",
           XNATIVE_MSC_DYLIB=str(WORK / "in/libmetalirconverter.dylib"),
           XNATIVE_MSC_CS="1", XNATIVE_GPUC2="1", XNATIVE_ONE_LANE="2",
           XNATIVE_PROVEN="3", XNATIVE_HEAVY="1")


def run(args, **kw):
    return subprocess.run(args, check=True, env=ENV, **kw)


def build(convert, fixed):
    # Use the project's two source lists. No launcher or game targets.
    make = [D / "usr/bin/make", "-s", "-j1", "BUILD=runs/wide/build",
            "CC=" + " ".join(map(str, CC))]
    lists = run([*make, "-f", "Makefile", "-f", "-", "wide_inputs"],
                input="wide_inputs:\n\t@echo $(GPUC_MSL_ALL)\n\t@echo $(GPUC_MSC_ALL)\n",
                text=True, capture_output=True).stdout.splitlines()
    if len(lists) != 2:
        sys.exit("Missing shader compiler source list")
    keep = dict(line.split() for line in Path("src/gpuc/same_output.txt").read_text().splitlines()
                if line and not line.startswith("#"))
    header = BUILD / "gpuc_build_id.h"
    ids = ""
    for files, label, prefix in zip(lists, ("GPUC", "MSC"), ("", "converter:")):
        digest = hashlib.sha256()
        for path in files.split():
            digest.update(Path(path).read_bytes())
        raw = digest.hexdigest()
        ids += f'#define XN_{label}_BUILD_ID "{keep.get(prefix + raw, raw)}"\n'
    if not header.exists() or header.read_text() != ids:
        header.write_text(ids)
    run([*make, "-o", "runs/wide/build/gpuc_build_id.h", "shader"], stdout=sys.stderr)
    c = [*CC, "-std=c2x", "-O2", "-Wall", "-Wextra", "-Werror", "-Iinclude", "-Isrc/gpuc", "-I" + str(BUILD)]
    run([*c, "-DshaderCompileMetalWithFingerprint=unusedMetalCompiler", "-c", "src/gpuc/compile/metal.c",
         "-o", BUILD / "nocache.o"])
    exe = BUILD / ("fixed" if fixed else "convert" if convert else "check")
    if fixed:
        c.extend(["-DFIXED", "-Isrc/gfx", "-Isrc/exec", "-Wno-unused-function"])
    if convert:
        c.append("-DCONVERT")
    run([*c, "tools/shaders/wide_groups.c", BUILD / "nocache.o", BUILD / "libxnative_shader.a",
         "-lz", "-lpthread", "-o", exe])
    run([exe, "--self-test"], cwd=BUILD)
    return exe


def scan(exe, paths, out):
    # Bound the memory and lifetime of each compiler process.
    with out.open("w") as rows, out.with_suffix(".err").open("w") as err:
        for i in range(0, len(paths), 8):
            run([exe, *paths[i:i+8]], cwd=BUILD, stdout=rows, stderr=err)


def read_rows(path, paths):
    rows = [line.split("\t") for line in path.read_text().splitlines()]
    if len(rows) != len(paths) or any(len(r) != 5 or r[0] != p.name for r, p in zip(rows, paths)):
        sys.exit(f"Incomplete or out-of-order report in {path}")
    for blob, digest, _, _, reason in rows:
        if reason in ("comparison failed", "translation failed", "bad input") or len(digest) != 64:
            sys.exit(f"{blob} failed with {reason}")
    return rows


def lane_report(rows):
    exe = BUILD / "wide_lanes"
    run([*CC, "-std=c2x", "-O2", "-Wall", "-Wextra", "-Werror", "-Iinclude", "-Isrc/gpuc",
         "tools/shaders/wide_lanes.c", BUILD / "libxnative_shader.a", "-lz", "-lpthread", "-o", exe])
    taken = {r[0]: r for r in rows if r[4] == "taken"}
    names = list(taken)
    found = []
    for i in range(0, len(names), 128):
        batch = names[i:i+128]
        data = run([exe, *(INPUT / name for name in batch)], cwd=BUILD,
                   capture_output=True, text=True).stdout.splitlines()
        if [line.split("\t")[0] for line in data] != batch:
            sys.exit("Missing or out-of-order lane report")
        for line in data:
            name, ops = line.split("\t")
            if not ops:
                continue
            operations = dict(x.split("=") for x in ops.split(","))
            # Compare shuffles and indexed reads first, then lane counts,
            # then shaders that only read the first active lane.
            if any(op.startswith(("ds_", "DPP", "v_permlane")) for op in operations):
                priority = 1
            elif "v_readlane_b32" in operations or "v_writelane_b32" in operations:
                priority = 2
            elif any(op.startswith("v_mbcnt") for op in operations):
                priority = 3
            else:
                priority = 4
            found.append((priority, name[:16], *taken[name][2:4], ops))
    print("priority\tshader\twriter\tG\toperations")
    for row in sorted(found):
        print(*row, sep="\t")
    print(f"{len(found)} of {len(taken)} taken shaders have explicit lane operations", file=sys.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--report", action="store_true", help="read completed results in runs/wide/build")
    parser.add_argument("--baseline", action="store_true", help="compare ordinary outputs with build/baseline.tsv")
    parser.add_argument("--convert", action="store_true", help="also run the supplied offline converter on DXIL")
    parser.add_argument("--fixed", action="store_true", help="compare versions with fixed buffer sizes and formats")
    parser.add_argument("--lanes", action="store_true", help="list reachable lane instructions in accepted programs")
    parser.add_argument("prefix", nargs="*", help="optional blob prefixes for short runs")
    args = parser.parse_args()
    if ROOT != Path.cwd() or any(p.is_symlink() for p in (ROOT/"runs", WORK, BUILD, WORK/"in", INPUT)):
        sys.exit("Run at the worktree root with local inputs and build directory")
    BUILD.mkdir(exist_ok=True)
    paths = sorted(INPUT.iterdir())
    if not paths or any(p.is_symlink() or not p.is_file() or p.suffix != ".bin" for p in paths):
        sys.exit("Expected only regular .bin inputs")
    if args.prefix:
        if any(not any(p.name.startswith(s) for p in paths) for s in args.prefix):
            sys.exit("Unknown blob prefix")
        paths = [p for p in paths if p.name.startswith(tuple(args.prefix))]
    if args.baseline and (args.prefix or args.convert or args.fixed):
        sys.exit("Compare the original compiler on the full DXIL and Metal text run")
    name = ("fixed_" if args.fixed else "") + ("convert" if args.convert else "check") + ("_sample" if args.prefix else "")
    out = BUILD / (name + ".tsv")
    if not args.report:
        scan(build(args.convert, args.fixed), paths, out)
    rows = read_rows(out, paths)
    if args.baseline:
        old = read_rows(BUILD / "baseline.tsv", paths)
        changed = [r[0] for r, b in zip(rows, old) if r[:4] != b[:4]]
        if changed:
            sys.exit(f"Ordinary output changed for {len(changed)} inputs including {changed[0]}")
        print(f"Ordinary output matched for all {len(rows)} inputs", file=sys.stderr)
    if args.lanes:
        return lane_report(rows)
    print("decision\treason\twriter\tG\tblob")
    for blob, _, writer, group, reason in sorted(rows, key=lambda r: (r[4] != "taken", r[4].lower(), r[0])):
        print("taken" if reason == "taken" else "refused", "-" if reason == "taken" else reason,
              writer, group, blob, sep="\t")
    counts = Counter(r[4] for r in rows)
    for reason in sorted(counts, key=str.lower):
        print(f"{reason}\t{counts[reason]}", file=sys.stderr)
    print(f"total\t{len(rows)}", file=sys.stderr)


if __name__ == "__main__":
    main()
