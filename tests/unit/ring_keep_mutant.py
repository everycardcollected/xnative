#!/usr/bin/env python3
"""Writes src/exec/exec_metal.m with a fault in the ring's pools: a limit for each kind, so chunks are thrown out under load.
usage: ring_keep_mutant.py OUT"""
import sys

s = open("src/exec/exec_metal.m").read()
for old, new, n in (("execChunkPoolHeld(*own, *other)", "*own", 3),
                    ("const uint64_t max_bytes = execChunkPoolLimit(own_cap, other_cap);", "const uint64_t max_bytes = own_cap;", 1),
                    ("execChunkPoolOtherGives(*own, *other, other_cap) ? !priv : priv", "priv", 1)):
    if s.count(old) != n:
        sys.exit(f"ring_keep_mutant: {old} is there {s.count(old)} times, not {n}")
    s = s.replace(old, new)
open(sys.argv[1], "w").write(s)
