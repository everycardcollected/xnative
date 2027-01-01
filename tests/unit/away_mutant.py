#!/usr/bin/env python3
"""Writes src/mem/mem.m with a fault in the way pages are taken away from the GPU, for test_away_gpu --neg (1 to 3) and test_away_seen --neg (all).
usage: away_mutant.py OUT KIND   1 nothing is mapped behind the edits, 2 the last pieces leave only with the next list, 3 an address that comes twice in a list is changed twice,
4 to 6: as 1 to 3, when the lost edits of a failed queue run again on a new one, 7 the queue never waits for itself in a long list, 8 nor in front of a list when nobody has waited for the last one"""
import sys

LAST = "if (i + 1 == k || w[i + 1].grain != w[i].grain) w[n++] = w[i];"
FAULT = {
    "1": ("m->flip ^= 1}; pageCall(m, q, m->nowhere, m->dead, &z, 1);", "m->flip ^= 1}; (void)z;"),
    "2": ("  if (q) awayOut(m, q);\n", ""),
    "3": (LAST, LAST.replace("if (", "if (ticket != UINT64_MAX || ", 1)),   # the lists of a replay have this number
    "4": ("  if (replayed > 0) {\n    MTL4UpdateSparseBufferMappingOperation z =", "  if (0) {\n    MTL4UpdateSparseBufferMappingOperation z ="),
    "5": ("  awayOut(m, nq);\n", ""),
    "6": (LAST, LAST.replace("if (", "if (ticket == UINT64_MAX || ", 1)),
    "7": ("    if (*out >= g_xn_page_row) rowWait(m, q);\n", ""),
    "8": ("  if (live && pq && m->row[pq == m->pageQ].out) rowWait(m, pq);\n", ""),
}
old, new = FAULT[sys.argv[2]]
s = open("src/mem/mem.m").read()
if s.count(old) != 1:
    sys.exit(f"away_mutant: the place of fault {sys.argv[2]} is there {s.count(old)} times")
open(sys.argv[1], "w").write(s.replace(old, new))
