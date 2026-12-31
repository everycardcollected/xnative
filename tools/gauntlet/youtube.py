#!/usr/bin/env python3
"""Put a gauntlet film on the owner's YouTube channel. Runs only when called; a film is unlisted unless --public is given.

  youtube.py login                 sign in once, in the browser; choose the channel there
  youtube.py whoami                the channel the sign-in belongs to
  youtube.py upload FILM_FOLDER    film.mp4 or film.mov with title.txt, description.txt, tags.txt, thumbnail.jpg

The keys (client.json from Google, and what this program adds) stay in .youtube of the main checkout, which git ignores.
Nothing here deletes or changes a video."""
import argparse, base64, hashlib, http.server, json, os, re, secrets, subprocess, sys, tempfile, time, webbrowser
import urllib.error, urllib.parse, urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
AUTH = "https://accounts.google.com/o/oauth2/v2/auth"
TOKEN = "https://oauth2.googleapis.com/token"
API = "https://www.googleapis.com/youtube/v3/"
UPLOAD = "https://www.googleapis.com/upload/youtube/v3/"
SCOPES = ("https://www.googleapis.com/auth/youtube.upload", "https://www.googleapis.com/auth/youtube.readonly")
PIECE = 32 << 20   # YouTube wants multiples of 256 KB


class Problem(Exception):
    """A message that is safe to show: never put a key, a code or an address with one into it."""


class Stay(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *a): return None   # the keys go to the address we chose and to no other


web = urllib.request.build_opener(Stay)


def send(url, data=None, headers=None, method=None, wait=120):
    """(status, headers, body). Only a lost connection raises, as OSError."""
    try:
        with web.open(urllib.request.Request(url, data, headers or {}, method=method), timeout=wait) as r: return r.status, r.headers, r.read()
    except urllib.error.HTTPError as e:
        with e: return e.code, e.headers, e.read()


def reason(body):
    """Google's short reason, without anything else from the answer."""
    try: e = json.loads(body)["error"]
    except (ValueError, KeyError, TypeError): return "no reason given"
    if isinstance(e, str): return e if re.fullmatch(r"[a-z_]{1,60}", e) else "unknown"
    words = [x.get("reason", "") for x in e.get("errors", []) if isinstance(x, dict)] or [str(e.get("status", ""))]
    return ", ".join(w for w in words if re.fullmatch(r"\w{1,60}", w)) or "unknown"


class Keys:
    def __init__(self, folder=None):
        folder = folder or os.environ.get("XNATIVE_YOUTUBE_KEYS")
        if not folder:
            r = subprocess.run(["git", "-C", HERE, "rev-parse", "--path-format=absolute", "--git-common-dir"], capture_output=True, text=True)
            if r.returncode: raise Problem("Say where the keys are with --keys.")
            folder = Path(r.stdout.strip()).parent / ".youtube"
        self.dir = Path(folder).absolute()
        if self.dir.is_symlink() or not self.dir.is_dir(): raise Problem(f"There is no folder {self.dir}.")
        r = subprocess.run(["git", "-C", self.dir.parent, "check-ignore", "-q", self.dir / "token.json"], capture_output=True)
        if r.returncode == 1: raise Problem(f"Git does not ignore {self.dir}, so the keys could end up in a commit. Add it to .git/info/exclude first.")
        self.dir.chmod(0o700)
        for f in self.dir.glob("*.json"): f.chmod(0o600)

    def read(self, name):
        try: return json.loads((self.dir / name).read_text())
        except FileNotFoundError: return None
        except ValueError: raise Problem(f"{name} in {self.dir} is not readable JSON.") from None

    def write(self, name, value):
        fd, tmp = tempfile.mkstemp(dir=self.dir, prefix=".new-")   # made with mode 600
        with os.fdopen(fd, "w") as f:
            json.dump(value, f, indent=1); f.flush(); os.fsync(f.fileno())
        os.replace(tmp, self.dir / name)

    def client(self):
        c = self.read("client.json")
        if not c: raise Problem(f"Google's client file is missing. Save it as {self.dir / 'client.json'}.")
        c = c.get("installed")
        if not c or not c.get("client_id"): raise Problem('client.json is not for a desktop app. In the Google console choose the application type "Desktop app".')
        return c


def ask_token(fields):
    status, _, body = send(TOKEN, urllib.parse.urlencode(fields).encode())
    if status != 200: raise Problem(f"Google refused the sign-in ({status}, {reason(body)}).")
    return json.loads(body)


def login(keys, show=webbrowser.open, wait=600):
    client = keys.client()
    state, proof = secrets.token_urlsafe(32), secrets.token_urlsafe(64)
    got = {}

    class Answer(http.server.BaseHTTPRequestHandler):
        timeout = 10

        def log_message(self, *a): pass   # the address holds the code

        def do_GET(self):
            q = {k: v[0] for k, v in urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query).items()}
            mine = secrets.compare_digest(q.get("state", "").encode(), state.encode())
            if mine: got.update(q)
            self.send_response(200 if mine else 404); self.send_header("Content-Type", "text/html; charset=utf-8"); self.end_headers()
            self.wfile.write(b"<p style='font:20px system-ui;margin:80px'>" + (b"You can close this page and go back to the terminal." if mine else b"Not found.") + b"</p>")

    server = http.server.HTTPServer(("127.0.0.1", 0), Answer); server.timeout = 1
    back = f"http://127.0.0.1:{server.server_port}"
    query = dict(client_id=client["client_id"], redirect_uri=back, response_type="code", scope=" ".join(SCOPES), state=state, access_type="offline", prompt="consent",
                 code_challenge=base64.urlsafe_b64encode(hashlib.sha256(proof.encode()).digest()).rstrip(b"=").decode(), code_challenge_method="S256")
    print("Your browser opens Google's sign-in. Take the channel's own Google account, choose the channel, and leave both boxes ticked.", flush=True)
    try:
        if not show(AUTH + "?" + urllib.parse.urlencode(query)): raise Problem("No browser could be opened.")
        end = time.monotonic() + wait
        while not got and time.monotonic() < end: server.handle_request()
    finally: server.server_close()
    if "code" not in got: raise Problem("The sign-in was not finished." if not got else "Google did not allow the sign-in, or it was cancelled.")
    t = ask_token(dict(client_id=client["client_id"], client_secret=client.get("client_secret", ""), code=got["code"], code_verifier=proof, grant_type="authorization_code", redirect_uri=back))
    missing = [s.rsplit("/", 1)[1] for s in SCOPES if s not in t.get("scope", "").split()]
    if missing: raise Problem("A box was left unticked: " + ", ".join(missing) + ". Sign in again and leave both ticked.")
    if not t.get("refresh_token"): raise Problem("Google sent no lasting sign-in. Try again.")
    keys.write("token.json", {"refresh_token": t["refresh_token"]})
    return channel(Session(keys))


class Session:
    def __init__(self, keys): self.keys, self.key, self.until = keys, None, 0

    def headers(self, **more):
        if time.monotonic() > self.until:
            saved = self.keys.read("token.json")
            if not saved: raise Problem("Not signed in yet. Run: youtube.py login")
            c = self.keys.client()
            t = ask_token(dict(client_id=c["client_id"], client_secret=c.get("client_secret", ""), refresh_token=saved["refresh_token"], grant_type="refresh_token"))
            self.key, self.until = t["access_token"], time.monotonic() + t.get("expires_in", 3600) - 300
        return {"Authorization": "Bearer " + self.key, **more}


def channel(session):
    status, _, body = send(API + "channels?part=snippet&mine=true", headers=session.headers())
    if status != 200: raise Problem(f"YouTube did not name the channel ({status}, {reason(body)}).")
    items = json.loads(body).get("items") or []
    if not items: raise Problem("This Google account has no YouTube channel. Sign in again and choose the channel.")
    s = items[0]["snippet"]
    return {"id": items[0]["id"], "name": s["title"], "handle": s.get("customUrl", "")}


def film_folder(folder, report=None):
    """report: the page's address for the description; "" takes the line about it out."""
    folder = Path(folder)
    films = [f for f in (folder / "film.mp4", folder / "film.mov") if f.is_file()]
    if len(films) != 1: raise Problem(f"Expected one film.mp4 or film.mov in {folder}.")
    text = {k: (folder / f"{k}.txt").read_text().strip() if (folder / f"{k}.txt").is_file() else "" for k in ("title", "description", "tags")}
    if report is not None:
        text["description"] = "\n".join(line.replace("[REPORT URL]", report) for line in text["description"].splitlines() if report or "[REPORT URL]" not in line)
    if not 1 <= len(text["title"]) <= 100: raise Problem("The title needs 1 to 100 characters.")
    if len(text["description"].encode()) > 5000: raise Problem("The description is longer than YouTube's 5000 bytes.")
    if re.search("[<>]", text["title"] + text["description"]): raise Problem("YouTube allows no < or > in the title and the description.")
    if m := re.search(r"\{\{.*?\}\}|\[[A-Z][A-Z _]+\]|REPORT_ADDRESS|example\.(?:com|org)", text["title"] + "\n" + text["description"]): raise Problem(f"Fill in or take out the placeholder first: {m.group()}")
    import publish
    privacy = publish.Privacy(); privacy.prepare()
    for k, v in text.items(): privacy.check(k + ".txt", v)
    tags = [t.strip() for t in re.split(r"[,\n]", text["tags"]) if t.strip()]
    thumb = folder / "thumbnail.jpg"
    return films[0], text["title"], text["description"], tags, thumb if thumb.is_file() else None


def digest(film):
    h = hashlib.sha256()
    with film.open("rb") as f:
        while b := f.read(1 << 24): h.update(b)
    return h.hexdigest()


def link(video): return "https://youtu.be/" + video


def push(session, film, address, size, pause=time.sleep, say=print):
    """Send the rest of the film to its open upload. Always asks first how much has arrived."""
    failed = 0
    at = None
    while True:
        try:
            if at is None: status, head, body = send(address, b"", session.headers(**{"Content-Range": f"bytes */{size}"}), "PUT")
            else:
                with film.open("rb") as f: f.seek(at); data = f.read(PIECE)
                status, head, body = send(address, data, session.headers(**{"Content-Range": f"bytes {at}-{at + len(data) - 1}/{size}", "Content-Type": "video/*"}), "PUT", 900)
        except OSError: status = 0
        if status in (200, 201): return json.loads(body)
        if status == 308:
            m = re.fullmatch(r"(?:bytes=)?0-(\d+)", head.get("Range") or "")
            now = int(m[1]) + 1 if m else 0
            if at is None or now > at: failed = 0
            at = now
            say(f"{100 * at / size:.0f}% sent", flush=True)
            continue
        if status in (404, 410): return None   # the open upload has run out
        if status and status < 500 and status != 429: raise Problem(f"YouTube stopped the upload ({status}, {reason(body)}).")
        failed += 1; at = None
        if failed > 10: raise Problem("The connection keeps failing. Run the same command later; it goes on where it stopped.")
        pause(min(2 ** failed, 300))


def upload(keys, folder, privacy="unlisted", yes=False, ask=None, pause=time.sleep, report=None):
    film, title, description, tags, thumb = film_folder(folder, report)
    size, mark = film.stat().st_size, digest(film)
    done = keys.read("uploads.json") or {}
    old = done.get(mark, {})
    if old.get("video"):
        print("This film is on YouTube already, nothing is sent again:", link(old["video"])); return old["video"]
    session = Session(keys); who = channel(session)
    print(f"Channel  {who['name']} {who['handle']}\nFilm     {film} ({size / 1e9:.2f} GB)\nTitle    {title}\nSeen by  {({'public': 'EVERYONE (public)', 'unlisted': 'only people with the link (unlisted)', 'private': 'only you (private)'})[privacy]}", flush=True)
    settings = keys.read("settings.json") or {}
    if yes:
        if settings.get("channel") != who["id"]: raise Problem("--yes works only for the channel that was confirmed by hand the last time.")
    else:
        if ask is None:
            if not sys.stdin.isatty(): raise Problem("Nothing was sent: this needs a terminal to confirm the channel.")
            ask = input
        if ask("Type the channel's name to upload: ").strip() != who["name"]: raise Problem("That is not the channel's name. Nothing was sent.")
        keys.write("settings.json", {**settings, "channel": who["id"]})
    def note(**more): done[mark] = {**done.get(mark, {}), **more}; keys.write("uploads.json", done)
    if old.get("address") and (old.get("channel"), old.get("privacy")) != (who["id"], privacy):
        raise Problem("An upload of this film is still open for another channel or privacy. Finish it with the same settings first.")
    if not old.get("address"):
        body = json.dumps({"snippet": {"title": title, "description": description, "tags": tags, "categoryId": "20"},
                           "status": {"privacyStatus": privacy, "selfDeclaredMadeForKids": False, "embeddable": True},
                           "paidProductPlacementDetails": {"hasPaidProductPlacement": False}}).encode()
        try: status, head, answer = send(UPLOAD + "videos?uploadType=resumable&part=snippet,status,paidProductPlacementDetails", body,
                                         session.headers(**{"Content-Type": "application/json; charset=UTF-8", "X-Upload-Content-Length": str(size), "X-Upload-Content-Type": "video/*"}))
        except OSError: raise Problem("YouTube could not be reached. Nothing was sent.") from None
        address = head.get("Location", "")
        if status != 200: raise Problem(f"YouTube did not take the upload ({status}, {reason(answer)}). Nothing was sent.")
        if urllib.parse.urlsplit(address)[:2] != urllib.parse.urlsplit(UPLOAD)[:2]: raise Problem("YouTube named an unexpected address. Nothing was sent.")
        note(address=address, channel=who["id"], privacy=privacy, title=title)
    result = push(session, film, done[mark]["address"], size, pause)
    if not result:
        raise Problem("The open upload has run out, and it is not certain whether the film arrived. Look in YouTube Studio. If it is not there, take its entry out of uploads.json in the keys folder and start again.")
    video = result["id"]
    done[mark].pop("address", None); note(video=video)
    now = result.get("status", {}).get("privacyStatus")
    print("Uploaded:", link(video), flush=True)
    if now != privacy: print(f"ATTENTION: you asked for {privacy}, YouTube says {now or 'nothing about it'}. Check it in YouTube Studio now.", flush=True)
    if thumb:
        try: status, _, answer = send(UPLOAD + "thumbnails/set?uploadType=media&videoId=" + urllib.parse.quote(video), thumb.read_bytes(), session.headers(**{"Content-Type": "image/jpeg"}))
        except OSError: status, answer = 0, b""
        if status != 200: print(f"The film is up, but its preview picture was not taken ({status}, {reason(answer)}). Set thumbnail.jpg in YouTube Studio.")
    return video


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--keys", metavar="FOLDER", help="where client.json is (default .youtube in the main checkout)")
    c = p.add_subparsers(dest="command", required=True)
    c.add_parser("login"); c.add_parser("whoami")
    u = c.add_parser("upload"); u.add_argument("folder"); g = u.add_mutually_exclusive_group()
    g.add_argument("--public", action="store_const", const="public", dest="privacy"); g.add_argument("--private", action="store_const", const="private", dest="privacy")
    u.add_argument("--report", metavar="URL", help='the report\'s address for the description, or "" for none')
    u.add_argument("--yes", action="store_true", help="do not ask, if the channel is the one confirmed last time")
    a = p.parse_args(argv); keys = Keys(a.keys)
    if a.command == "upload": return upload(keys, a.folder, a.privacy or "unlisted", a.yes, report=a.report)
    who = login(keys) if a.command == "login" else channel(Session(keys))
    print(f"Signed in to the channel: {who['name']} {who['handle']}")


if __name__ == "__main__":
    try: main()
    except Problem as e: raise SystemExit(str(e))
    except KeyboardInterrupt: raise SystemExit("Stopped.")
    except OSError as e: raise SystemExit(f"Could not reach or read something ({type(e).__name__}).")
