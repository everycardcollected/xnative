#!/usr/bin/env python3
"""Writes src/exec/exec_metal.m with a fault in how command memory is given back, for test_command_memory.
early: a frame counts as idle as soon as its ticket is committed, while the GPU may still read its commands.
young: a frame gives its allocator back however short it was idle.
unpooled: closing a ticket has no autorelease pool, so an encoder that is opened there holds the ticket's command memory for good.
usage: command_mutant.py early|young|unpooled OUT.m"""
import sys

EARLY = [("  const id<MTL4CommandBuffer> list[] = {f->commands}; [hq->queue commit:list count:1 options:o];",
          "  const id<MTL4CommandBuffer> list[] = {f->commands}; [hq->queue commit:list count:1 options:o];\n"
          "  pthread_mutex_lock(&d->pool_lock); f->idleNs = 0; [d->idle insertObject:f atIndex:0]; pthread_mutex_unlock(&d->pool_lock);"),
         ("  ExecFrame *f = d->idle.lastObject;\n", "  ExecFrame *f = d->idle.lastObject;\n  if (f && !f->idleNs) f = nil;   // in flight: not for a new ticket\n"),
         ("    if (!text) [d->idle addObject:f];", "    [d->idle removeObjectIdenticalTo:f];\n    if (!text) [d->idle addObject:f];")]
YOUNG = [("    if (now < f->idleNs + kCommandIdleNs) return nil;\n", "")]
UNPOOLED = [("static int t_encode_failed(void *self) { D; @autoreleasepool {\n", "static int t_encode_failed(void *self) { D; {\n")]
text = open("src/exec/exec_metal.m").read()
for old, new in {"early": EARLY, "young": YOUNG, "unpooled": UNPOOLED}[sys.argv[1]]:
    if text.count(old) != 1:
        sys.exit(f"command_mutant: {old!r} is in exec_metal.m {text.count(old)} times")
    text = text.replace(old, new)
open(sys.argv[2], "w").write(text)
