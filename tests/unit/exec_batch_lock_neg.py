# The exec.c for test_exec_batch_lock --neg: nothing wakes exec for a waiting CPU access any more.
import sys

FAULTS = [
    ("else if (i->ahead) {", "else if (0 && i->ahead) {"),
    ("const int open = ticket > e->committed;", "const int open = 0;"),
]
text = open(sys.argv[1]).read()
for old, new in FAULTS:
    if text.count(old) != 1:
        sys.exit("NOT PLANTED: the text must be in the source once: " + old)
    text = text.replace(old, new)
open(sys.argv[2], "w").write(text)
