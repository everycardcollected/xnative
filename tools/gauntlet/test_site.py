"""Exercise the site commands with fake movies, including repeat publication."""
from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import runpy
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import publish
import report
from test_publish import sample, COVER, fake_picture

# Python already has a built-in startup module called site.
main = runpy.run_path(str(Path(__file__).with_name("site.py")))["main"]


def snapshot(folder):
    return {str(path.relative_to(folder)): path.read_bytes() for path in publish.files(folder)}


class Site(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        self.src, self.site = root / "input", root / "site"
        (self.src / "data").mkdir(parents=True)
        (self.src / "data/README.txt").write_text("save_play_280")
        for i in (1, 2):
            (self.src / f"film-{i}.mov").write_bytes(b"film")
        draw = mock.patch.object(publish, "picture", side_effect=fake_picture)
        self.picture = draw.start()
        self.addCleanup(draw.stop)
        self.external = ["--site-at", "https://pages.example/game/"]

    def add(self, version, *args, route=2, name=None):
        data = sample()
        data.update(made="2026-12-25", version=route, headline=f"Game {version} <test>")
        for side, game, build, fps in zip(data["sides"], ["xnative", "WinMac"], [version, "0.1"], [version/2, 30]):
            side["details"]["Build"] = {"Version": str(build), "Commit": "abc123"}
            side.update(name=game, short=f"{game} {build}", typical=dict(fps=fps, range=[fps-1, fps+1]),
                        worst=dict(fps=fps-3, range=None))
        (self.src / "index.html").write_bytes(report.render(data))
        with redirect_stdout(io.StringIO()):
            return main(["add", str(self.src), str(self.site), "--name", name or f"v{version}", *args])

    def test_one_version_from_disk(self):
        html = self.add(74).read_text()
        self.assertEqual(html.count('class="bar"'), 2)
        self.assertNotIn('class="plot"', html)
        self.assertNotIn("Earlier reports", html)
        self.assertIn("Game 74 &lt;test&gt;", html)
        self.assertIn('href="v74/index.html"', html)
        self.assertIn('content="v74/cover.jpg"', html)
        self.assertNotIn("{{", html)
        self.assertTrue((self.site / ".nojekyll").is_file())
        page = (self.site / "v74/index.html").read_text()
        self.assertIn('href="../index.html"', page)
        self.assertIn('content="cover.jpg"', page)
        self.assertIn('"video":null', page)
        self.assertNotIn('film-1.mov',page)
        self.assertNotIn('<iframe',page)
        self.assertNotIn('<script src=',page)
        self.assertIn('strict-origin-when-cross-origin',page)
        self.assertIn('Full size · 1:1',page)
        self.assertEqual((self.site / "v74/cover.jpg").read_bytes(), COVER)
        self.assertEqual((self.site / "v74/data/README.txt").read_text(), "the same save")
        self.assertEqual(len(list((self.site / "v74/pictures").glob("*.webp"))), 4)
        item, = json.loads((self.site / "reports.json").read_text())
        self.assertEqual((item["name"],item["version"],item["commit"],item["route"]),("v74","74","abc123",2))
        self.assertEqual(item["games"][0]["typical"], {"fps":37,"range":[36,38]})
        self.assertEqual(item["games"][1]["worst"], {"fps":27,"range":None})
        self.assertEqual(item["date"],"2026-12-25")
        self.assertNotIn("save_play",json.dumps(item))
        main(["check",str(self.site)])

    def test_link_and_immutable_history(self):
        page = self.add(74,*self.external, "--video","https://youtu.be/abcdef12345")
        published = (self.site / "v74/index.html").read_text()
        self.assertIn('"video":"abcdef12345"',published)
        self.assertIn('property="og:image" content="https://pages.example/game/v74/cover.jpg"',published)
        self.assertIn('property="og:url" content="https://pages.example/game/v74/"',published)
        self.assertIn('property="og:url" content="https://pages.example/game/"',page.read_text())
        self.assertIn('property="og:image" content="https://pages.example/game/v74/cover.jpg"',page.read_text())
        self.assertFalse((self.site/"v74/clips").exists())
        old = snapshot(self.site/"v74")
        with self.assertRaisesRegex(ValueError,"already exists"):
            self.add(74,*self.external)
        html = self.add(77,*self.external).read_text()
        self.assertEqual(old, (snapshot(self.site/"v74")))
        self.assertEqual(html.count('class="trend"'),2)
        self.assertEqual(html.count('class="ref"'),2)
        self.assertIn('class="card" href="v74/index.html"',html)
        self.assertIn('class="open" href="v77/index.html"',html)
        self.assertIn('WinMac 0.1 · 30.0',html)
        self.add(77,*self.external,"--replace")
        self.assertEqual(old, snapshot(self.site/"v74"))
        self.assertEqual(len(json.loads((self.site/"reports.json").read_text())),2)

    def test_attach_does_not_rebuild(self):
        self.add(74,*self.external)
        self.add(77)
        old = snapshot(self.site)
        self.picture.reset_mock()
        page = main(["video",str(self.site),"v74","https://www.youtube.com/watch?v=abc-def_123"])
        self.picture.assert_not_called()
        updated = snapshot(self.site)
        self.assertEqual({k for k in updated if updated[k]!=old[k]}, {"v74/index.html","reports.json"})
        self.assertEqual(old["v74/index.html"].replace(b'"video":null', b'"video":"abc-def_123"'),page.read_bytes())
        self.assertEqual(json.loads(updated["reports.json"])[1]["video"],"abc-def_123")
        main(["video",str(self.site),"v74","abcdef12345"])
        self.assertNotIn("abc-def_123",page.read_text())

    def test_label_note_and_search_engines(self):
        for on in (True, False):
            self.add(74, *(["--unlisted", "--label", "First <test>", "--note", "Two laps & a film"] if on else ["--replace"]))
            start, page = ((self.site / f).read_text() for f in ("index.html", "v74/index.html"))
            for html in (start, page): self.assertEqual("noindex" in html, on)
            self.assertEqual("First &lt;test&gt; · v74" in start, on); self.assertEqual("Two laps &amp; a film" in start, on)
            self.assertEqual('"note":"Two laps & a film"' in page, on)

    def test_upload_only_when_asked(self):
        import youtube
        with mock.patch.object(youtube, "Keys"), mock.patch.object(youtube, "upload", return_value="abcdefghijk") as up:
            self.add(74)
            for bad in (["--upload"], ["--film", "f"], ["--public"], ["--film", "f", "--upload", "--video", "abcdefghijk"]):
                with self.assertRaises(ValueError): self.add(75, *bad)
            up.assert_not_called(); self.assertFalse((self.site / "v75").exists())
            self.add(76, "--film", "f", "--upload", *self.external)
            self.assertEqual(up.call_args.args[2], "unlisted"); self.assertEqual(up.call_args.kwargs["report"], "https://pages.example/game/v76/")
            main(["upload", str(self.site), "v74", "f", "--public"])
            self.assertEqual(up.call_args.args[2], "public"); self.assertEqual(up.call_args.kwargs["report"], "")
        self.assertEqual([e["video"] for e in json.loads((self.site / "reports.json").read_text())], ["abcdefghijk"] * 2)

    def test_routes_and_archive(self):
        self.add(77,route=3)
        html = self.add(74,route=2).read_text()
        self.assertIn("Other routes excluded",html)
        self.assertIn('class="open" href="v77/index.html"',html)
        self.assertEqual(html.count('class="bar"'),2)
        html = self.add(80,route=3).read_text()
        self.assertEqual(html.count('class="trend"'),2)
        self.assertNotIn("v74/index.html",html.split('id="older"')[0])
        self.assertEqual(html.count('class="card"'),2)

    def test_check_and_failed_replace(self):
        self.add(74,*self.external)
        check = ["check",str(self.site)]
        self.assertIn("Site size",main(check))
        with self.assertRaisesRegex(ValueError,"reports.json: abc123"):
            main(check+["--forbid","abc123"])
        before = snapshot(self.site)
        self.picture.side_effect = ValueError("No picture")
        with self.assertRaisesRegex(ValueError,"No picture"):
            self.add(74,*self.external,"--replace")
        self.assertEqual(before,snapshot(self.site))

    def test_size_warnings(self):
        self.add(74)
        fake = mock.Mock()
        fake.stat.return_value.st_size = 800_000_001
        fake.relative_to.return_value = "large.html"
        with mock.patch.object(publish, "files", return_value=[fake]), mock.patch.object(publish,"check"):
            result = main(["check",str(self.site)])
        self.assertIn("large.html exceeds 50 MB",result)
        self.assertIn("site exceeds 800 MB",result)

    def test_bad_names(self):
        for name in ("../a", ".git", "a/b", "reports.json", "index.html", "v74?"):
            with self.assertRaises(ValueError):
                self.add(74,name=name)
        with self.assertRaises(ValueError):
            self.add(74,"--site-at","/local")
        self.picture.assert_not_called()

    def test_replace_leaves_unrelated_files_alone(self):
        self.add(74)
        (self.site / "v74/notes.txt").write_text("Keep me")
        before = snapshot(self.site)
        with self.assertRaisesRegex(ValueError, "notes.txt"):
            self.add(74, "--replace")
        self.assertEqual(snapshot(self.site), before)


if __name__ == "__main__":
    unittest.main()
