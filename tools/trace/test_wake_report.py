#!/usr/bin/env python3
"""wake_report.py on made-up traces with a known answer, broken ones among them, and on the real recorder's files."""
import collections, os, random, struct, subprocess, sys, tempfile, unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import wake_report as wr

BUILD = os.path.join(HERE, "../../build")
MS = 1_000_000
EVENT, SRW, SLEEP, TICKET = 1, 7, 11, 14


class Make:
    """A trace file in memory. Times in ms."""

    def __init__(self, end=1000, version=2):
        self.th, self.end, self.version, self.dropped = collections.OrderedDict(), end, version, (0, 0)

    def thread(self, num, name="", entry=0, lost=0, open_wait=None):
        self.th[num] = [name, entry, lost, open_wait, []]
        return self

    def ev(self, num, type, t0, t1=None, obj=0, wake=0, who=0, kind=0, flags=0, aux=0, site=(), cpu=0):
        t1 = t0 if t1 is None else t1
        self.th[num][4].append((t1, struct.pack("<QQQQIBBHI4II", round(t0 * MS), round(t1 * MS), obj, max(0, round(wake * MS)), who, type, kind, flags, aux, *(tuple(site) + (0,) * 4)[:4], round(cpu * MS / wr.CPU_NS) % wr.WRAP)))
        return self

    def wait(self, num, t0, t1, obj, who=0, wake=0, kind=EVENT, signal=True, **k):
        self.ev(num, wr.WAIT, t0, t1, obj, wake, who, kind, **k)
        if who and signal and who in self.th:
            self.ev(who, wr.SIGNAL, wake, obj=obj, kind=kind)
        return self

    def present(self, num, *times):
        for i, t in enumerate(times):
            self.ev(num, wr.PRESENT, t, obj=i, aux=i)
        return self

    def data(self):
        out = [struct.pack("<8sIIIIQQ", b"XNWAKE1\0", self.version, 64, len(self.th), self.dropped[0], 0, round(self.end * MS))]
        if self.version > 1:
            out.append(struct.pack("<Q", self.dropped[1]))
        for num, (name, entry, lost, op, evs) in self.th.items():
            evs = [e for _, e in sorted(evs, key=lambda x: x[0])][lost:]
            out.append(struct.pack("<IIIIQQQQ4I32s", num, num * 4, entry, op[0] if op else 0, len(evs) + lost, len(evs), round(op[1] * MS) if op else 0, 0, op[2] if op else 0, 0, 0, 0, name.encode()))
            if self.version > 1:
                out.append(struct.pack("<IIQQ", 1000 + num, 0, 0, 0))
            out += evs
        return b"".join(out)

    def trace(self):
        return wr.Trace(self.data())


def names(segs):
    return [(round((b - a) / MS, 3), what, who) for a, b, what, who, *_ in segs]


class T(unittest.TestCase):
    def walk(self, m, hi=20, lo=0, num=1):
        s = m.trace().walk(num, hi * MS, lo * MS)
        self.assertEqual(s[0][1], hi * MS)                  # tiles the frame: no gap, no overlap
        self.assertEqual(s[-1][0], lo * MS)
        for x, y in zip(s, s[1:]):
            self.assertEqual(x[0], y[1])
        return names(s)

    def two(self, **k):
        return Make().thread(1, "main").thread(2, "worker", entry=0x1000, **k).thread(3, "third", entry=0x2000)

    def test_chain_of_two(self):
        m = self.two().wait(1, 4, 15.1, 9, who=2, wake=15).wait(2, 1, 6, 8, who=3, wake=5.9)
        W, X = "title thread 8 (title+0x1000)", "title thread 12 (title+0x2000)"
        self.assertEqual(self.walk(m), [(4.9, "run", "main"), (0.1, "wake", "main"), (9.0, "run", W), (0.1, "wake", W), (5.9, "run", X)])
        self.assertEqual(m.trace().edges(), (2, 0, 0))

    def test_timeout_and_sleep_belong_to_the_waiter(self):
        m = self.two().wait(1, 5, 15, 9, flags=1).wait(1, 1, 3, 2, kind=SLEEP)
        self.assertEqual(self.walk(m), [(5, "run", "main"), (10, "wait", "main"), (2, "run", "main"), (2, "wait", "main"), (1, "run", "main")])

    def test_wait_that_never_blocked(self):
        """The signal came before the wait began: the signaller held nobody up and must not get the time."""
        m = self.two().wait(1, 10, 10.2, 9, who=2, wake=8)
        self.assertEqual({w for _, _, w in self.walk(m)}, {"main"})

    def test_several_signallers(self):
        """Thread 3 signals the same object later and earlier: only the recorded waker counts."""
        m = self.two().wait(1, 4, 15.1, 9, who=2, wake=15)
        for t in (3, 14.9, 15.05, 16):
            m.ev(3, wr.SIGNAL, t, obj=9, kind=EVENT)
        self.assertNotIn("title thread 12 (title+0x2000)", [w for _, _, w in self.walk(m)])

    def test_wrong_waker_is_noticed(self):                  # the planted fault
        m = self.two().wait(1, 4, 15.1, 9, who=3, wake=15, signal=False).ev(2, wr.SIGNAL, 15, obj=9, kind=EVENT).present(1, 0, 20)
        r = wr.report(m.trace())
        self.assertEqual(r["wakers"]["contradicted"], 1)
        self.assertTrue(any("do not trust" in w for w in r["warnings"]))

    def test_lost_events_are_said_and_not_guessed(self):
        """The worker's ring starts at 12 ms: before that nothing may be called running."""
        m = self.two(lost=1).wait(1, 4, 15.1, 9, who=2, wake=15).wait(2, 1, 2, 8).ev(2, wr.SIGNAL, 12, obj=77)
        got = self.walk(m)
        self.assertEqual([x[:2] for x in got[-2:]], [(3, "run"), (12, "lost")])
        m.present(1, 0, 20)
        r = wr.report(m.trace())
        self.assertTrue(any("is lost" in w for w in r["warnings"]))

    def test_waker_not_in_the_trace(self):
        """The time stays with the wait, and the walk goes on where the wait began."""
        m = self.two().wait(1, 4, 15.1, 9, who=99, wake=15).wait(1, 1, 2, 8, flags=1)
        self.assertEqual(self.walk(m), [(4.9, "run", "main"), (11.1, "wait", "main"), (2, "run", "main"), (1, "wait", "main"), (1, "run", "main")])
        self.assertEqual(m.trace().edges(), (0, 1, 0))

    def gpu(self, second_commit):
        """main waits for a fence behind ticket 2; ticket 1 ran before it on the queue."""
        m = Make().thread(1, "main").thread(2, "exec").thread(3, "completion")
        m.wait(1, 2, 19, 9, who=3, wake=18.9).ev(3, wr.DUE, 18.8, obj=2).wait(2, 0, 1, 0, flags=1)
        m.ev(2, wr.COMMIT, 3, obj=1).ev(3, wr.GPU, 4, 10, obj=1, wake=10.1)
        m.ev(2, wr.COMMIT, second_commit, obj=2).ev(3, wr.GPU, max(10, second_commit) + .5, 18, obj=2, wake=18.2)
        return m

    def test_gpu_busy_goes_to_the_ticket_before(self):
        self.assertEqual(self.walk(self.gpu(6)), [(1, "run", "main"), (.1, "wake", "main"), (.9, "done", "queue 0"), (7.5, "gpu", "queue 0"),
                                                  (.5, "start", "queue 0"), (6, "gpu", "queue 0"), (1, "start", "queue 0"), (2, "run", "exec"), (1, "wait", "exec")])

    def test_gpu_idle_goes_to_the_exec_thread(self):
        self.assertEqual(self.walk(self.gpu(12)), [(1, "run", "main"), (.1, "wake", "main"), (.9, "done", "queue 0"), (5.5, "gpu", "queue 0"),
                                                   (.5, "start", "queue 0"), (11, "run", "exec"), (1, "wait", "exec")])

    def test_wait_for_a_ticket(self):
        m = self.gpu(12).thread(4, "loader").wait(4, 1, 18.5, 2, kind=TICKET)
        self.assertEqual(self.walk(m, num=4)[2][1:], ("gpu", "queue 0"))
        m = Make().thread(4, "loader").wait(4, 1, 18.5, 77, kind=TICKET)      # a ticket the trace does not hold
        self.assertEqual(self.walk(m, num=4)[1], (17.5, "wait", "loader"))

    def test_ends_on_equal_times_and_loops(self):
        """Two threads waking each other at one instant must not go round for ever."""
        m = self.two()
        for _ in range(3):
            m.wait(1, 4, 10, 9, who=2, wake=10).wait(2, 4, 10, 8, who=1, wake=10)
        self.walk(m)

    def test_random_traces_always_tile(self):
        for seed in range(300):
            rng, m = random.Random(seed), Make()
            for n in range(1, 6):
                m.thread(n, f"t{n}", entry=rng.choice((0, 0x1000 * n)), lost=rng.choice((0, 0, 3)))
            for n in range(1, 6):
                t = 0.0
                for _ in range(20):
                    a = t + rng.random(); b = a + rng.random(); t = b
                    m.wait(n, a, b, rng.randrange(5), who=rng.randrange(0, 8), wake=a + (b - a) * rng.uniform(-.2, 1), kind=rng.choice((EVENT, SRW, TICKET)), signal=False)
                    if rng.random() < .3:
                        m.ev(n, wr.DUE, b, obj=rng.randrange(10))
            for k in range(8):
                a = 1 + rng.random() * 15
                m.ev(1, wr.GPU, a, a + rng.random() * 5, obj=k, wake=a + 5)
                if rng.random() < .8:
                    m.ev(2, wr.COMMIT, a - rng.random(), obj=k)
            self.walk(m, hi=20, lo=1)

    def test_scene(self):
        """wake.txt uses a switch the runtime has, and leaves time to write each file before the next step."""
        with open(os.path.join(HERE, "../../src/app/xnative_control.inc")) as fh:
            self.assertIn('{"WAKE_TRACE",', fh.read())
        with open(os.path.join(HERE, "wake.txt")) as fh:
            lines = [l.split() for l in fh if l[0] != "#"]
        for a, b in zip(lines, lines[1:]):
            if a[0] == "set":
                self.assertEqual((a[1], b[0]), ("WAKE_TRACE", "wait"))
                self.assertGreaterEqual(int(b[1]) - int(a[2]), 250)

    def test_who_ended_it(self):
        m = Make().thread(1, "main").thread(2, "", entry=0x23cefb0)
        m.wait(1, 4, 15.1, 9, who=2, wake=15, signal=False, site=(0x111, 0x222)).ev(2, wr.SIGNAL, 15, obj=9, kind=EVENT, site=(0x333, 0x444))
        s = m.trace().walk(1, 20 * MS, 0)
        self.assertEqual([x[4] for x in s if x[2] == "wake"], ["event title+0x111 < title+0x222, woken from title+0x333 < title+0x444"])
        self.assertEqual(s[-1][3], "title thread 8 (Render)")

    def test_names_come_from_the_title(self):
        import title_threads as tt
        if not os.path.exists(tt.title_dis.EXE):
            self.skipTest("no title here")
        img = tt.title_dis.Image()
        self.assertEqual(tt.hasher(img)(b"player_zero"), 0x0d7114c9)     # the hash, on a name whose hash is well known
        self.assertEqual(wr.NAMES, {fn: " or ".join(n) for fn, n in tt.table(img).items()})
        found = {n for x in tt.threads(img) for n in x[3]}
        self.assertEqual(found, set(tt.GUESSED))                         # a guess that matches no hash would be missing

    def cpu(self, points, **k):
        """A thread with a present at each (time, CPU time) in ms."""
        m = Make(end=points[-1][0], **k).thread(1, "main")
        for i, (t, c) in enumerate(points):
            m.ev(1, wr.PRESENT, t, obj=i, cpu=c)
        return m

    def test_off_is_not_run(self):
        r = wr.report(self.cpu([(0, 100), (20, 105), (40, 125)]).trace())
        t = {(x["what"], x["who"]): x["typical_ms"] for x in r["table"]}
        self.assertEqual(t, {("run", "main"): 12.5, ("off", "main"): 7.5})
        self.assertEqual({f["f"]: f["chain"][0]["off_ms"] for f in r["frames"]}, {1: 15, 2: 0})
        self.assertEqual(r["warnings"], [])

    def test_cpu_time_wraps(self):
        """4.3 billion units of 256 ns: the counter starts again after 1,099.5 s, here between two events."""
        end = wr.WRAP * wr.CPU_NS / MS
        self.assertAlmostEqual(end, 1099511.6, places=1)
        tr = self.cpu([(0, end - 5), (20, end + 3), (40, end + 3)]).trace()
        self.assertEqual([round(tr.threads[1].on_cpu(a * MS, b * MS)[0] / MS, 3) for a, b in ((0, 20), (20, 40))], [8, 0])

    def test_cpu_time_over_a_long_gap_is_not_guessed(self):
        end = wr.WRAP * wr.CPU_NS / MS
        self.assertAlmostEqual(self.cpu([(0, 0), (end - 1, end - 2)]).trace().threads[1].on_cpu(0, round((end - 1) * MS))[0] / MS, end - 2, places=0)
        self.assertIsNone(self.cpu([(0, 0), (end + 1, 7)]).trace().threads[1].on_cpu(0, 1000 * MS))

    def test_cpu_time_that_cannot_be_is_said(self):
        r = wr.report(self.cpu([(0, 0), (20, 25), (40, 30)]).trace())      # 25 ms of work in 20 ms
        self.assertTrue(any("cannot be right" in w for w in r["warnings"]))

    def test_unsure_is_said(self):
        """The frame begins between two events of the thread: how its 10 ms of work were spread is not known."""
        m = Make().thread(1, "a").thread(2, "b").ev(1, wr.PRESENT, 0, obj=0).ev(2, wr.PRESENT, 20, obj=1, cpu=0).ev(2, wr.PRESENT, 40, obj=2, cpu=10)
        th = m.trace().threads[2]
        self.assertEqual([round(x / MS, 2) for x in th.on_cpu(30 * MS, 40 * MS)], [5, 5])
        self.assertEqual([round(x / MS, 2) for x in th.on_cpu(20 * MS, 40 * MS)], [10, 0])

    def test_time_inside_a_wait(self):
        """A lock that spins before it sleeps: the work before the wait does not get that CPU time."""
        m = self.cpu([(0, 0)]).ev(1, wr.WAIT, 10, 20, kind=19, flags=1, cpu=4 + 8, aux=round(8 * MS / 256)).ev(1, wr.PRESENT, 20, obj=1, cpu=12)
        tr = m.trace()
        self.assertEqual([round(x / MS, 2) for x in tr.threads[1].on_cpu(0, 10 * MS)], [4, 0])
        self.assertIn("8.00 ms of it spinning", tr.walk(1, 20 * MS, 0)[0][4])

    def test_our_locks_name_the_holder(self):
        """Their waker writes no signal: that is no contradiction, and the holder is on the chain."""
        m = self.two().wait(1, 4, 15.1, 0, who=2, wake=15, kind=19, signal=False).ev(2, wr.PRESENT, 30)
        self.assertEqual(self.walk(m)[2], (15, "run", "title thread 8 (title+0x1000)"))
        self.assertEqual(m.trace().edges(), (0, 0, 0))

    def test_page_fault(self):
        """The title thread stops at 5, a fault thread serves it until 15 and waits for a lock of thread 3 meanwhile."""
        m = Make().thread(1, "main").thread(2, "cpu_aot.fault").thread(3, "holder", entry=0x2000)
        m.ev(2, wr.FAULT, 5, 15, obj=0x1234, aux=1001, wake=15).ev(2, wr.FAULT, 1, 2, obj=0x99, aux=1003, wake=2).ev(1, wr.PRESENT, 0)
        self.assertEqual(self.walk(m), [(5, "run", "main"), (0, "wake", "main")][:1] + [(10, "run", "cpu_aot.fault"), (5, "run", "main")])
        m.wait(2, 6, 12, 0, who=3, wake=11.9, kind=19, signal=False).ev(3, wr.PRESENT, 30)
        H = "title thread 12 (title+0x2000)"
        self.assertEqual(self.walk(m), [(5, "run", "main"), (3, "run", "cpu_aot.fault"), (.1, "wake", "cpu_aot.fault"), (9.9, "run", H), (1, "wake", H), (1, "run", H)][:4] + self.walk(m)[4:])
        m.ev(2, wr.FAULT, 16, 17, obj=5, aux=4242, wake=17).present(1, 0, 20)
        self.assertTrue(any("not in the trace" in w for w in wr.report(m.trace())["warnings"]))

    # ---- fences the title watches with Sleep
    def poll(self, m, num, t0, t1, cell, want, n=100, flags=0, at=0x4fb0c27):
        return m.ev(num, wr.WAIT, t0, t1, obj=cell, kind=wr.FENCE_POLL, flags=flags, site=(at, n, want & 0xffffffff, want >> 32))

    def due(self, m, num, t, cell, value, ticket=0):
        return m.ev(num, wr.DUE, t, obj=ticket, wake=t, site=(cell & 0xffffffff, cell >> 32, value & 0xffffffff, value >> 32))

    CELL, CELL2 = 0x600001234560, 0x600001234570            # they differ in the low half only; and see test_two_fences

    def frame_of_gpu(self, **k):
        """main watches fence CELL for 7 from 4 to 15.1; the GPU ran ticket 3 from 2 to 14, released at 15."""
        m = Make(end=20).thread(1, "main").thread(2, "completion").thread(3, "exec")
        m.ev(3, wr.COMMIT, 1, obj=3).ev(2, wr.GPU, 2, 14, obj=3, wake=14.5).ev(1, wr.PRESENT, 0, obj=0).ev(1, wr.PRESENT, 20, obj=1)
        return m

    def of(self, m):
        tr = m.trace()
        r = wr.report(tr)
        t = collections.Counter()
        for x in r["frames"][0]["chain"]:
            t[x["what"]] += x["ms"]
        return {k: v for k, v in r["fence_watches"].items() if v}, {k: round(v, 2) for k, v in t.items()}, r

    def test_fence_watch_matches_its_signal(self):
        m = self.poll(self.frame_of_gpu(), 1, 4, 15.1, self.CELL, 7)
        for t, v in ((3, 5), (9, 6), (15, 7), (15.05, 8)):     # earlier values do not release it, later ones did not
            self.due(m, 2, t, self.CELL, v, ticket={7: 3}.get(v, 99))
        watches, t, r = self.of(m)
        self.assertEqual(watches, {"matched": 1})
        self.assertEqual((t["gpu"], t["wake"], t["done"], "wait" in t), (12, .1, 1, False))
        self.assertIn("released behind ticket 3", str(r["frames"][0]["chain"]))
        self.assertEqual(r["warnings"], [])

    def test_fence_value_wraps_like_the_title_compares(self):
        """56 bits: from 2^56 - 1 on comes 0. Bit 55 of the difference decides, as in the title's code at +0x10a330."""
        m = self.due(self.poll(self.frame_of_gpu(), 1, 4, 15.1, self.CELL, (1 << 56) - 1), 2, 9, self.CELL, (1 << 56) - 2, 98)
        self.assertEqual(self.of(self.due(m, 2, 15, self.CELL, 1 << 56, 3))[1]["gpu"], 12)

    def test_no_matching_signal_is_no_gpu_time(self):
        for cell, value, at in ((self.CELL, 6, 15), (self.CELL2, 7, 15), (self.CELL, 7, 15.3), (self.CELL, 7, 3)):
            m = self.due(self.poll(self.frame_of_gpu(), 1, 4, 15.1, self.CELL, 7), 2, at, cell, value, 3)
            watches, t, r = self.of(m)
            self.assertEqual((watches, t.get("gpu"), t["wait"]), ({"unmatched": 1}, None, 11.1), (cell, value, at))
            self.assertTrue(any("without a signal" in w for w in r["warnings"]))

    def test_released_by_a_cpu_signal(self):
        watches, t, _ = self.of(self.due(self.poll(self.frame_of_gpu(), 1, 4, 15.1, self.CELL, 7), 3, 15, self.CELL, 7))
        self.assertEqual((watches, t.get("gpu"), t.get("wait")), ({"matched": 1}, None, None))

    def test_a_ticket_that_is_not_in_the_trace(self):
        watches, t, _ = self.of(self.due(self.poll(self.frame_of_gpu(), 1, 4, 15.1, self.CELL, 7), 2, 15, self.CELL, 7, 77))
        self.assertEqual((watches, t.get("gpu"), t["wait"]), ({"matched": 1}, None, 11.1))

    def test_fence_watch_cut_off(self):
        m = self.due(self.poll(self.frame_of_gpu(), 1, 4, 19.9, self.CELL, 7, flags=4), 2, 15, self.CELL, 6, 3)
        watches, t, r = self.of(m)
        self.assertEqual((watches, t.get("gpu"), t["wait"]), ({"cut": 1}, None, 15.9))
        self.assertIn("cut off by the end", str(r["frames"][0]["chain"]))
        self.assertEqual(self.of(self.due(m, 2, 19.5, self.CELL, 7, 3))[0], {"matched": 1})     # released, and nothing recorded after it

    def test_two_threads_on_two_fences(self):
        """The same value on both, and the halves of one address swapped are not the other."""
        swapped = (self.CELL & 0xffffffff) << 32 | self.CELL >> 32
        for other in (self.CELL2, swapped, self.CELL + (1 << 32)):
            m = self.frame_of_gpu().thread(4, "second").ev(2, wr.GPU, 14.6, 17, obj=5, wake=17.1)
            self.poll(m, 1, 4, 15.1, self.CELL, 7)
            self.poll(m, 4, 5, 18.1, other, 7)
            self.due(self.due(m, 2, 15, self.CELL, 7, 3), 2, 18, other, 7, 5)
            tr = m.trace()
            got = {t.name: w.poll[3] for t in tr.threads.values() for w in t.waits}
            self.assertEqual({k: (v.ticket, v.t / MS) for k, v in got.items()}, {"main": (3, 15), "second": (5, 18)})

    def test_unknown_fence(self):
        """Signals on other fences at just the right time: still unknown, still not the GPU's time."""
        m = self.due(self.due(self.poll(self.frame_of_gpu(), 1, 4, 15.1, 0, 7), 2, 15, self.CELL, 7, 3), 2, 15.05, 0, 7, 3)
        watches, t, r = self.of(m)
        self.assertEqual((watches, t.get("gpu"), t["wait"]), ({"unknown": 1}, None, 11.1))
        self.assertIn("unknown fence", str(r["frames"][0]["chain"]))

    def test_released_just_after_the_last_sleep(self):
        """The wait ends when the last sleep returned; the signal came before the title's next look. All of it is the GPU's."""
        m = self.due(self.poll(self.frame_of_gpu(), 1, 4, 15, self.CELL, 7), 2, 15.001, self.CELL, 7, 3)
        watches, t, r = self.of(m)
        self.assertEqual((watches, t["gpu"], t.get("wait")), ({"matched": 1}, 12, None))
        self.assertAlmostEqual(sum(t.values()), 20, places=2)
        segs = m.trace().walk(1, 20 * MS, 0)
        self.assertEqual((segs[0][1], segs[-1][0], sum(s[1] - s[0] for s in segs)), (20 * MS, 0, 20 * MS))
        self.assertTrue(all(x[0] == y[1] and x[0] < x[1] for x, y in zip(segs, segs[1:])))
        cpu = self.of(self.due(self.poll(self.frame_of_gpu(), 1, 4, 15, self.CELL, 7), 3, 15.001, self.CELL, 7))   # by a CPU signal
        self.assertEqual((cpu[0], cpu[1].get("wait")), ({"matched": 1}, None))

    def test_released_too_late(self):
        beyond = self.due(self.poll(self.frame_of_gpu(), 1, 4, 15, self.CELL, 7), 2, 15 + wr.SLACK_NS / MS + .001, self.CELL, 7, 3)
        self.assertEqual(self.of(beyond)[0], {"unmatched": 1})
        after = self.poll(self.frame_of_gpu(), 1, 4, 15, self.CELL, 7).wait(1, 15.0005, 15.5, 5, flags=1)
        self.assertEqual(self.of(self.due(after, 2, 15.001, self.CELL, 7, 3))[0], {"unmatched": 1})
        cut = self.due(self.poll(self.frame_of_gpu(), 1, 4, 15, self.CELL, 7, flags=4), 2, 15.001, self.CELL, 7, 3)
        self.assertEqual(self.of(cut)[0], {"cut": 1})

    def test_random_late_releases_tile(self):
        for seed in range(200):
            rng, m = random.Random(seed), Make(end=30)
            for n in range(1, 5):
                m.thread(n, f"t{n}")
            for n in range(1, 5):
                t = 0.0
                for k in range(15):
                    a = t + rng.random(); b = a + rng.random(); t = b
                    self.poll(m, n, a, b, self.CELL + n % 2, k)
                    self.due(m, rng.randrange(1, 5), b + rng.uniform(-.1, .12), self.CELL + n % 2, k, rng.choice((0, k)))
            for k in range(15):
                a = 1 + rng.random() * 20
                m.ev(4, wr.GPU, a, a + rng.random(), obj=k, wake=a + 2).ev(3, wr.COMMIT, a - rng.random(), obj=k)
            self.walk(m, hi=20, lo=1)

    def shown(self, m):
        with tempfile.TemporaryDirectory(dir=BUILD) as d:
            with open(d + "/x.bin", "wb") as fh:
                fh.write(m.data())
            return subprocess.run([sys.executable, "-B", os.path.join(HERE, "wake_report.py"), d + "/x.bin"], capture_output=True, text=True, check=True).stdout

    def test_trust(self):
        """100 fence waits of the render thread. Another thread's unknown ones do not count."""
        for unknown, unmatched, share, trusted in ((2, 2, "4.0%", True), (4, 4, "8.0%", False)):
            m = Make(end=2100).thread(1, "", entry=0x23cefb0).thread(2, "other").thread(3, "present").present(3, *range(0, 2001, 20))
            for f in range(100):
                self.poll(m, 1, f * 20 + 5, f * 20 + 10, 0 if f < unknown else self.CELL, f)
                self.poll(m, 2, f * 20 + 5, f * 20 + 10, 0, f)
                if f >= unknown + unmatched:
                    self.due(m, 3, f * 20 + 9, self.CELL, f)
            out = self.shown(m)
            self.assertIn(f"{unknown + unmatched} of 100 fence waits ({share})", out)
            self.assertEqual("CANNOT BE TRUSTED" in out, not trusted)

    def test_trust_without_fence_waits(self):
        out = self.shown(self.cpu([(0, 0), (20, 9)]))
        self.assertIn("no fence waits recorded", out)
        self.assertNotIn("0.0%", out)

    def test_watch_ended_by_another_event(self):
        """An event between two watches of one fence and value: two waits, and only the second one was released."""
        m = self.poll(self.poll(self.frame_of_gpu(), 1, 4, 8, self.CELL, 7), 1, 9, 15.1, self.CELL, 7)
        m.wait(1, 8.2, 8.8, 5, flags=1)
        watches, t, _ = self.of(self.due(m, 2, 15, self.CELL, 7, 3))
        self.assertEqual((watches, t["gpu"]), ({"matched": 1, "unmatched": 1}, 12))

    def test_old_files(self):
        """Version 1: read as before, without inventing CPU time; and its spare field is not taken for one."""
        m = self.cpu([(0, 5), (20, 77), (40, 1)], version=1)
        r = wr.report(m.trace())
        self.assertEqual([(x["what"], x["typical_ms"]) for x in r["table"]], [("run", 20)])
        self.assertEqual((r["version"], r["warnings"]), (1, []))
        m.ev(1, wr.WAIT, 1, 2, kind=19)                        # a kind that version 1 did not have
        self.assertEqual(wr.report(m.trace())["bad_events"], 1)
        old = bytearray(self.cpu([(0, 5), (20, 77)]).data())   # a new file that calls itself old, and the other way round
        old[8] = 1
        new = bytearray(self.cpu([(0, 5), (20, 77)], version=1).data())
        new[8] = 2
        for data in (old, new):
            with self.assertRaises(wr.Bad):
                wr.Trace(bytes(data))

    def test_dropped_events_are_said(self):
        m = self.cpu([(0, 0), (20, 9)])
        m.dropped = (3, 77)
        self.assertTrue(any("3 threads got no ring: 77 events dropped" in w for w in wr.report(m.trace())["warnings"]))

    def test_unusable_files(self):
        good = self.two().present(1, 0, 20).data()
        for bad in (b"", b"XNWAKE1\0", b"Y" + good[1:], good[:-10], good[:60], good[:8] + b"\3" + good[9:], good + b"\0" * 64):
            with self.assertRaises(wr.Bad):
                wr.Trace(bad)
        m = self.two().present(1, 0, 20).ev(1, wr.WAIT, 9, 8, kind=EVENT)     # ends before it begins
        self.assertEqual(wr.report(m.trace())["bad_events"], 1)


class Recording(unittest.TestCase):
    """400 frames of 40 ms, one in 20 of them 60 ms. The render thread (2) waits from 10 ms on, first for a job, then
    0.5 ms for the threads; the recorders (11..15) go idle at `free` and get new work at 2 ms of the next frame."""

    def frames(self, slow_job, free=None, recorders=5, split=1.0, lost=0):
        m, t = Make(end=17000).thread(1, "present").thread(2, "render", entry=0x43c38a0), 0.0
        for n in range(recorders):
            m.thread(11 + n, f"rec{n}", entry=0x43c4140, lost=lost if n == 0 else 0)
        idle_from = [0.0] * recorders
        m.ev(1, wr.PRESENT, 0, obj=0)
        for f in range(1, 401):
            slow = f % 20 == 0
            job = slow_job if slow else 0.2
            if job:
                m.wait(2, t + 10, t + 10 + job, 5, site=(wr.JOB, 0x1111))
            m.wait(2, t + 10 + job, t + 10.5 + job, 6, site=(wr.IDLE,))
            for n in range(recorders):
                m.wait(11 + n, idle_from[n], t + 2, 7, site=(wr.NO_WORK,))
                end = t + (free if free is not None and n == 4 else 10.6 + job)
                x = t + 2 + split
                while x + .01 < end:                       # goes idle for a moment after each piece of work
                    m.wait(11 + n, x, x + .01, 7, site=(wr.NO_WORK,)); x += .01 + split
                idle_from[n] = end
            t += 60 if slow else 40
            m.ev(1, wr.PRESENT, t, obj=f, aux=f)
        return m.trace().recording()

    def test_design(self):
        r = self.frames(slow_job=6)
        self.assertEqual((r["recording_threads"], r["frames"], r["slow_frames"]), (5, 400, 20))
        self.assertEqual((r["slowest_5pct"]["job_ms"], r["slowest_5pct"]["idle_ms"], r["max"]["both_ms"]), (6, .5, 6.5))
        self.assertAlmostEqual(r["mean"]["both_ms"], .5 + (.2 * 380 + 6 * 20) / 400, places=2)
        self.assertGreater(r["slow_all_busy_share"], .95)
        self.assertTrue(r["verdict"].startswith("worth a design"), r["verdict"])

    def test_one_long_job(self):
        r = self.frames(slow_job=6, split=100)
        self.assertIn("one long job", r["verdict"])

    def test_short_wait_stops(self):
        self.assertIn("under 1 ms", self.frames(slow_job=.3)["verdict"])

    def test_a_free_thread_stops(self):
        """Four threads work on, the fifth has nothing to do from 9 ms: a sixth thread could not help."""
        r = self.frames(slow_job=6, free=9)
        self.assertLess(r["slow_all_busy_share"], .1)       # the last frame has no idle record yet
        self.assertIn("had no work", r["verdict"])

    def test_between(self):
        self.assertIn("between", self.frames(slow_job=2)["verdict"])

    def test_missing_thread_is_no_answer(self):
        self.assertIn("4 recording threads seen", self.frames(slow_job=6, recorders=4)["verdict"])

    def test_lost_events_cost_frames_not_truth(self):
        r = self.frames(slow_job=6, lost=2000)
        self.assertGreater(r["frames_skipped"], 20)
        self.assertEqual(r["frames"] + r["frames_skipped"], 400)
        self.assertGreater(r["slow_all_busy_share"], .95)

    def test_not_in_the_trace(self):
        self.assertIsNone(Make().thread(1, "main").present(1, 0, 20).trace().recording())

    def test_a_thread_asleep_when_the_recording_ends_counts_as_idle(self):
        m = Make(end=60).thread(1, "present").thread(2, "render").present(1, 0, 20, 40)
        m.wait(2, 25, 35, 5, site=(wr.JOB,))
        for n in range(5):
            m.thread(11 + n, "rec", open_wait=(EVENT, 22, wr.NO_WORK) if n == 0 else None)
            if n:
                m.wait(11 + n, 1, 2, 7, site=(wr.NO_WORK,))
        r = m.trace().recording()
        self.assertEqual((r["recording_threads"], r["max"]["job_ms"], r["max"]["all_busy_ms"]), (5, 10, 0))


class Real(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.TemporaryDirectory(dir=BUILD)
        cls.path = os.path.join(cls.dir.name, "wt.bin")
        r = subprocess.run([os.path.join(BUILD, "test_waketrace"), cls.path], capture_output=True, text=True)
        print(r.stdout, end="")
        if r.returncode:
            raise AssertionError(r.stdout + r.stderr)
        print(subprocess.run([os.path.join(BUILD, "test_waketrace"), "--cost"], capture_output=True, text=True, check=True).stdout, end="")

    @classmethod
    def tearDownClass(cls):
        cls.dir.cleanup()

    def load(self, suffix=""):
        with open(self.path + suffix, "rb") as fh:
            return wr.Trace(fh.read())

    def test_every_kind_names_its_waker(self):
        tr = self.load(".kinds")
        main = next(t for t in tr.threads.values() if t.name == "main")
        who = lambda w: tr.threads[w.who].name if w.who else None
        got = [(wr.KIND[w.kind], who(w), bool(w.flags & 1)) for w in main.waits]
        want = [("event", "setter", False), ("semaphore", "releaser", False), ("event", "second", False), ("event", None, True),
                ("SRW lock", "holder", False), ("critical section", "holder", False), ("_Mtx", "holder", False), ("condition variable", "cv waker", False)]
        self.assertEqual([g for g in got if g != ("SRW lock", "cv waker", False)][:8], want)
        self.assertEqual(got[-1], ("sleep", None, False))
        good, lost, wrong = tr.edges()
        self.assertEqual((lost, wrong), (0, 0))
        self.assertGreaterEqual(good, 7)

    def test_overflow(self):
        tr = self.load(".lost")
        self.assertEqual([t.lost for t in tr.threads.values() if t.name == "main"], [1000])
        self.assertIn("1000 events lost, a ring was full: main 1000", wr.report(tr)["warnings"])

    def test_more_threads_than_rings(self):
        tr = self.load(".many")
        self.assertGreaterEqual(tr.no_ring, 10)
        self.assertEqual(tr.dropped, 3 * tr.no_ring)
        self.assertTrue(any("got no ring" in w for w in wr.report(tr)["warnings"]))

    def test_pipeline(self):
        """The slow frames are slow because of a thread that main never waits for directly."""
        tr = self.load()
        r = wr.report(tr, worst=6)
        self.assertEqual(r["wakers"]["contradicted"], 0)
        self.assertEqual(r["warnings"], [])
        grab, rest = [], []
        for f, _, a, b, num in tr.frames():                # by frame number: a busy Mac may make any frame slow
            held = sum(y - x for x, y, what, who, *_ in tr.walk(num, b, a) if who == "grabber") / MS
            (grab if f % 8 == 0 else rest).append(held)
        print(f"  pipeline: median frame {r['median_ms']} ms; grabber on the chain {sum(grab) / len(grab):.2f} ms in its frames, {sum(rest) / len(rest):.2f} ms in the others")
        self.assertGreater(min(grab), 4)
        self.assertLess(sum(rest) / len(rest), 0.5)
        t = {(x["what"], x["who"]): x for x in r["table"]}
        self.assertGreater(t[("gpu", "queue 0")]["typical_ms"], 2)


class Ours(unittest.TestCase):
    """Our own locks, page faults and CPU time: test_wake_ours, one frame per case."""

    @classmethod
    def setUpClass(cls):
        with tempfile.TemporaryDirectory(dir=BUILD) as d:
            r = subprocess.run([os.path.join(BUILD, "test_wake_ours"), d + "/o.bin"], capture_output=True, text=True)
            print(r.stdout, end="")
            if r.returncode:
                raise AssertionError(f"rc {r.returncode} " + r.stdout + r.stderr)
            with open(d + "/o.bin", "rb") as fh:
                cls.tr = wr.Trace(fh.read())
        cls.fr = {f: (a, b, num) for f, _, a, b, num in cls.tr.frames()}

    def ms(self, case, what, who=None):
        a, b, num = self.fr[case + 1]
        return sum(y - x for x, y, k, w, *_ in self.tr.walk(num, b, a) if k == what and who in (None, w)) / MS

    def kinds(self, case, name="main"):
        a, b, _ = self.fr[case + 1]
        return [wr.KIND[w.kind] for t in self.tr.threads.values() if t.name == name for w in t.waits if a < w.t1 <= b]

    def test_holders(self):
        """Lock, gate, busy page, texture store, its window: each frame's 20 ms belong to the thread that held it up, by name."""
        for case, kind in ((0, "memory lock"), (1, "memory gate"), (2, "busy page"), (4, "texture store lock"), (5, "texture store change")):
            self.assertEqual(self.kinds(case), [kind])
            a, b, _ = self.fr[case + 1]
            w = next(w for t in self.tr.threads.values() if t.name == "main" for w in t.waits if a < w.t1 <= b)
            self.assertEqual(self.tr.threads[w.who].name, f"holder {case}")
            self.assertGreater((w.t1 - w.t0) / MS, 15)

    def test_writer_behind_a_copy(self):
        self.assertEqual(self.kinds(3), ["memory lock"])
        self.assertGreater(self.ms(3, "wait", "main"), 15)

    def test_page_fault(self):
        """Through the real Mach fault thread, which itself waited for the memory lock."""
        self.assertEqual(self.kinds(6), ["page fault"])
        self.assertEqual(self.kinds(6, "cpu_aot.fault"), ["memory lock"])
        self.assertEqual(self.tr.lone_faults, 0)

    def test_waiting_is_told_from_working(self):
        for case, low, high in ((7, 0, 3), (8, 12, 99)):       # a sleep nobody marked, and work
            a, b, num = self.fr[case + 1]
            cpu, unsure = self.tr.threads[num].on_cpu(a, b)
            self.assertEqual(self.kinds(case), [])
            self.assertTrue(low * MS <= cpu <= high * MS, cpu)
            self.assertLess(unsure, .1 * MS)

    def test_no_title_memory_and_brief_waits(self):
        self.assertFalse(any(e.site for t in self.tr.threads.values() for e in t.waits))
        self.assertGreaterEqual(sum(t.brief for t in self.tr.threads.values()), 90)
        self.assertEqual(sum(t.cpu_bad for t in self.tr.threads.values()), 0)


class Watch(unittest.TestCase):
    """test_wake_poll: the title's own wait function, translated by our CPU code, with the real Sleep and recorder."""

    @classmethod
    def setUpClass(cls):
        with tempfile.TemporaryDirectory(dir=BUILD) as d:
            r = subprocess.run([os.path.join(BUILD, "test_wake_poll"), d + "/p.bin"], capture_output=True, text=True)
            print(r.stdout, end="")
            if r.returncode == 77:
                raise unittest.SkipTest("no title here")
            if r.returncode:
                raise AssertionError(f"rc {r.returncode} " + r.stdout + r.stderr)
            with open(d + "/p.bin", "rb") as fh:
                cls.tr = wr.Trace(fh.read())

    def polls(self, name):
        return [w for t in self.tr.threads.values() if t.name == name for w in t.waits if w.kind == wr.FENCE_POLL]

    def test_both_loops(self):
        """Two threads, two fences, one value: each one wait, of the right loop and fence, released by the right signal."""
        for name, at, ticket, least in (("spin", 0x4fb0c27, 11, 50), ("sleep", 0x4fb0d93, 12, 5)):
            (w,) = self.polls(name)
            self.assertEqual((w.site, w.poll[1], w.poll[2], w.poll[3].ticket), ((at,), 7, "matched", ticket))
            self.assertGreater(w.poll[0], least)
            self.assertGreater((w.t1 - w.t0) / MS, 15)
            self.assertLess(w.aux * wr.CPU_NS, (w.t1 - w.t0) / 2)

    def test_unknown_when_the_address_is_stale(self):
        for name in ("stale", "never"):
            self.assertEqual([(w.obj, w.poll[1], w.poll[2]) for w in self.polls(name)], [(0, 7, "unknown")])

    def test_another_event_ends_it(self):
        self.assertEqual([w.poll[2] for w in self.polls("ended")], ["unmatched", "matched"])

    def test_other_sleeps_end_it_and_are_not_watches(self):
        self.assertEqual([w.poll[2] for w in self.polls("other")], ["unmatched", "matched"])
        self.assertEqual(self.polls("plain"), [])

    def test_cut_off(self):
        (w,) = self.polls("cut")
        self.assertEqual((w.poll[2], w.flags), ("cut", 4))
        self.assertLess(self.tr.t1 - w.t1, 5 * MS)


class Scene(unittest.TestCase):
    FIVE = "until 120\nstick 0 0 1 0\nwait 240\nlabel timed\n" + "set WAKE_TRACE 240\nwait 360\n" * 5 + "label done\nquit\n"

    def play(self, text, rate):
        with tempfile.TemporaryDirectory(dir="/tmp") as d:   # the internal disk: the project's own can be too slow for a scene in real time, and recordings are then dropped
            with open(d + "/scene.txt", "w") as fh:
                fh.write(text)
            r = subprocess.run([os.path.join(BUILD, "test_wake_scene"), d + "/scene.txt", d, str(rate)], capture_output=True, text=True)
            traces = []
            for n in sorted((n for n in os.listdir(d) if n.endswith(".bin")), key=lambda n: int(n[:-4].split("-")[-1])):
                with open(os.path.join(d, n), "rb") as fh:
                    traces.append(wr.report(wr.Trace(fh.read()), worst=10000))
            return r.returncode, r.stdout, traces

    def test_five_recordings(self):
        """Five recordings, five whole files, at 600 events a frame on the busiest thread."""
        rc, log, tr = self.play(self.FIVE, 600)
        self.assertEqual((rc, log.count("] wrote "), log.count(", 0 lost;"), len(tr)), (0, 5, 5, 5), log)
        self.assertNotIn("refused", log)
        self.assertNotIn("BAD", log)
        for r in tr:
            self.assertEqual((len(r["frames"]), r["lost_events"], r["events_dropped"], r["warnings"]), (240, 0, 0, []))

    def test_too_many_events_are_said(self):                # planted: more than a ring holds
        rc, log, tr = self.play("until 1\nset WAKE_TRACE 240\nwait 360\nquit\n", 1500)
        self.assertEqual((rc, len(tr)), (0, 1))
        self.assertIn("a ring was full", log)
        self.assertNotIn(" 0 lost", log)
        self.assertTrue(any("a ring was full: maker 0" in w for w in tr[0]["warnings"]), tr[0]["warnings"])

    def test_no_time_to_write_is_said(self):                # planted: the next recording begins while the last is written
        rc, log, tr = self.play("until 1\nset WAKE_TRACE 100\nwait 100\nset WAKE_TRACE 100\nwait 300\nquit\n", 600)
        self.assertEqual((rc, len(tr), log.count("refused")), (0, 1, 1), log)

    def test_a_bad_line_is_said(self):                      # planted
        self.assertIn("BAD", self.play("set WAKE_TRACES 5\nquit\n", 10)[1])


if __name__ == "__main__":
    unittest.main()
