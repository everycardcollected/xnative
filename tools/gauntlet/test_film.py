"""Test the route clock and graphics without using a real recording."""
import math
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import film


def report_data(durations):
    places = [dict(name=f"p{i}", title=f"Scene {i}", seconds=t, film=[i+.014]) for i,t in enumerate(durations)]
    side = dict(short="Demo", details={"Machine":{"Chip":"Test chip"}, "What was drawn":{"Drawn size":"720p"}},
                frames={p["name"]:[[25,25,25]] for p in places}, typical={"fps":40}, worst=None)
    return dict(version=2, sides=[side], places=places)


class Film(unittest.TestCase):
    def test_half_second_matches_page(self):
        self.assertEqual(film.display_fps(31.25), "31.3")
        place = {"name":"road", "seconds":1.0}
        side = {"frames":{"road":[[250,250,200,300,10], [125]*8]}}
        self.assertEqual(film.half_seconds(side,place), {0:6,1:6})
        side["frames"]["road"] = [[510,490,10]]
        self.assertEqual(film.half_seconds(side,place), {1:2})
        side["frames"]["road"] = []
        self.assertEqual(film.half_seconds(side,place), {})

    def test_cuts_use_absolute_clock(self):
        durations = [12.083285875,12.054807875,12.065346916,8.0251,8.024,8.002]
        data = report_data(durations)
        parts = film.route(data)
        count = 0
        for part in parts:
            self.assertGreaterEqual(count / 60, part.start)
            self.assertLess((count-1) / 60, part.start)
            count += part.count
        self.assertEqual(count, math.ceil(sum(durations)*60))
        self.assertAlmostEqual(parts[-1].end, sum(durations), places=11)
        short, = film.route(data, "p2", .22)
        self.assertEqual((short.start,short.end,short.count),(0,.22,14))
        self.assertEqual(short.place["film"],[2.014])
        self.assertEqual(len(film.route(data, seconds=12.2)),2)
        for bad in (-1,0,math.inf,math.nan):
            with self.assertRaises(ValueError):
                film.route(data, seconds=bad)
        with self.assertRaises(ValueError):
            film.route(data,"missing")

    def test_chapters_and_copy(self):
        data = report_data([12]*7+[8]*5)
        parts = film.route(data)
        chapters = film.chapters(parts)
        self.assertEqual(chapters[0],"0:00 Scene 0")
        self.assertEqual(chapters[-2:],["1:24 Scene 7 / Scene 8","1:40 Scene 9 / Scene 10 / Scene 11"])
        times = [int(x.split(":")[0])*60+int(x.split(":")[1][:2]) for x in chapters]+[124]
        self.assertTrue(all(b-a>=10 for a,b in zip(times,times[1:])))
        copy = film.captions(data,parts)
        self.assertEqual(set(copy), {"title.txt","description.txt","tags.txt"})
        for text in ["720p","Test chip","40.0 native FPS","No valid run","[REPORT URL]","different run"]:
            self.assertIn(text,copy["description.txt"])

    def test_layout_and_encode(self):
        part, = film.route(report_data([.054123]))
        inputs = [(1,Path("movie.mov"),76)]
        cmd = film.decoder_args(inputs,part)
        graph = cmd[cmd.index("-filter_complex")+1]
        self.assertIn("crop=iw:ih-76:0:76",graph)
        self.assertIn("scale=2880:1620",graph)
        self.assertIn("pad=3840:1620:480:0",graph)
        self.assertLess(cmd.index("-ss"),cmd.index("-i"))
        part.place["film"].append(0.)
        cmd = film.decoder_args(inputs*2,part)
        graph = cmd[cmd.index("-filter_complex")+1]
        self.assertEqual(graph.count("scale=1920:1080"),2)
        self.assertIn("hstack",graph)
        args = film.encoder_args("libx264",part.end,Path("film.mp4"))
        self.assertIn("3840x2160",args)
        self.assertIn("120M",args)
        self.assertIn("-an",args)
        self.assertIn("-map_metadata",args)
        self.assertIn("247380",args[args.index("-bsf:v")+1])
        self.assertEqual(args.count("bt709"),3)
        self.assertIn("hvc1",film.encoder_args("hevc_videotoolbox",part.end,Path("film.mp4")))

    def test_newest_available_picture(self):
        # Ten tiny uncompressed frames. Drop number 3 and keep its gap.
        with tempfile.TemporaryDirectory() as temp:
            movie = Path(temp)/"source.nut"
            raw = b"".join(bytes([16+10*i])*256+bytes([128])*128 for i in range(10))
            subprocess.run([*film.FFMPEG, "-f","rawvideo","-pix_fmt","yuv420p","-s","16x16","-r","120",
                "-threads","1","-i","pipe:0","-vf","select='not(eq(n,3))'","-fps_mode","passthrough",
                "-threads","1","-c:v","rawvideo",str(movie)],input=raw,check=True)
            part, = film.route(report_data([.06]))
            cmd = film.decoder_args([(1,movie,0)],part)
            index = cmd.index("-filter_complex")+1
            cmd[index] = cmd[index].split(",crop=")[0]+"[out]"
            frames = subprocess.check_output(cmd)
            self.assertEqual(list(frames[::384]),[26,36,66,86])

    def test_reject_bad_output(self):
        with mock.patch.object(subprocess,"check_output",return_value=b'{"streams":[{"codec_type":"audio"}]}'):
            with self.assertRaises(ValueError):
                film.verify("film.mp4",1)


if __name__ == "__main__":
    unittest.main()
