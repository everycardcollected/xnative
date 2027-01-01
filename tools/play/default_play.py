"""default_play.py <version's play.txt> [--check]: makes default-play.txt, how a plain checkout starts the game: a version's settings without its folders.

--check changes nothing and ends with 1 when default-play.txt isn't what this version would give.
"""
import os, re, sys

HERE = os.path.dirname(os.path.dirname(os.path.dirname(os.path.realpath(__file__))))
OUT = HERE + '/default-play.txt'
HEAD = '''# How the launcher starts the game from a plain checkout: used when there is no play.txt here. The format stands in src/app/xn_version_file.h.
# Made by tools/play/default_play.py from the settings of the version named below. Do not edit: write a play.txt of your own.
'''
LEFT = {'XNATIVE_ARCHIVE_MMAP_MIRROR_MB'}   # the program's own number does


def default(text):
    out = []
    for n, raw in enumerate(text.split('\n'), 1):
        w = raw.split('#')[0].split()
        if not w: continue
        if w[0] == 'folder': continue   # what must be there for a version; here the game says what it does without
        if w[0] == 'pack':   # older versions name one
            if w[2] != 'none': raise SystemExit(f'line {n}: this version needs the shader pack {w[2]}, a checkout has none')
            continue
        if w[0] in ('commit', 'cache'): out.append(f'{w[0]} = ' + {'commit': 'none', 'cache': 'caches/play'}[w[0]]); continue
        if w[0] in ('format', 'version', 'flag') and len(w) == 3: out.append(' '.join(w)); continue
        m = re.fullmatch(r'(?:fixed|switch PLAY_\w+) (XNATIVE_\w+) = (\S+)', ' '.join(w))
        if not m: raise SystemExit(f'line {n} is not understood: {raw}')
        name, value = m.groups()
        if value == '-' or '/' in value or name in LEFT: continue   # not passed; a folder of the version
        out.append(f'fixed {name} = {value}')
    return HEAD + '\n'.join(out) + '\n'


if __name__ == '__main__':
    args = [a for a in sys.argv[1:] if a != '--check']
    if len(args) != 1: raise SystemExit(__doc__)
    new = default(open(args[0]).read())
    if '--check' in sys.argv:
        old = open(OUT).read() if os.path.isfile(OUT) else ''
        if old != new: print('default-play.txt is not up to date: run tools/play/default_play.py ' + args[0]); raise SystemExit(1)
        print('default-play.txt is up to date')
    else:
        with open(OUT, 'w') as f: f.write(new)
