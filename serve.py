#!/usr/bin/env python3
"""Serve SplatQuest plus a folder of splat files.

  serve.py [--dir ~/Splats] [--port 8080]

The app is at /, files in --dir are listed at /splats/index.json and served
under /splats/. Quest Browser only allows WebXR on https or localhost, so
from the headset use `adb reverse tcp:8080 tcp:8080` and open
http://localhost:8080.
"""
import argparse
import http.server
import json
import os
import urllib.parse
from pathlib import Path

APP_DIR = Path(__file__).resolve().parent
SPLAT_EXT = {".ply", ".spz", ".splat", ".ksplat", ".sog", ".zip"}


def ply_count(path: Path):
    try:
        with open(path, "rb") as f:
            head = f.read(65536).split(b"end_header", 1)[0].decode("ascii", "replace")
        for line in head.splitlines():
            if line.startswith("element vertex "):
                return int(line.split()[2])
    except (OSError, ValueError):
        pass
    return None


def make_handler(splat_dir: Path):
    class Handler(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *a, **kw):
            super().__init__(*a, directory=str(APP_DIR), **kw)

        def translate_path(self, path):
            p = urllib.parse.unquote(urllib.parse.urlsplit(path).path)
            if p.startswith("/splats/"):
                name = Path(p[len("/splats/"):]).name
                return str(splat_dir / name)
            return super().translate_path(path)

        def do_GET(self):
            if urllib.parse.urlsplit(self.path).path == "/splats/index.json":
                files = sorted(
                    ({"name": f.name, "size": f.stat().st_size, "splats": ply_count(f)}
                     for f in splat_dir.iterdir()
                     if f.is_file() and f.suffix.lower() in SPLAT_EXT),
                    key=lambda f: f["name"].lower())
                body = json.dumps(files).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(body)
                return
            super().do_GET()

        def end_headers(self):
            self.send_header("Cache-Control", "no-cache")
            super().end_headers()

    Handler.extensions_map = {**Handler.extensions_map, ".js": "text/javascript"}
    return Handler


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", default=os.path.expanduser("~/Splats"))
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--bind", default="0.0.0.0")
    a = ap.parse_args()
    splat_dir = Path(a.dir).expanduser().resolve()
    splat_dir.mkdir(parents=True, exist_ok=True)
    srv = http.server.ThreadingHTTPServer((a.bind, a.port), make_handler(splat_dir))
    print(f"SplatQuest on http://localhost:{a.port}  (splats from {splat_dir})", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
