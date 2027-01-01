#!/usr/bin/env python3
"""test_facts_mark.py: without XNATIVE_HEAVY=1 only the lines above the mark in slot_facts.tsv and text_facts.tsv count, and those have to stay version 73's byte for byte: a line added above the mark would reach every game.
Who changes what a game without the switch plays on purpose puts the new SHA-256 here."""
import hashlib, sys
WANT = {'slot_facts.tsv': '96e00fc20ac0a5e37209e029c98ac2521cc4d1dcc0fa683f94b0976e51ef8c55', 'text_facts.tsv': 'dd29ca334539159a8d374d3e7e9d6d6b173efa2396733dcf2ada4c33f73b64ce'}
bad = 0
for name, want in WANT.items():
    b = open('src/gfx/' + name, 'rb').read(); m = b.split(b'\n# only with XNATIVE_HEAVY=1')
    ok = len(m) == 2 and hashlib.sha256(m[0] + b'\n').hexdigest() == want
    bad += not ok; print('PASS' if ok else 'FAIL', name, 'one mark, and the lines above it are version 73\'s' if ok else f'marks {len(m) - 1}, the lines above changed')
sys.exit(bad != 0)
