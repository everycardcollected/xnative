"""The upload against a small fake of Google on this machine; nothing leaves it."""
import contextlib, http.server, io, json, subprocess, tempfile, threading, unittest, urllib.parse, urllib.request
from pathlib import Path
from unittest import mock
import youtube

SECRETS = ("the-secret", "the-code", "the-refresh", "the-access", "upload_id")


class Google(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass

    def answer(self, status, body=None, **head):
        data = json.dumps(body or {}).encode(); self.send_response(status)
        for k, v in head.items(): self.send_header(k, v)
        self.send_header("Content-Length", str(len(data))); self.end_headers(); self.wfile.write(data)

    def body(self): return self.rfile.read(int(self.headers.get("Content-Length") or 0))

    def do_GET(self): self.answer(200, {"items": [{"id": "UC1", "snippet": {"title": "Test Channel", "customUrl": "@test"}}]})

    def do_POST(self):
        s, data = self.server, self.body()
        if self.path == "/token": s.asked.append(dict(urllib.parse.parse_qsl(data.decode()))); return self.answer(200, {"access_token": "the-access", "refresh_token": "the-refresh", "expires_in": 3600, "scope": s.scope})
        if "thumbnails" in self.path: s.thumbs += 1; return self.answer(200)
        s.started.append(json.loads(data)); self.answer(200, Location=f"http://127.0.0.1:{s.server_port}/upload/open?upload_id=1")

    def do_PUT(self):
        s, data = self.server, self.body()
        if s.gone: return self.answer(404)
        if data:
            at = int(self.headers["Content-Range"].split()[1].split("-")[0]); assert at == len(s.film), (at, len(s.film))
            if s.cut: s.cut -= 1; s.film += data[:5]; return self.answer(503)
            s.film += data
        if len(s.film) == s.size: return self.answer(200, {"id": "VIDEO1", "status": {"privacyStatus": s.privacy}})
        self.answer(308, **({"Range": f"bytes=0-{len(s.film) - 1}"} if s.film else {}))


class YouTube(unittest.TestCase):
    def setUp(self):
        t = tempfile.TemporaryDirectory(); self.addCleanup(t.cleanup); root = Path(t.name)
        subprocess.run(["git", "init", "-q", root], check=True); (root / ".gitignore").write_text("/keys/\n")
        self.dir = root / "keys"; self.dir.mkdir()
        (self.dir / "client.json").write_text(json.dumps({"installed": {"client_id": "me", "client_secret": "the-secret"}}))
        self.film = root / "film"; self.film.mkdir(); data = bytes(range(100))
        for name, text in (("title", "A film"), ("description", "What it is."), ("tags", "one, two")): (self.film / f"{name}.txt").write_text(text)
        (self.film / "film.mp4").write_bytes(data); (self.film / "thumbnail.jpg").write_bytes(b"x")
        g = self.g = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Google); threading.Thread(target=g.serve_forever, daemon=True).start()
        self.addCleanup(g.server_close); self.addCleanup(g.shutdown)
        g.asked, g.started, g.film, g.size, g.cut, g.gone, g.thumbs, g.privacy, g.scope = [], [], b"", 100, 0, False, 0, "unlisted", " ".join(youtube.SCOPES)
        at = f"http://127.0.0.1:{g.server_port}/"
        for name, value in dict(TOKEN=at + "token", API=at, UPLOAD=at + "upload/", PIECE=40).items():
            p = mock.patch.object(youtube, name, value); p.start(); self.addCleanup(p.stop)
        self.keys = youtube.Keys(self.dir)

    def run_it(self, call, *a, **k):
        out = io.StringIO()
        try:
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out): return call(*a, **k), out.getvalue()
        except youtube.Problem as e: return e, out.getvalue() + str(e)
        finally:
            for s in SECRETS: self.assertNotIn(s, out.getvalue())

    def signed_in(self): self.keys.write("token.json", {"refresh_token": "the-refresh"})

    def upload(self, *a, name="Test Channel", **k): return self.run_it(youtube.upload, self.keys, self.film, *a, ask=lambda _: name, pause=lambda _: None, **k)

    def browser(self, state=None):
        def show(url):
            q = dict(urllib.parse.parse_qsl(urllib.parse.urlsplit(url).query)); self.query = q
            def visit():
                for s in ([state] if state else []) + [q["state"]]:
                    try: urllib.request.urlopen(q["redirect_uri"] + "/?" + urllib.parse.urlencode({"code": "the-code" if s == q["state"] else "wrong", "state": s})).read()
                    except urllib.error.HTTPError: pass
            threading.Thread(target=visit, daemon=True).start(); return True
        return show

    def test_login(self):
        who, _ = self.run_it(youtube.login, self.keys, self.browser("someone else"))
        self.assertEqual(who["name"], "Test Channel"); self.assertEqual(self.g.asked[0]["code"], "the-code")
        self.assertEqual(self.query["code_challenge_method"], "S256"); self.assertEqual(self.query["scope"].split(), list(youtube.SCOPES))
        self.assertEqual((self.dir / "token.json").stat().st_mode & 0o777, 0o600); self.assertEqual(self.dir.stat().st_mode & 0o777, 0o700)

    def test_login_with_a_box_unticked(self):
        self.g.scope = youtube.SCOPES[0]
        self.assertIn("youtube.readonly", self.run_it(youtube.login, self.keys, self.browser())[1]); self.assertFalse((self.dir / "token.json").exists())

    def test_upload_goes_on_after_cuts_and_never_twice(self):
        self.signed_in(); self.g.cut = 2
        self.assertEqual(self.upload()[0], "VIDEO1"); self.assertEqual(self.g.film, bytes(range(100))); self.assertEqual(self.g.thumbs, 1)
        self.assertEqual(self.g.started[0]["status"], {"privacyStatus": "unlisted", "selfDeclaredMadeForKids": False, "embeddable": True})
        again, text = self.upload(); self.assertEqual(again, "VIDEO1"); self.assertIn("already", text); self.assertEqual(len(self.g.started), 1)

    def test_a_later_run_goes_on_with_the_open_upload(self):
        self.signed_in(); self.g.cut = 99
        with mock.patch.object(youtube, "PIECE", 0): self.assertIn("keeps failing", self.upload_fails())
        self.g.cut = 0; self.assertEqual(self.upload()[0], "VIDEO1"); self.assertEqual(len(self.g.started), 1)

    def upload_fails(self):
        real = youtube.send
        def lost(url, data=None, headers=None, method=None, wait=0):
            if method == "PUT": raise ConnectionResetError
            return real(url, data, headers, method)
        with mock.patch.object(youtube, "send", lost): return self.upload()[1]

    def test_unknown_outcome_is_not_sent_again(self):
        self.signed_in(); self.g.gone = True
        for _ in range(2): self.assertIn("YouTube Studio", self.upload()[1])
        self.assertEqual(len(self.g.started), 1)

    def test_other_privacy_is_said_loudly(self):
        self.signed_in(); self.g.privacy = "public"; self.assertIn("ATTENTION", self.upload()[1])

    def test_nothing_is_sent_without_a_yes(self):
        self.signed_in()
        self.assertIn("Nothing was sent", self.upload(name="Other")[1])
        with mock.patch("sys.stdin", io.StringIO()): self.assertIn("needs a terminal", self.run_it(youtube.upload, self.keys, self.film)[1])
        self.assertIn("confirmed by hand", self.upload(yes=True)[1]); self.assertEqual(self.g.started, [])

    def test_bad_text_is_refused(self):
        self.signed_in()
        for text in ("see {{REPORT}}", "a < b", "x" * 5001):
            (self.film / "description.txt").write_text(text); self.assertIsInstance(self.upload()[0], youtube.Problem)
        self.assertEqual(self.g.started, [])

    def test_report_address_goes_into_the_description(self):
        self.signed_in(); (self.film / "description.txt").write_text("What it is.\nFull report · [REPORT URL]\nEnd")
        self.assertIsInstance(self.upload()[0], youtube.Problem)
        self.assertEqual(youtube.film_folder(self.film, "https://a.b/v1/")[2], "What it is.\nFull report · https://a.b/v1/\nEnd")
        self.assertEqual(youtube.film_folder(self.film, "")[2], "What it is.\nEnd")

    def test_privacy_check_knows_google_keys(self):
        import publish
        p = publish.Privacy(); p.prepare()
        for bad in ("ya29.abc", '"1//0' + "a" * 30, "GOCSPX-x", '"refresh_token"', "data/client_secret_1.json", ".youtube/token.json"):
            with self.assertRaises(ValueError): p.check("x", bad)
        p.check("x", "9j/4AAQ1//0" + "a" * 60)   # inside a picture

    def test_keys_must_be_ignored_by_git(self):
        (self.dir.parent / ".gitignore").write_text("")
        with self.assertRaises(youtube.Problem): youtube.Keys(self.dir)


if __name__ == "__main__": unittest.main()
