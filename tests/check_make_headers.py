#!/usr/bin/env python3
"""check_make_headers.py [make program]: for every header of the shader translator, does make rebuild exactly the objects that use it?

The answer make gives (make -n -W <header>) is compared with the #include lines, followed by name. Needs a finished `make shader`; builds nothing.
Exit 1 if an object that uses the header would stay as it is. Objects built without need are only counted."""
import functools, glob, os, re, subprocess, sys
os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
MAKE = sys.argv[1] if len(sys.argv) > 1 else "make"
files = [p for top in ("include", "src/gpuc") for p in glob.glob(top + "/**/*", recursive=True) if p.endswith((".h", ".inc", ".c"))]

@functools.lru_cache(None)
def direct(p):
    out = []
    for name in re.findall(r'^\s*#\s*include\s+"([^"]+)"', open(p, errors="replace").read(), re.M):
        near = os.path.normpath(os.path.join(os.path.dirname(p), name))
        out += [near] if near in files else [f for f in files if f.endswith("/" + os.path.normpath(name).lstrip("./"))]
    return out
def uses(p):
    seen, todo = {p}, [p]
    while todo:
        for x in direct(todo.pop()):
            if x not in seen: seen.add(x); todo.append(x)
    return seen

# The compiler lists a header under the name it was found by (src/gpuc/compile/../gpu.h), and -W goes by the name: ask for all of them.
names = {}
for d in glob.glob("build/obj/gpuc*.d"):
    for w in open(d).read().replace("\\\n", " ").replace(":", " ").split(): names.setdefault(os.path.normpath(w), set()).add(w)
def compiled(text): return {m for m in re.findall(r"-c (\S+\.c) -o build/obj/gpuc\S+\.o", text)}
def ask(*w): return compiled(subprocess.run([MAKE, "-n", *w, "shader"], capture_output=True, text=True).stdout)

goal = re.search(r"^\.DEFAULT_GOAL := (\S+)", subprocess.run([MAKE, "-n", "-p", "-q"], capture_output=True, text=True).stdout, re.M)
if not goal or goal[1] != "all": sys.exit(f"a bare make builds {goal and goal[1]}, not all")
if ask(): sys.exit("not finished: run make shader first (" + ", ".join(sorted(ask())[:4]) + ")")
sources = [p for p in files if p.endswith(".c") and p.startswith("src/gpuc/") and p in ask("-B")]
of = {p: uses(p) for p in sources}
bad = more = n = 0
for h in sorted({x for s in of.values() for x in s if not x.endswith(".c")}):
    want, got = {p for p in sources if h in of[p]}, ask(*(a for w in sorted({h} | names.get(h, set())) for a in ("-W", w)))
    n += 1; more += len(got - want)
    if want - got: bad += 1; print("STAYS OLD after a change of", h + ":", ", ".join(sorted(os.path.basename(p) for p in want - got)))
print(f"{len(sources)} sources, {n} headers: {bad} headers whose change leaves an old object; {more} objects built without need")
sys.exit(bad > 0)
