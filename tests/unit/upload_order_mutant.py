#!/usr/bin/env python3
"""Writes src/exec/exec.c with a fault: no upload looks for older queued work that writes the bytes it reads.
usage: upload_order_mutant.py OUT"""
import sys

OLD = "static int stream_writes_reads(const Exec *e, const ExecStream *s, UpReads *r) {\n"
s = open("src/exec/exec.c").read()
if s.count(OLD) != 1:
    sys.exit(f"upload_order_mutant: the function is there {s.count(OLD)} times")
open(sys.argv[1], "w").write(s.replace(OLD, OLD + "  if (1) return 0;\n"))
