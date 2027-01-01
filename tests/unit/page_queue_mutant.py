#!/usr/bin/env python3
"""Writes src/mem/mem.m with a fault in the queue for pages that come to empty addresses, for test_page_queue --neg and test_page_queue_gpu --neg.
usage: page_queue_mutant.py OUT KIND   1 it is used although a page that was taken away may still be at the address, 2 the drawing queue does not wait for it, 3 the drawing queue does not wait
for its own changes either, 4 pages that replace others go over it too, 5 after a failure the new drawing queue does not wait for what it has left, 6 the first job is not told to wait for
mem.m's own pages, 7 nor the first one of a new drawing queue for what was lost, 8 the page queue goes on beside a new drawing queue that still has pages to take away, 9 it never waits for itself,
10 a signal that nobody waits for behind every 8th call, within the lists: for the test on the GPU only, whose own memory guard did that until December 2026"""
import sys

FAULT = {
    "1": ("    if (m->event.signaledValue >= m->awayTicket) pq = m->pageQ; else m->count.page_lists_held++;\n", "    pq = m->pageQ;\n"),
    "2": ("    [q waitForEvent:m->pageEvent value:ticket];\n", ""),
    "3": ("    if (want <= m->ownWaited) want = 0; else m->ownWaited = want;\n", "    want = 0;\n"),
    "4": ("  if (live && q && !need_drain && m->pageQ", "  if (live && q && m->pageQ"),
    "5": ("  if (m->pageTicket && ![m->pageDone waitUntilSignaledValue:m->pageTicket timeoutMS:1000]) {", "  if (0) {"),
    "6": ("m->zeroAt = m->ownTicket = ticket;", "m->zeroAt = ticket;"),
    "7": ("  m->ownTicket = m->awayTicket = m->lastEventTicket;\n  m->ownWaited = 0;\n", "  m->awayTicket = m->lastEventTicket;\n"),
    "8": ("  m->ownTicket = m->awayTicket = m->lastEventTicket;\n", "  m->ownTicket = m->lastEventTicket;\n"),
    "9": ("    [pq waitForEvent:m->pageDone value:ticket];\n", ""),
    "10": ("    m->count.page_calls++;\n  }\n", "    m->count.page_calls++;\n    if (m->count.page_calls % 8 == 0) [q signalEvent:m->row[q == m->pageQ].event value:++m->row[q == m->pageQ].n];\n  }\n"),
}
old, new = FAULT[sys.argv[2]]
s = open("src/mem/mem.m").read()
if s.count(old) != 1:
    sys.exit(f"page_queue_mutant: the place of fault {sys.argv[2]} is there {s.count(old)} times")
open(sys.argv[1], "w").write(s.replace(old, new))
