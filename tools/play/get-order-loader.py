#!/usr/bin/env python3
"""Gets the signed loader for the processor's x86 memory order and puts it in data/x86-order.

  get-order-loader.py          asks, then fetches the four small files it needs out of its maker's release (about 4 MB of 1.6 GB)
  get-order-loader.py FILE     takes them from MetalSharp-Wine-17.0-arm64.zip or MetalSharp-Wine.app on this Mac
  -y                           does not ask

Optional: without it the game runs as before, only slower. The loader is a program by other people (MetalSharp Wine, AGPL-3.0,
https://github.com/metalsharp/MetalSharp-Wine), signed by them and used unchanged. Nothing else of Wine is used. To remove it, delete data/x86-order.
"""
import hashlib, io, os, shutil, subprocess, sys, tempfile, zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
URL = os.environ.get("ORDER_LOADER_URL", "https://github.com/metalsharp/MetalSharp-Wine/releases/download/v17.0/MetalSharp-Wine-17.0-arm64.zip")
APP, TEAM = "MetalSharp-Wine.app", "TQK8H7V7RP"
FILES = {"Contents/MacOS/wine": "d1bad2f865cec8f018ab08bb5b3b9c42fea51002bd88c403e2fd99c2d03646f6",      # also in include/xn_order_loader.h
         "Contents/Info.plist": "90475e31ec0b01346ada722f98791ab85eab6cd60361060dcca9ee68252a73e9",
         "Contents/embedded.provisionprofile": "033cb4f242f1326191ab10522f0e1de3c545b42122b196cc77908d96a5f52dd5",
         "Contents/_CodeSignature/CodeResources": "b087f05e9daba402d1317a6e55eb87035f02818a80bdbd93925d0d7b8c4f2190"}


def curl(*a):
    r = subprocess.run(["curl", "-sSfL", "--max-time", "120", *a], capture_output=True)
    if r.returncode: sys.exit(f"The download failed: {r.stderr.decode(errors='replace').strip()}")
    return r.stdout


class Remote(io.RawIOBase):
    """A file on a server, read in pieces: zipfile reads the list at its end and then only the files it is asked for."""
    def __init__(self, url):
        self.url, self.at, self.start, self.block, self.got = url, 0, 0, b"", 0
        sizes = [l.split(b":")[1] for l in curl("-I", url).splitlines() if l.lower().startswith(b"content-length:")]
        self.size = int(sizes[-1]) if sizes else 0
        if not self.size: sys.exit("The server does not say how large the file is.")
    def seekable(self): return True
    def readable(self): return True
    def tell(self): return self.at
    def seek(self, n, how=0):
        self.at = n + (0, self.at, self.size)[how]
        return self.at
    def read(self, n=-1):
        end = self.size if n is None or n < 0 else min(self.size, self.at + n)
        if end <= self.at: return b""
        if not (self.start <= self.at and end <= self.start + len(self.block)):
            last = min(self.size, max(end, self.at + 262144))
            self.block, self.start = curl("-r", f"{self.at}-{last - 1}", self.url), self.at
            if len(self.block) != last - self.at: sys.exit("The server sends the whole file only. Download it and give its name to this script.")
            self.got += len(self.block)
        out = self.block[self.at - self.start:end - self.start]
        self.at = end
        return out


def main():
    args = [a for a in sys.argv[1:] if a != "-y"]
    if len(args) > 1 or any(a.startswith("-") for a in args): sys.exit(__doc__)
    dest = ROOT / "data/x86-order"
    if (dest / APP).exists(): sys.exit(f"{dest / APP} is there already. Delete it first to replace it.")
    if args and Path(args[0]).is_dir(): read = lambda f: (Path(args[0]) / f).read_bytes()
    else:
        if args: z = zipfile.ZipFile(args[0])
        else:
            if "-y" not in sys.argv:
                print(f"This gets four small files (a download of about 4 MB) of MetalSharp Wine 17.0, a program by other people, from\n  {URL}")
                if input("Go on? [y/N] ").strip().lower() not in ("y", "yes"): sys.exit("Nothing was fetched.")
            far = Remote(URL); z = zipfile.ZipFile(far)
        read = lambda f: z.read(f"{APP}/{f}")
    dest.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest) as t:
        new = Path(t) / APP
        for f, sha in FILES.items():
            (new / f).parent.mkdir(parents=True, exist_ok=True)
            try: (new / f).write_bytes(read(f))
            except (KeyError, FileNotFoundError): sys.exit(f"{f} is not in it: this is not MetalSharp Wine 17.0 for arm64.")
            if hashlib.sha256((new / f).read_bytes()).hexdigest() != sha: sys.exit(f"{f} in it is not the one of version 17.0: its SHA-256 differs.")
        (new / "Contents/MacOS/wine").chmod(0o755)
        # without the resources: the list in the signature also names Wine's libraries, which stay out
        if subprocess.run(["codesign", "--verify", "--strict", "--ignore-resources", str(new)]).returncode: sys.exit("Its signature is not valid.")
        if f"TeamIdentifier={TEAM}" not in subprocess.run(["codesign", "-dvv", str(new)], capture_output=True, text=True).stderr: sys.exit("It is signed by somebody else.")
        shutil.move(str(new), str(dest / APP))
    if not args: print(f"{far.got / 1e6:.1f} MB fetched")
    print(f"In place: {dest / APP}")
    program = ROOT / "build/xnative_run"
    if program.exists() and (ROOT / "build/behind/ntdll.so").exists(): sys.exit(subprocess.run([str(program), "--order-check"]).returncode)
    print("After make run, check it with: build/xnative_run --order-check")


main()
