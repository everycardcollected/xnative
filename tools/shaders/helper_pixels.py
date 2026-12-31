"""helper_pixels.py HEADER SHORT PACK.json < scan: part of helper_pixels.sh. The programs on the converter route with a read of a neighbour that may have been skipped there go into HEADER, those of SHORT stay out (they have the cure already)."""
import json, re, sys
short = set(re.findall(r"0x([0-9a-f]{16})ull", open(sys.argv[2]).read())); got, h, g, n = [], None, None, 0
for l in sys.stdin:
    if l.startswith("[SCAN]"): h, g = l.split()[1], None; n += 1
    elif l.startswith("[HELPER_GAPS]"): g = [int(x) for x in re.findall(r"\d+", l)[:2]]
    elif l.startswith("[DONE]") and l.split()[2] == "converter" and g and any(g) and h not in short: got.append(h)
    elif l.startswith("[DIED]"): sys.exit("translation ended: " + l)
s = open(sys.argv[1]).read(); got.sort(); pack = {r["guest_hash"] for r in json.load(open(sys.argv[3]))}
for name, part in (("kXnHelperPixels", [x for x in got if x not in pack]), ("kXnHelperPack", [x for x in got if x in pack])):
    a = s.index("\n", s.index(name + "[] = {")) + 1; b = s.index("};", a)
    s = s[:a] + "\n".join("  " + " ".join(f"0x{x}ull," for x in part[i:i + 6]) for i in range(0, len(part), 6)) + "\n" + s[b:]; print(name, len(part))
open(sys.argv[1], "w").write(s); print(len(got), "of", n, "pixel programs")
