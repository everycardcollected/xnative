#!/usr/bin/env python3
"""Write exec_metal.m with one fault for test_plain_targets_gpu."""
import sys
from pathlib import Path

faults = {
    "nocopy": ("} else [enc copyFromTexture:oldTex toTexture:newTex];",
               "} else if (oldTex.allowGPUOptimizedContents == newTex.allowGPUOptimizedContents) "
               "[enc copyFromTexture:oldTex toTexture:newTex];"),
    "norows": ("for (uint32_t r = bo->by_level ? 0 : bo->head_row;",
               "for (uint32_t r = bo->by_level || t_plain_ask ? 0 : bo->head_row;"),
    "late": (" || o->plain != snap.plain", ""),
    "format": ("  if (!small_tiles_pass(a)) return;\n", ""),
    "tiles": ("small_tiles_pass(a) && targets_plain(d, a) ? 7u : 6u", "small_tiles_pass(a) ? 7u : 6u"),
}
if len(sys.argv) != 3 or sys.argv[1] not in faults:
    sys.exit("usage: plain_targets_mutant.py " + "|".join(faults) + " OUT")

src = Path("src/exec")
s = (src / "exec_metal.m").read_text()
inc = '#include "xn_plain_targets.inc"'
assert s.count(inc) == 1, (inc, s.count(inc))
s = s.replace(inc, (src / "xn_plain_targets.inc").read_text())
old, new = faults[sys.argv[1]]
assert s.count(old) == 1, (old, s.count(old))
Path(sys.argv[2]).write_text(s.replace(old, new))
