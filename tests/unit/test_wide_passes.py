"""Small in-memory trace for the compute-pass join."""
import io
from pathlib import Path
import sys

sys.path.insert(0, str(Path("tools/shaders").absolute()))
from wide_passes import decisions, join, report


def timing(ticket, index, name, start, end, jobs, indirect, groups):
    return (f"P\t{ticket}\t{index}\tcompute\t{start}\t{end}\t1\t2\t3\t{jobs}\t{indirect}\t{groups}"
            f"\t0\t0\t0\t0\t0\t0\t0\t{name}\tunused\t0\n").encode()


policy = decisions(io.StringIO("taken\t-\tDXIL\t32\t1111111111111111.c.bin\n"
                               "refused\tLDS\tDXIL\t64\t2222222222222222.c.bin\n"
                               "refused\tbarrier\tDXIL\t64\t2222222233333333.c.bin\n"))
assert "22222222" not in policy
lines = [
    timing(8, 2, "aaa", 1.0, 1.25, 10, 3, 71),
    b"K\t9\t2\t2222222233333333:2 11111111:4 \n",
    b"K\t8\t2\t1111111111111111:4 2222222222222222:4 deadbeef:1 \n",
    timing(8, 3, "bbb", 1.25, 1.65, 5, 0, 10),
    b"K\t8\t3\t2222222233333333:5\n", b"T\t8\t1\n",
    timing(9, 2, "aaa", 4.0, 4.25, 6, 1, 80),
    b"K\t9\t4\t2222222233333333:111\n", b"T\t9\t2\n",
    timing(10, 1, "ccc", 5.5, 5.7, 5, 5, 0),
    b"K\t10\t1\t11111111:5\n",
    timing(11, 3, "ddd", 5.8, 5.9, 3, 0, 7),
    b"K\t11\t3\t11111111:4\n",
]
lines += [timing(12, j, f"other{j}", 1, 1.01, 1, 0, 1) for j in range(20)]
rows = join(lines, policy)
assert [n for n, _ in rows[:4]] == ["aaa", "bbb", "ccc", "ddd"]
p = rows[0][1]
assert (p.seconds, p.jobs, p.indirect, p.groups) == (0.5, 16, 4, 151)
assert (p.taken, p.refused, p.unknown, p.missing) == (8, 6, 1, 1)
assert (p.min_direct, p.max_direct) == (4, 8)
assert rows[2][1].max_direct == 0
out = io.StringIO()
report(rows, policy, out)
table = [line.split("\t") for line in out.getvalue().splitlines()]
assert len(table) == 16
assert table[1][6:11] == ["50.00", "6", "2222222222222222", "4", "LDS"]
assert table[4][6] == "-" and table[4][13] == "1"
assert table[-1][12] == "1"
print("PASS pass ranking, ticket and pass join, indirect bounds, missing and excess rows, top 15")
