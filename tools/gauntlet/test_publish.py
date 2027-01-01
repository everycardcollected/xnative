"""Publication tests use tiny stand-ins for both the movies and the pictures."""
import base64
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import publish
import report


COVER = b"\xff\xd8\xff\xd9"
STILL = "data:image/jpeg;base64," + base64.b64encode(COVER).decode()


def sample():
    def side(name, number):
        return {"name": name, "short": name, "film": f"film-{number}.mov",
                "film_info": {"height": 1100, "crop": 10*number}, "stills": {"hill": STILL, "fast-road": STILL},
                "flags": {"--save-dir": "save_play_280", "setting: save_dir": "save_play_280",
                          "WINMAC_METAL_BUFFER_CACHE": "1", "--cache": "cold-run-folder"},
                "details": {"Game": {"Save": "save_play_280"}, "Machine": {"Host name": "beach-mac"}}}
    return {"headline": "A quick test <demo>", "cover": STILL, "hero": "hill",
            "sides": [side("Game & more", 1), side("Another", 2)],
            "places": [{"name": "hill", "film": [18.125, 23], "seconds": 4.5},
                       {"name": "fast-road", "film": [55, 59], "seconds": 7.1},
                       {"name": "missing", "film": None, "seconds": 8}],
            "unfair": ["Save: save_play_280. Recorded on beach-mac.", "User /Users/visitor/Documents/game"]}


WEBP = b"RIFF\x10\0\0\0WEBPVP8 \x04\0\0\0test"


def fake_picture(film, time, crop, target):
    target.write_bytes(WEBP)


class Publish(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.src = self.root / "original"
        self.out = self.root / "site"
        self.src.mkdir()
        self.raw = self.src / "data" / "1-secret-run1"
        self.raw.mkdir(parents=True)
        self.data = sample()
        (self.src / "index.html").write_bytes(report.render(self.data))
        for side in self.data["sides"]:
            (self.src / side["film"]).write_bytes(b"fake")
        (self.raw / "info.json").write_text(json.dumps({
            "game": {"Save": "save_play_280"}, "user": "private-user", "machine": {"hostname": "beach-mac"},
            "flags": {"setting: save_dir": "save_play_280", "XNATIVE_GFX_FILE": "1-secret-run1.txt"}}))
        (self.raw / "pictures.csv").write_text("place,picture,ms\nhill,0,28.7\n")
        (self.raw / "usage.jsonl").write_text('{"t":123,"label":"hill.drive"}\n')
        (self.raw.parent / "README.txt").write_text("1-secret-run1 · visitor@example.com · save_play_280 · /Volumes/drive/private\n")

    def options(self, *extra):
        return publish.arguments([str(self.src), str(self.out), *extra])

    def test_recordings(self):
        films = publish.recordings(self.src, self.data)
        self.assertEqual(films, [(1, self.src/"film-1.mov", 10), (2, self.src/"film-2.mov", 20)])
        self.data["sides"].insert(0, {"name": "No film"})
        self.assertEqual([i for i, _, _ in publish.recordings(self.src, self.data)], [2, 3])
        for key in ("../hill", "missing", "/abc", "x/y"):
            self.data["places"][0]["name"] = key
            with self.assertRaises(ValueError):
                publish.recordings(self.src, self.data)

    def test_webp_command(self):
        with mock.patch.object(subprocess, "check_output", return_value=b"png") as ff, \
                mock.patch.object(subprocess, "run") as web:
            publish.picture(self.src/"film-1.mov", 23.25, 76, self.root/"x.webp")
        args = ff.call_args.args[0]
        self.assertLess(args.index("-ss"), args.index("-i"))
        self.assertIn("crop=iw:ih-76:0:76:exact=1,scale=1920:1080:flags=lanczos", args)
        self.assertIn("90", web.call_args.args[0])
        self.assertEqual(web.call_args.kwargs["input"], b"png")

    def test_a_queue_running_as_root_still_guards_the_real_name(self):
        import details, os, pwd
        real = pwd.getpwuid(details.HERE.stat().st_uid).pw_name
        with mock.patch.dict(os.environ, {"USER": "root", "LOGNAME": "root"}), mock.patch.object(os, "getuid", return_value=0):
            self.assertEqual(details.logins(), {real} - {"root"}); p = publish.Privacy(); p.prepare(); p.check("page", ":root{color:red}")
            if len(real) > 2 and real != "root":
                with self.assertRaises(ValueError): p.check("page", f"made by {real}")
                self.assertEqual(details.plain(f"by {real}, root"), "by user, root")

    def test_check_reads_text_and_pictures(self):
        sub = self.out / "data" / "lap-1"
        sub.mkdir(parents=True)
        path = sub / "info.json"
        with mock.patch.object(publish,"identities",return_value={"someone","private-mac"}):
            for bad in ("/Users/","/Volumes/","/private/","Someone","private-mac","save_play_17",
                        "visitor@example.net","hide-me",r"\u0073ave_play"):
                path.write_text(json.dumps({"text":bad}) if not bad.startswith("\\") else '{"text":"'+bad+'"}')
                with self.assertRaisesRegex(ValueError,"info.json: .+"):publish.check(self.out,["hide-me"])
            path.write_text('{"text":"someones"}')
            publish.check(self.out)
            path = sub / "README.txt"
            path.write_text("save_play")
            with self.assertRaisesRegex(ValueError,"README.txt: save_play"):publish.check(self.out)
            path.unlink()
            picture = self.out / "test.webp"
            picture.write_bytes(WEBP)
            publish.check(self.out)
            picture.write_bytes(WEBP+b"extra")
            with self.assertRaisesRegex(ValueError, "test.webp"):
                publish.check(self.out)

    def test_whole_folder(self):
        before = {p:p.read_bytes() for p in publish.files(self.src)}
        self.data["places"][0]["still"] = 1.25
        (self.src/"index.html").write_bytes(report.render(self.data))
        before[self.src/"index.html"] = (self.src/"index.html").read_bytes()
        with mock.patch.object(publish,"picture",side_effect=fake_picture) as picture:
            page = publish.publish(self.options("--data"))
        self.assertEqual([c.args[1] for c in picture.call_args_list], [19.375,24.25,58.55,62.55])
        self.assertEqual({p.name for p in self.out.iterdir()}, {"index.html","pictures","cover.jpg","data"})
        self.assertEqual({p:p.read_bytes() for p in publish.files(self.src)},before)
        text = page.read_text()
        result = json.JSONDecoder().raw_decode(text.split("const D=")[1])[0]
        self.assertIsNone(result["video"])
        self.assertEqual(result["sides"][0]["stills"]["hill"], STILL)
        self.assertEqual(result["sides"][1]["pictures"]["hill"], "pictures/hill-2.webp")
        self.assertEqual(result["sides"][0]["details"]["Game"]["Save"], "the same save")
        self.assertIn("Game &amp; more",text)
        self.assertIn('property="og:image" content="cover.jpg"',text)
        self.assertIn("data:image/svg+xml",text)
        for path in publish.files(self.out):
            if path.suffix in (".jpg",".webp"):
                continue
            for word in ("1-secret-run1","save_play","private-user","beach-mac","@example.com",
                         "/Volumes/","/Users/","film-1.mov","cold-run-folder"):
                self.assertNotIn(word,path.read_text())
                self.assertNotIn(word,path.name)
        self.assertEqual((self.out/"data/game-1-lap-1/pictures.csv").read_bytes(),(self.raw/"pictures.csv").read_bytes())

    def test_reject_overlap_and_links(self):
        for dest in (self.src,self.src/"site",self.root):
            with self.assertRaises(ValueError):
                publish.publish(publish.arguments([str(self.src),str(dest)]))
        (self.src/"data").rename(self.src/"raw")
        (self.src/"data").symlink_to("raw")
        with self.assertRaisesRegex(ValueError,"data link"):
            publish.publish(self.options("--data"))

    def test_address(self):
        key = "a_B-cD12345"
        for address in (key, "https://www.youtube.com/watch?v="+key+"&t=30",
                        "https://youtu.be/"+key+"?si=123", "https://youtube.com/embed/"+key):
            self.assertEqual(publish.video_id(address),key)
        for address in ("https://bad.example/watch?v="+key,"https://youtube.com/watch?v=1",
                        "https://youtube.com.bad.example/embed/"+key,"bad", "javascript:bad"):
            with self.assertRaises(ValueError):
                publish.video_id(address)

    def test_unknown_save_stays_unknown(self):
        values={"Game":{"Save":"unknown"},"flags":{"--save-dir":"save"}}
        privacy=publish.Privacy()
        privacy.collect(values)
        privacy.prepare()
        cleaned=privacy.clean(values)
        self.assertEqual(cleaned["Game"]["Save"],"unknown")
        self.assertEqual(cleaned["flags"]["--save-dir"],"the same save")
        privacy.check("info.json",json.dumps(cleaned))

    def test_jpeg_comments_and_exif_are_removed(self):
        private=b"visitor@example.org"
        record=(len(private)+2).to_bytes(2,"big")+private
        jpeg=b"\xff\xd8\xff\xfe"+record+b"\xff\xe1"+record+b"\xff\xd9"
        self.assertEqual(publish.public_jpeg(publish.JPEG+base64.b64encode(jpeg).decode()),STILL)


if __name__ == "__main__":
    unittest.main()
