"""Join compute timings with shader use counts. Read the recording in one pass."""
import argparse
from collections import Counter
from pathlib import Path
import sys


def decisions(table):
    by_shader = {}
    for line in table:
        if line.startswith("decision\t"):
            continue
        decision, reason, _, _, blob = line.rstrip("\n").split("\t")
        shader = blob.split(".")[0].lower()
        if shader in by_shader or decision not in ("taken", "refused"):
            raise ValueError(f"Invalid row for {shader}")
        by_shader[shader] = None if decision == "taken" else reason
    # Short names are safe only if the prefix uniquely identifies one file.
    short = Counter(k[:8] for k in by_shader)
    by_shader.update({k[:8]: v for k, v in by_shader.items() if short[k[:8]] == 1})
    return by_shader


class Pass:
    def __init__(self):
        self.seconds = 0.0
        self.jobs = self.indirect = self.groups = 0
        self.taken = self.refused = self.unknown = 0
        self.min_direct = self.max_direct = 0
        self.missing = self.over = 0
        self.rejected = Counter()

    def add(self, duration, jobs, indirect, groups, uses, policy):
        self.seconds += duration
        self.jobs += jobs
        self.indirect += indirect
        self.groups += groups
        taken = refused = unknown = 0
        for shader, n in uses.items():
            if shader not in policy:
                unknown += n
            elif policy[shader] is None:
                taken += n
            else:
                refused += n
                self.rejected[shader] += n
        k_jobs = taken + refused + unknown
        self.missing += max(0, jobs - k_jobs)
        self.over += max(0, k_jobs - jobs)
        self.taken += taken
        self.refused += refused
        self.unknown += unknown
        # K cannot tell which shaders were dispatched indirectly. Use the
        # bounds from each pass instance before adding up repeated names.
        self.min_direct += max(0, taken - indirect)
        self.max_direct += min(taken, jobs - indirect)


def join(lines, policy):
    # The trace writer ends a ticket with T. Keep its P and K records
    # together until then. Some timed passes have no K, and a K may have
    # no P if the timing was invalid.
    pending = {}
    totals = {}

    def finish(ticket):
        records = pending.pop(ticket, None)
        if not records:
            return
        times, counts = records
        for index, (name, duration, jobs, indirect, groups) in times.items():
            if name not in totals:
                totals[name] = Pass()
            totals[name].add(duration, jobs, indirect, groups, counts.get(index, {}), policy)

    for line in lines:
        tag = line[:2]
        if tag == b"P\t":
            p = line.split(b"\t")
            if p[3] != b"compute":
                continue
            ticket, index = p[1:3]
            name = p[19].strip().decode("ascii").lower()
            duration = float(p[5]) - float(p[4])
            jobs, indirect, groups = int(p[9]), int(p[10]), int(p[11])
            if duration < 0 or not 0 <= indirect <= jobs or groups < 0:
                raise ValueError(f"Invalid timing or counts in {ticket!r} pass {index!r}")
            times, _ = pending.setdefault(ticket, ({}, {}))
            if index in times:
                raise ValueError(f"Duplicate P for {ticket!r} pass {index!r}")
            times[index] = (name, duration, jobs, indirect, groups)
        elif tag == b"K\t":
            _, ticket, index, fields = line.split(b"\t", 3)
            if b"+" in fields:  # render shader pairs
                continue
            _, counts = pending.setdefault(ticket, ({}, {}))
            uses = counts.setdefault(index, Counter())
            for item in fields.split():
                shader, count = item.rsplit(b":", 1)
                uses[shader.decode("ascii").lower()] += int(count)
        elif tag == b"T\t":
            finish(line.split(b"\t", 2)[1].strip())
    for ticket in list(pending):
        finish(ticket)
    return sorted(totals.items(), key=lambda p: (-p[1].seconds, p[0]))


def report(rows, policy, out):
    print("pass\ttotal_ms\tjobs\tindirect\tgroups\ttaken\ttaken_pct\trefused\tmost_refused_shader"
          "\tmost_refused_jobs\treason\tunknown_shader_jobs\tmissing_K_jobs\texcess_K_jobs"
          "\ttaken_direct_min\ttaken_direct_max", file=out)
    for name, p in rows[:15]:
        shader, n = min(p.rejected.items(), key=lambda t: (-t[1], t[0]), default=("-", 0))
        pct = f"{100*p.taken/p.jobs:.2f}" if p.jobs and not p.over else "-"
        print(name, f"{1000*p.seconds:.3f}", p.jobs, p.indirect, p.groups, p.taken, pct,
              p.refused, shader, n, policy.get(shader, "-"), p.unknown, p.missing, p.over,
              p.min_direct if not p.over else "-", p.max_direct if not p.over else "-", sep="\t", file=out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("recording", type=Path, nargs="?", default=Path("runs/bench/home-drive-2/passes.tsv"))
    args = parser.parse_args()
    if Path.cwd() != Path(__file__).absolute().parents[2]:
        sys.exit("Run at the worktree root")
    path = args.recording
    if path.is_absolute() or ".." in path.parts or path.parts[0] != "runs":
        sys.exit("Choose a local recording under runs")
    for parent in [*reversed(path.parents), path]:
        if parent.is_symlink():
            sys.exit(f"Expected a local file with no links at {parent}")
    with Path("runs/wide/table.tsv").open() as f:
        policy = decisions(f)
    with path.open("rb", buffering=1 << 20) as f:
        rows = join(f, policy)
    if not rows:
        sys.exit("No timed compute passes found")
    report(rows, policy, sys.stdout)


if __name__ == "__main__":
    main()
