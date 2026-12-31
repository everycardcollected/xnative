#!/usr/bin/env python3
"""Writes src/exec/exec_metal.m with a fault in materialize_lazy_ex: it looks for new usage flags once, not until none has come.
usage: usage_loop_mutant.py OUT"""
import sys

s = open("src/exec/exec_metal.m").read()
old = "while ((cur_usage = __atomic_load_n(&o->usage, __ATOMIC_ACQUIRE)) != snap.usage || o->plain != snap.plain) {"
if s.count(old) != 1:
    sys.exit(f"usage_loop_mutant: the loop is there {s.count(old)} times, not once")
open(sys.argv[1], "w").write(s.replace(old, "if" + old[5:]))
