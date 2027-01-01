"""python3 -B tools/gauntlet/test_report.py [FOLDER]: the report from made-up runs of both kinds with known answers. With FOLDER, the page and two made-up films (ffmpeg) are left there to look at."""
import json, random, subprocess, sys, tempfile, unittest
from pathlib import Path
from unittest import mock
sys.path.insert(0, str(Path(__file__).resolve().parent))
import gauntlet as G, report

T0 = 1_800_000_000.0
MAC = {"Mac": "Made-up Mac (MacTest1,1)", "Chip": "Made-up chip", "CPU cores": "10", "GPU cores": "16", "Memory": "48 GB", "macOS": "27.0 (1A1)", "Display": "120 Hz", "Power": "mains", "Power mode": "automatic", "Free disk space": "100 GB of 500 GB"}
PIC = {"Drawn size": "1120x624", "Shown size": "1920x1080", "Upscaler": "FSR 4", "Frame generation": "off", "Frame limit": "60 FPS", "Vsync": "unknown", "Console mode": "seriesx"}


def fake(kind, ms, seed=0, state=None, spike=None, usage=True, drawn=None, gen=False, filmed=False):
    """A run in which place p takes ms(p) for every picture, with a little jitter; GPU busy 900 ms and 5 cores a second."""
    R, rnd, t = Path(tempfile.mkdtemp()), random.Random(seed), T0; rows, log, use, seen = [], [], [], []; f = 0
    def pic(w):
        nonlocal t, f
        if gen: seen.append((t + w / 2000, 1))
        t += w / 1000; f += 1; seen.append((t, 0)); rows.append(f"{f}\t900\t{w:.3f}\t0" if kind == "ours" else f"{f},{t * 1000:.0f},{w:.3f},0")
    def label(n): log.append(f"[xnative] [CONTROL] f3d={f} line=1 label {n}" if kind == "ours" else f"label {n} world={f} unix_ms={t * 1000:.0f}"); use.append({"t": round(t, 2), "label": n, "up": round(t - T0 + 500, 3)})
    for p in G.PLACES["places"]:
        label(p["name"] + ".jump"); [pic(60) for _ in range(20)]; label(p["name"] + ".drive"); a = t
        while t - a < p["seconds"]:
            pic(150 if spike == p["name"] and abs(t - a - 5) < .02 else ms(p) * rnd.uniform(.97, 1.03))
        label(p["name"] + ".drive-end")
        use += [{"t": round(a + k + 1, 2), "s": 1.0, "gpu_ms": {"game": 900, "screen": 4, "others": 1}, "cores": {"game": 5, "others": .5}, "heat": 0, "mains": True, **(state or {})} for k in range(int(p["seconds"]))]
    label("done")
    if kind == "ours": (R / "frames.tsv").write_text("f\td\twall_ms\tpso_cnt\n" + "\n".join(rows) + "\n"); (R / "log.txt").write_text("\n".join(log) + "\n")
    else: (R / "frames.csv").write_text("frame,unix_ms,interval_ms,gpu_errors\n" + "\n".join(rows) + "\n"); (R / "scene.log").write_text("\n".join(log) + "\n")
    ns = lambda x: int((x - T0 + 500 + .02) * 1e9)
    if kind == "ours": (R / "shown.tsv").write_text("frame\teven\thanded_ns\tshown_ns\n" + "".join(f"1\t{100 + m}\t1\t{ns(x)}\n" for x, m in seen))
    else: (R / "winmac.log").write_text("".join(f"pace32 display frame=1 fg={m} shown_ns={ns(x)}\n" for x, m in seen) + "pace32 display frame=2 fg=0 shown_ns=0\n")
    if usage: (R / "usage.jsonl").write_text("\n".join(json.dumps(u) for u in use) + "\n")
    (R / "info.json").write_text(json.dumps({"filmed": filmed, "date": "2027-01-01", "started": T0 + 600 * seed, "version": "1.0", "machine": MAC, "build": {"Version": "1.0", "Commit": f"{'a1' if kind == 'ours' else 'b2'}" * 20, "Uncommitted changes": "none", "Compiler": "unknown", "Build type": "release"},
        "picture": {**PIC, **({"Frame generation": "on", "Kind of frame generation": "Kind " + kind} if gen else {}), **(drawn or {})}, "shaders": {"Shaders": "its own", "Shaders built while playing the route": "0"}, "game": {"Game version": "1.0", "Save": "save"},
        "flags": {"--window": "on", "--quality": "high", **({"XNATIVE_A": "1", "XNATIVE_B": str(seed % 2)} if kind == "ours" else {"WINMAC_C": "1"})}})); return str(R)


def film(R, stem, off, color):
    """A film with a clock whose places start at other seconds than the other's; each place shows its number as a grey step."""
    t, L = off, []
    for p in G.PLACES["places"]: L += [{"label": p["name"] + ".drive", "s": t}, {"label": p["name"] + ".drive-end", "s": t + p["seconds"]}]; t += p["seconds"] + 1 + off / 3
    boxes = ",".join(f"drawbox=x='mod((t-{a['s']})*200\\,1900)':y=600:w=20:h=300:c=white:t=fill:enable='between(t,{a['s']:.2f},{b['s']:.2f})',drawbox=x={60 + 80 * k}:y=200:w=60:h=200:c=yellow:t=fill:enable='between(t,{a['s']:.2f},{b['s']:.2f})'" for k, (a, b) in enumerate(zip(L[::2], L[1::2])))
    subprocess.run(["ffmpeg", "-v", "error", "-y", "-f", "lavfi", "-i", f"color={color}:s=1920x1136:r=60:d={t:.0f},format=yuv420p,drawbox=y=0:h=56:c=red:t=fill,{boxes}", "-c:v", "hevc_videotoolbox", "-b:v", "8M", "-g", "60", "-tag:v", "hvc1", str(R / (stem + ".mov"))], check=True)
    (R / (stem + ".json")).write_text(json.dumps({"width": 1920, "height": 1136, "labels": L, "pictures": int(t * 60), "seconds": t})); (R / (stem + ".info.json")).write_text(json.dumps({"filmed": True, "picture": {"Frame generation": "on", "Kind of frame generation": "Kind " + stem}})); return str(R / (stem + ".mov"))


class Report(unittest.TestCase):
    def setUp(self): self.out = Path(tempfile.mkdtemp())

    def test_short_names_and_options(self):
        self.assertEqual(report.short_name("xnative, version 74","74"), "xnative 74")
        self.assertEqual(report.short_name("WinMac 0.1.21", "v0.1.21 (11385125)"), "WinMac 0.1.21")
        self.assertEqual(report.short_name("Test [debug]", "1.2"), "Test 1.2")
        self.assertEqual(report.short_name("Other (release)", "unknown"), "Other")
        name = "Game, edition"
        run = fake("ours",lambda p:25)
        d = report.build(self.out, [(name,run,None)], hero="hill", short=[(name,"Short")])
        self.assertEqual(d["hero"], "hill")
        self.assertEqual(d["sides"][0]["short"], "Short")
        with self.assertRaises(SystemExit): report.build(self.out, [(name,run,None)], hero="missing")

    def test_headlines(self):
        def game(fps):
            return {"short":"Ours 1","worst":{"fps":fps,"range":[fps-.5,fps+.5],"each":[fps,fps]}}
        self.assertEqual(report.headline([game(35.7)]), "35.7 FPS in the hard places")
        self.assertEqual(report.headline([game(42.4),game(40)]), "Ours 1 is 6% faster in the hard places")
        self.assertEqual(report.headline([game(37.2),game(40)]), "Ours 1 is 7% slower in the hard places")
        self.assertEqual(report.headline([game(41),game(40)]), "Too close to call")
        b = game(40)
        b["worst"]["range"] = None
        self.assertTrue(report.verdict(game(20)["worst"],b["worst"])["close"])

    def test_excluded_runs(self):
        bad,good = fake("ours",lambda p:70),fake("ours",lambda p:25)
        log=Path(bad)/"log.txt"
        log.write_text(log.read_text().replace("label done","label stopped"))
        a = report.build(self.out,[("Main",good,None)])["sides"][0]
        d = report.build(self.out,[("Main",bad+","+good,None),("Other",bad,None)])
        counted,missing = d["sides"]
        self.assertEqual(counted["valid"],[False,True])
        self.assertEqual(counted["typical"]["each_range"],[None,a["typical"]["range"]])
        for k in ("typical","worst"):
            self.assertEqual(counted[k]["fps"],a[k]["fps"])
            self.assertEqual(counted[k]["range"],a[k]["range"])
            self.assertIsNone(missing[k])
            self.assertIsNone(d["diff"][k][1])
        for k in ("spread","smooth"): self.assertEqual(counted[k],a[k])
        self.assertTrue(all(m["run"]==2 for m in counted["slow"]))
        self.assertFalse(missing["slow"])
        self.assertEqual(d["headline"],"No valid run")
        self.assertTrue(all(p["diff"][1] is None for p in d["places"]))
        self.assertIsNone(report.side("Saved",str(self.out/"data/2-other-run1"))["typical"])

    def test_clock_and_route_comparison(self):
        old = G.HERE/"places-1.json"
        route = json.loads(old.read_text())
        with mock.patch.object(G,"PLACES",route):
            run = fake("ours",lambda p:50 if p["name"]=="coast-road" else 25)
        d = report.build(self.out,[("Test",run,None)],also_places=old)
        self.assertEqual(d["also"]["count"],16)
        self.assertAlmostEqual(d["also"]["sides"][0]["typical"]["fps"],40-20*.085,1)
        self.assertAlmostEqual(d["sides"][0]["typical"]["fps"],40,1)
        self.assertEqual(d["paths"][0][0],[-3722.1,-174.0])
        self.assertEqual(len(d["paths"]),12)
        self.assertIsNone(report.camera_paths([{"name":"missing"}]))

    def test_longest_stretch(self):
        slow,fast=[50]*10,[20]*25
        d=report.smoothness({"one":[(1000,slow*2+fast+slow),(1000,slow*3)],"two":[(1000,slow)]})
        self.assertEqual(d,{"longest":1.5,"shares":[[20,87.5],[50,12.5]]})

    def test_unknown_stays_unknown(self):
        run = Path(fake("ours",lambda p:25,drawn={"Frame generation":"unknown"}))
        info=run/"info.json"
        data=json.loads(info.read_text())
        data["flags"]["--window"]="unknown"
        info.write_text(json.dumps(data))
        d=report.build(self.out,[("Game",str(run),None)])
        self.assertEqual(d["state"],"unknown")
        self.assertEqual(d["sides"][0]["flags"]["--window"],"unknown")

    def test_numbers(self):
        D = report.build(self.out, [("A", ",".join(fake("ours", lambda p: 25, s) for s in (1, 2)), None), ("B", ",".join(fake("winmac", lambda p: 40, s) for s in (3, 4)), None)])
        A, B = D["sides"]
        self.assertAlmostEqual(A["typical"]["fps"], 40, 0); self.assertAlmostEqual(B["typical"]["fps"], 25, 0); self.assertAlmostEqual(A["typical"]["gpu_ms"], 22.5, 0); self.assertAlmostEqual(B["typical"]["cpu_ms"], 200, -1)
        self.assertEqual(A["typical"]["below30"], 0); self.assertEqual(B["typical"]["below30"], 100); self.assertGreater(-D["diff"]["typical"][1]["fps"], D["diff"]["typical"][1]["limit"]); self.assertEqual(D["unfair"], [])

    def test_equal_is_chance(self):
        D = report.build(self.out, [("A", ",".join(fake("ours", lambda p: x, 5) for x in (30, 31)), None), ("B", ",".join(fake("ours", lambda p: x, 6) for x in (30.2, 31.2)), None)])
        self.assertLess(abs(D["diff"]["typical"][1]["fps"]), D["diff"]["typical"][1]["limit"])

    def test_stutter_is_found_where_it_was(self):
        n = G.PLACES["places"][2]["name"]; D = report.build(self.out, [("A", fake("ours", lambda p: 25, spike=n), None)]); S = D["sides"][0]["places"]
        self.assertGreater(S[n]["stutters"], 4); self.assertTrue(all(S[p["name"]]["stutters"] == 0 for p in G.PLACES["places"] if p["name"] != n))

    def test_unfair_is_said(self):
        hot = {"heat": 2, "mains": False, "gpu_ms": {"game": 900, "screen": 4, "others": 40}}
        N = " ".join(report.build(self.out, [("A", fake("ours", lambda p: 25), None), ("B", fake("winmac", lambda p: 25, state=hot), None)], ["B has no car."])["unfair"])
        for w in ("B has no car.", "battery", "hot", "Other programs", "one run"): self.assertIn(w, N)

    def test_more_than_two(self):
        D = report.build(self.out, [(n, fake(k, lambda p: x), None) for n, k, x in (("A", "ours", 25), ("B", "winmac", 40), ("C", "winmac", 20), ("D", "ours", 50))])
        self.assertEqual([d and round(d["fps"]) for d in D["diff"]["typical"]], [None, -15, 10, -20])

    def test_details(self):
        D = report.build(self.out, [("A", fake("ours", lambda p: 25, 1) + "," + fake("ours", lambda p: 25, 2), None), ("B", fake("winmac", lambda p: 25, 3, drawn={"Frame generation": "on"}), None)], mixed=True); A = D["sides"][0]
        self.assertIn("Frame generation: off (A), on (B).", D["unfair"]); self.assertEqual(A["flags"]["XNATIVE_B"], "1 / 0"); self.assertEqual(A["details"]["Build"]["Commit"], "a1" * 20)
        d = sorted(p.name for p in (self.out / "data").iterdir()); self.assertEqual(d, ["1-a-run1", "1-a-run2", "2-b-run1", "README.txt"])
        self.assertEqual(len((self.out / "data/1-a-run1/pictures.csv").read_text().splitlines()), 1 + sum(len(r[0]) for r in A["frames"].values()))

    def test_different_frame_generation_is_refused(self):
        with self.assertRaises(SystemExit): report.build(self.out / "x", [("A", fake("ours", lambda p: 25, 1), None), ("B", fake("winmac", lambda p: 25, 3, drawn={"Frame generation": "on"}), None)])
        self.assertFalse((self.out / "x").exists())

    def test_native_and_shown(self):
        on = [(n, ",".join(fake(k, lambda p: ms, s + i, gen=True) for i in (0, 1)), None) for n, k, ms, s in (("A", "ours", 32, 1), ("B", "winmac", 40, 3))]; off = [(n, ",".join(fake(k, lambda p: ms, s + i) for i in (0, 1))) for n, k, ms, s in (("A", "ours", 30, 5), ("B", "winmac", 35, 7))]
        D = report.build(self.out, on, without=off); A, B = D["sides"]; self.assertEqual((D["state"], D["kinds"]), ("on", ["Kind ours", "Kind winmac"]))
        for s, ms in ((A, 32), (B, 40)): self.assertAlmostEqual(s["typical"]["fps"], 1000 / ms, 0); self.assertAlmostEqual(s["typical"]["shown"], 2000 / ms, 0); self.assertAlmostEqual(s["typical"]["made"], 50, 0); self.assertLess(s["typical"]["uneven"], 1.5)
        self.assertAlmostEqual(D["off"][0]["cost"]["typical"]["fps"], 1000 / 32 - 1000 / 30, 0); self.assertAlmostEqual(D["off"][1]["typical"]["fps"], 1000 / 35, 0); self.assertTrue((self.out / "data/1-a-without-frame-generation-run1").is_dir())
        for bad in ((off, on), (on, [off[0]]), (on, [off[0], ("B", on[1][1])])):
            with self.assertRaises(SystemExit): report.build(self.out / "x", [(*g, None)[:3] for g in bad[0]], without=[g[:2] for g in bad[1]])
        for p in D["places"]:
            self.assertEqual(p["offdiff"][1],report.verdict(*(s["places"][p["name"]] for s in D["off"])))
        import gauntlet
        gauntlet.check(Path(on[1][1].split(",")[0]), "on"); gauntlet.check(Path(off[0][1].split(",")[0]))
        with self.assertRaises(SystemExit): gauntlet.check(Path(on[0][1].split(",")[0]))
        with self.assertRaises(SystemExit): gauntlet.check(Path(fake("winmac", lambda p: 30, drawn={"Frame generation": "on"})), "on")   # said to be on, but no made-up picture reached the screen

    def test_ranges_and_old_scores(self):
        a, b = (fake("ours", lambda p: ms if not p["worst"] else ms+9, k, gen=True) for k, ms in enumerate((25, 27)))
        games = [("A", a + "," + b, None)]
        D = report.build(self.out, games); s = D["sides"][0]
        page = (self.out / "index.html").read_bytes()
        self.assertEqual(D, report.build(self.out, games))
        self.assertEqual(page, (self.out / "index.html").read_bytes())
        raw = [G.result(Path(f)) for f in (a, b)]
        for name in ("typical", "worst", *s["places"]):
            pick = lambda r: r[name] if name in r else r["places"][name]
            q = pick(s)
            for k in ("fps", "below30", "ms", "low1"): self.assertEqual(q[k], round(sum(pick(r)[k] for r in raw)/2, 2))
            for k, key in (("fps", "range"), ("low1", "low1_range"), ("shown", "shown_range")):
                lo, hi = q[key]; self.assertLessEqual(lo, q[k]); self.assertGreaterEqual(hi, q[k])
            self.assertGreater(q["range"][1] - q["range"][0], 10 * abs(q["each"][0] - q["each"][1]))
        self.assertIn(b"Only 2 runs", page)

    def test_half_seconds_and_single_run(self):
        # The same pictures in a different order. Only the long groups should give a wide range.
        width = lambda w: max(report.bootstrap(w, random.Random(4))["fps"]) - min(report.bootstrap(w, random.Random(4))["fps"])
        self.assertEqual(width([20, 30]*200), 0)
        self.assertGreater(width([20]*200 + [30]*200), 3)
        d = report.build(self.out, [("A", fake("ours", lambda p: 30), None), ("B", fake("winmac", lambda p: 30), None)])
        self.assertTrue(d["diff"]["typical"][1]["close"])
        self.assertIsNone(d["diff"]["typical"][1]["limit"])
        r = d["sides"][0]["typical"]; self.assertLess(r["range"][0], r["range"][1])
        self.assertEqual(d["headline"], "Too close to call")

    def test_slowest_seconds(self):
        # The slow stretch begins between whole seconds, in the second run only.
        a = {"timings": {str(i): [(1000, [25]*160), (1000, [25]*13 + [50-i]*20 + [25]*120)] for i in range(6)}}
        b = {"timings": {p: [(1000, [40]*100), (1000, [20]*200)] for p in a["timings"]}}
        report.moments([a,b]); m = a["slow"][0]
        self.assertEqual((m["place"], m["second"], m["run"], m["fps"], m["ms"]), ("0", 1.325, 2, 20, 50))
        self.assertEqual(m["same"]["fps"],30)
        self.assertLess(m["same"]["range"][0],20)
        self.assertEqual(m["others"], [{"side": 1, "slow": 1, "runs": 2}])
        for s in (a,b):
            self.assertEqual(len(s["slow"]), 8)
            self.assertEqual(sorted(x["fps"] for x in s["slow"]), [x["fps"] for x in s["slow"]])
            for p in {m["place"] for m in s["slow"]}:
                t = sorted(m["second"] for m in s["slow"] if m["place"] == p)
                self.assertLessEqual(len(t), 2)
                if len(t)==2: self.assertGreaterEqual(t[1]-t[0], .99999)

    def test_stills_and_phone(self):
        games = []; r = fake("ours", lambda p: 35)
        for k in (1,2):
            f = self.out / f"sample{k}.mov"; f.touch()
            labels = [{"label": p["name"]+suffix, "s": k*10+t} for p in G.PLACES["places"] for suffix,t in ((".drive",0),(".drive-end",12))]
            f.with_suffix(".json").write_text(json.dumps({"labels":labels,"width":1920,"height":1136}))
            games.append((str(k), r, str(f)))
        phone = self.out / "phone.html"
        custom = G.PLACES["places"][0]
        with mock.patch.object(report.shutil, "which", return_value="ffmpeg"), mock.patch.object(report, "still", return_value="data:image/jpeg;base64,/9j/2Q==") as pic, mock.patch.dict(custom, still=2.5):
            D = report.build(self.out, games, stills=True, small=phone)
            seeks = [c.args for c in pic.call_args_list if not isinstance(c.args[0], bytes)]
            self.assertEqual(len(seeks), 2*(len(D["places"])+8))
            self.assertEqual(seeks[0][1:], (12.5,5,800,56))
            middle = next(k for k,p in enumerate(G.PLACES["places"]) if "still" not in p)
            self.assertEqual(seeks[middle][1], 16)
            chosen = G.PLACES["places"][1]
            self.assertAlmostEqual(seeks[1][1], 10+chosen["still"])
            self.assertEqual(seeks[3][3], 1600)
            self.assertEqual(D["hero"], "west-dusk")
            for j,s in enumerate(D["sides"]):
                self.assertEqual(set(s["stills"]), set(s["places"]))
                self.assertEqual(s["film_info"]["crop"], 56)
                m = s["slow"][0]
                self.assertAlmostEqual(seeks[j*20+12][1], 10*(j+1)+m["second"]+.5)
            self.assertEqual(sum(c.args[3]==480 for c in pic.call_args_list), 40)
        self.assertEqual(D["places"][0]["film"], [10,20])
        t = phone.read_text(); self.assertLess(phone.stat().st_size, 3_000_000)
        self.assertEqual(t.count("data:image/jpeg;base64,"), 41)
        self.assertNotIn("film-1.mov", t); self.assertNotIn("film-2.mov", t)
        small = json.JSONDecoder().raw_decode(t.split("const D=")[1])[0]
        self.assertTrue(all(p["film"] is None for p in small["places"]))
        self.assertEqual(small["sides"][0]["typical"], D["sides"][0]["typical"])
        with mock.patch.object(report.shutil, "which", return_value=None), mock.patch.object(report, "still") as pic:
            report.add_stills(D, self.out); pic.assert_not_called()
        with mock.patch.object(report.subprocess, "run", return_value=subprocess.CompletedProcess([],0,b"\xff\xd8\xff\xd9")) as ff:
            self.assertTrue(report.still(f, 2, width=800, crop=56).startswith("data:image/jpeg;base64,"))
            cmd = ff.call_args.args[0]
            self.assertIn("crop=iw:ih-56:0:56:exact=1,scale=800:450",cmd)
            self.assertLess(cmd.index("-ss"),cmd.index("-i"))
            self.assertEqual(cmd[cmd.index("-hwaccel")+1],"none")
            self.assertTrue(all(cmd[i+1]=="1" for i,flag in enumerate(cmd) if flag in ("-threads","-filter_threads")))

    def test_title_inside_an_almost_widescreen_window(self):
        pixels = bytes([47])*3440*64 + bytes([50]*8+[100]*8)*215*(104-64)
        with mock.patch.object(report.shutil,"which",return_value="ffmpeg"), mock.patch.object(report.subprocess,"run",return_value=subprocess.CompletedProcess([],0,pixels)) as read:
            self.assertEqual(report.window_crop("film",3456,2020,2,42),76)
            read.assert_not_called()
            self.assertEqual(report.window_crop("film",3440,1940,2,42),64)
            read.assert_called_once()
        with mock.patch.object(report.shutil,"which",return_value=None):
            self.assertEqual(report.window_crop("film",3440,1940,2,42),5)

    def test_large_phone_page_keeps_all_samples(self):
        import base64, gzip
        d = {"sides":[{"slow":[], "frames":{"hill":[[30.5]*650000]}}], "places":[]}
        page = report.phone(d, self.out)
        self.assertLess(len(page), 3_000_000)
        raw = gzip.decompress(base64.b64decode(page.split(b"atob('")[1].split(b"'")[0]))
        self.assertEqual(json.loads(raw)["sides"], d["sides"])

    def test_phone_reduces_quality_before_losing_comparisons(self):
        picture="data:image/jpeg;base64,/9j/2Q=="
        d={"places":[{"name":"hill"}],"sides":[{"stills":{"hill":picture},"slow":[]} for _ in range(2)]}
        def size(data):
            return b"x"*3_000_000 if data["sides"][1].get("stills") else json.dumps(data).encode()
        with mock.patch.object(report,"render",side_effect=size), mock.patch.object(report,"still",return_value=picture) as resize:
            page=json.loads(report.phone(d,self.out))
        qualities=[call.args[2] for call in resize.call_args_list]
        self.assertEqual(qualities,sorted(qualities))
        self.assertGreater(len(set(qualities)),1)
        self.assertIn("hill",page["sides"][0]["stills"])
        self.assertNotIn("stills",page["sides"][1])
        self.assertIn("stills",d["sides"][1])

    def test_strip_and_picture_spread(self):
        r = fake("ours", lambda p: 25, spike="hill"); d = report.build(self.out, [("A", r, None)], stills=True)
        self.assertEqual([p["name"] for p in d["places"]], [p["name"] for p in G.PLACES["places"]])
        s = d["sides"][0]; h = s["spread"]["hill"]
        self.assertEqual(sum(h["counts"]), G.read(Path(r))[0]["hill"]["pictures"])
        self.assertGreater(h["counts"][-1], 0); self.assertGreater(h["p95"], h["median"])
        self.assertTrue(all("still" not in m for m in s["slow"]))
        t = (self.out / "index.html").read_text()
        for marker in ('<dialog', 'data-place=', 'p.name', '33.3 ms', 'class="hist"', 'id="strip"', 'id="needle"'):
            self.assertIn(marker, t)

    def test_steps(self):
        f = self.out / "steps.json"
        f.write_text(json.dumps({"places":{"hill":[["step"+str(i),i/2] for i in range(1,11)]}}))
        d = report.build(self.out, [("A", fake("ours", lambda p: 30), None)], steps=[("A",f)])
        parts = d["sides"][0]["steps"]["hill"]
        self.assertEqual(len(parts),8); self.assertEqual(parts[0],["step10",5]); self.assertEqual(parts[-1],["All others",3])
        self.assertEqual(sum(x for _,x in parts),27.5)
        self.assertIn("different run", (self.out / "index.html").read_text())
        with self.assertRaises(SystemExit): report.build(self.out, [("A","",None)], steps=[("B",f)])

    def test_history(self):
        f = self.out / "history.json"; games = [("A", fake("ours", lambda p: 30), None), ("B", fake("ours", lambda p: 39), None)]
        first = report.build(self.out, games, append_history=f)
        row, = json.loads(f.read_text())
        self.assertEqual(row["commit"], "a1"*4); self.assertEqual(row["date"], "2027-01-01")
        self.assertEqual(row["typical"], first["sides"][0]["typical"]["fps"])
        self.assertEqual(row["worst_range"], first["sides"][0]["worst"]["range"])
        f.write_text(json.dumps([dict(row, route=99, version="old"),row]))
        d = report.build(self.out, games[:1], history=f, append_history=f)
        self.assertEqual(d["omitted"], ["old"]); self.assertEqual(d["history"], [row,row])
        self.assertEqual(len(json.loads(f.read_text())),3)

    def test_extra_stays_separate(self):
        main = [("A", fake("ours", lambda p: 20), None)]
        r = Path(fake("ours", lambda p: 60)); f = r / "log.txt"
        f.write_text(f.read_text().replace("fast-road.", "rare."))
        (r / "extra.json").write_text(json.dumps({"version":3, "places":[dict(G.PLACES["places"][0],name="rare",weight=0)]}))
        before = report.build(self.out, main); d = report.build(self.out, main, extra=[("A", str(r))])
        self.assertEqual(before["sides"], d["sides"]); self.assertEqual(before["places"], d["places"])
        self.assertEqual(d["extra"]["version"], 3)
        self.assertAlmostEqual(d["extra"]["sides"][0]["score"]["fps"], 1000/60, 1)
        self.assertNotIn("rare", d["sides"][0]["places"])
        self.assertTrue((self.out/"data/1-a-extra-run1/pictures.csv").is_file())

    def test_page_order_and_export(self):
        run = fake("ours", lambda p: 35, gen=True)
        a = report.build(self.out, [("A", run, None)])
        d = report.build(self.out/"copy", [("A", str(self.out/"data/1-a-run1"), None)])
        self.assertTrue(d["sides"][0]["archive"]); self.assertIn("rounded", " ".join(d["unfair"]))
        self.assertIsNone(d["sides"][0]["typical"]["shown_range"])
        self.assertAlmostEqual(a["sides"][0]["typical"]["fps"], d["sides"][0]["typical"]["fps"], 1)
        t = (self.out/"index.html").read_text()
        order = [t.index('id="'+k+'"') for k in ("totals","watch","slow","places","smooth","rare","history","steps","details")]
        self.assertEqual(order,sorted(order))
        for marker in ("prefers-reduced-motion","@media(max-width:600px)","overflow-x:auto","pointerdown","pointermove","popovertarget","showModal","--c0:#257de0","--c1:#f47230"):
            self.assertIn(marker,t)
        self.assertNotRegex(t, r'<p(?:\s|>)')
        for old in ("Along the route", "Worst case", "Zero is perfectly smooth", "standard deviation", 'id="seek"', "String.fromCharCode"):
            self.assertNotIn(old, t)
        self.assertNotRegex(t,r'(?:src|href)="https?://')

    def test_a_filmed_run_gives_no_numbers(self):
        with self.assertRaises(SystemExit): report.build(self.out, [("A", fake("ours", lambda p: 25, filmed=True), None)])

    def test_paths_are_shortened(self):
        import details, os
        for a, b in (("/Users/me/x/y.txt", "y.txt"), ("Z:\\Users\\me\\y.txt", "y.txt"), ("--a /Volumes/v/b/c 1920x1080 on/off", "--a c 1920x1080 on/off"), ("1:0:32", "1:0:32"), ("a=/Users/me/q,/tmp/r", "a=q,r"), ("/Users/me/My Files/z", "z"), ("16/9", "16/9")): self.assertEqual(details.plain(a), b)

    def test_details_of_a_live_program(self):
        import details, os, sys, time
        p = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(20)", "--cache", "/Users/me/c"], env={**os.environ, "XNATIVE_X": "/Volumes/v/pack", "MY_TOKEN": "s3cret", "WINMAC_API_KEY": "s3cret"})
        try: time.sleep(.5); seen = details.program(p.pid)
        finally: p.kill(); p.wait()
        # This checks the child's flags. It need not inspect the Mac, the Python build or any installed game.
        with mock.patch.object(details, "machine", return_value=MAC), mock.patch.object(details, "game", return_value={}), mock.patch.object(details, "commit_of", return_value=("unknown", "unknown", None)):
            i = details.write(self.out, seen, self.out / "log.txt", T0)
        self.assertEqual(i["flags"]["XNATIVE_X"], "pack"); self.assertEqual(i["flags"]["--cache"], "c"); self.assertNotIn("s3cret", json.dumps(i)); self.assertEqual(i["picture"]["Drawn size"], "unknown")

    def test_usage_takes_its_own_game(self):
        import os, sys, time, usage
        mine, other = self.out / "mine", self.out / "other"; ps = [subprocess.Popen([sys.executable, "-c", "import time; time.sleep(20)"], env={**os.environ, "XNATIVE_CONTROL": f"{d}/control.txt"}) for d in (mine, other)]
        try: time.sleep(.5); rows = [(str(p.pid), "1", "0:00", "game") for p in ps]; self.assertEqual(set(usage.ours(rows, "game", str(mine))), {str(ps[0].pid)})
        finally: [p.kill() for p in ps]; [p.wait() for p in ps]

    def test_windows_are_not_other_programs(self):   # macOS shows every picture of the game itself, more so with frame generation
        s = {"gpu_ms": {"game": 900, "screen": 60, "others": 0}}; N = " ".join(report.build(self.out, [("A", fake("ours", lambda p: 25, state=s), None), ("B", fake("winmac", lambda p: 30, state=s), None)])["unfair"])
        self.assertNotIn("Other programs", N)

    def test_load_on_the_mac(self):
        import report as r
        row = lambda g, h, m, **k: {"cores": {"game": g, "helpers": h, "others": 9}, "gpu_ms": {"game": 950, "screen": 30}, "mem_gb": {"game": m, "helpers": .5}, **k}
        A = [row(8, .5, 20, swap_mb=0, mac_mw=[1000000, 100]), row(9, .5, 22, swap_mb=512, mac_mw=[10000000, 220])]; U = r.machine_use(A, A)
        self.assertEqual({k: round(v, 2) for k, v in U.items()}, {"cores": 9.0, "cores_high": 9.5, "gpu": 95.0, "memory": 21.5, "memory_high": 22.5, "swap": .5, "watts": 75.0})
        self.assertEqual(r.together_use([U, {**U, "cores": 7.0, "memory_high": 30}])["memory_high"], 30); self.assertEqual(r.together_use([]), {})
        old = r.build(self.out, [("A", fake("ours", lambda p: 25), None)])["sides"][0]["use"]; self.assertEqual(old, {"cores": 5, "cores_high": 5, "gpu": 90})

    def test_without_usage(self): self.assertNotIn("gpu_ms", report.build(self.out, [("A", fake("ours", lambda p: 25, usage=False), None)])["sides"][0]["typical"])

    def test_nothing_private(self):
        r = fake("ours", lambda p: 25); report.build(self.out, [("A </script><b>", r, None)]); t = (self.out / "index.html").read_text()
        for w in ("/Users", "/Volumes", "/private", "/var/", r, "A </script>"): self.assertNotIn(w, t)


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        o = Path(sys.argv[1]); o.mkdir(parents=True, exist_ok=True); hard = lambda x: lambda p: x * (1.25 if p["worst"] else 1); q = G.PLACES["places"][1]["name"]
        A = ("Game A (made up)", ",".join(fake("ours", hard(30 + s / 9), s, spike=q, gen=True) for s in (1, 2)), film(o, "a", 1.5, "navy")); B = ("Game B (made up)", ",".join(fake("winmac", hard(32.5 + s / 9), s, gen=True) for s in (3, 4)), film(o, "b", 4, "darkgreen"))
        C = ("Game C, no film (made up)", fake("winmac", hard(27), 7, gen=True), None); note = ["Made-up numbers and films, to try the page."]
        report.build(o, [A, B], note, without=[(A[0], fake("ours", hard(29), 11)), (B[0], fake("winmac", hard(30), 12))]); report.build(o / "three", [A, C, B], note); report.build(o / "one", [("Game C, off (made up)", fake("winmac", hard(27), 7), None)], note)
        print(o / "index.html")
    else: unittest.main()
