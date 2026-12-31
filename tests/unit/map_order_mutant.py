#!/usr/bin/env python3
"""Writes src/exec/exec.c with a fault: an edit looks only at the head of each queue for older conversions.
usage: map_order_mutant.py OUT"""
import sys

OLD = "for (const Item *c = e->queue[q].head; c && c->arrival < i->arrival; c = c->next)\n      if ((c->kind == CONVERT && map_stream"
s = open("src/exec/exec.c").read()
if s.count(OLD) != 1:
    sys.exit(f"map_order_mutant: the loop is there {s.count(OLD)} times")
open(sys.argv[1], "w").write(s.replace(OLD, OLD.replace("c = c->next", "c = NULL")))
