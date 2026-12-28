#!/usr/bin/env python3
"""Serve SplatQuest plus a folder of splat files.

  serve.py [--dir ~/Splats] [--port 8089]

This is also the laptop server for the native clients: put scans in --dir and avatar models
(.glb / .vrm) in --dir/avatars and things to wear in --dir/accessories (or add them in a
browser at /upload.html); headsets on the network find it by UDP broadcast.

The app is at /, files in --dir are listed at /splats/index.json and served
under /splats/. Native clients (Quest APK, Steam Frame) also use it for shared
rooms (/relay, /rooms.txt) and avatar models (/avatars/<hash>); see relay.py.

Quest Browser only allows WebXR on https or localhost, so from the headset use `adb reverse tcp:8089 tcp:8089` and open
http://localhost:8089.
"""
import argparse
import http.server
import json
import os
import socket
import sys
import threading
import urllib.parse
from pathlib import Path

APP_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(APP_DIR))  # also when run with python3 -I
from relay import MAX_AVATAR, Relay, ws_accept  # noqa: E402

SPLAT_EXT = {".ply", ".spz", ".splat", ".ksplat", ".sog", ".zip"}
AVATAR_EXT = {".glb", ".vrm"}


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


def make_handler(splat_dir: Path, relay: Relay, libs: dict):
    """libs: {"avatars": folder, "accessories": folder}, the model libraries offered to every client."""
    class Handler(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *a, **kw):
            super().__init__(*a, directory=str(APP_DIR), **kw)

        def translate_path(self, path):
            p = urllib.parse.unquote(urllib.parse.urlsplit(path).path)
            if p.startswith("/splats/"):
                name = Path(p[len("/splats/"):]).name
                return str(splat_dir / name)
            return super().translate_path(path)

        def send_bytes(self, body: bytes, ctype: str):
            self.send_response(200)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def library(self, path: str):
            """/avatars/lib/<name> or /accessories/lib/<name> -> (folder, name), else None."""
            for kind, folder in libs.items():
                prefix = f"/{kind}/lib/"
                if path.startswith(prefix):
                    return folder, Path(urllib.parse.unquote(path[len(prefix):])).name
            return None

        def send_text(self, status: int, text: str):
            body = text.encode()
            self.send_response(status)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def put_model(self, folder: Path, name: str):
            """upload.html adds a model to a library (never overwrites)."""
            size = int(self.headers.get("Content-Length") or 0)
            if not 0 < size <= MAX_AVATAR:
                self.close_connection = True
                self.send_text(413, f"Models can be up to {MAX_AVATAR >> 20} MB")
                return
            data = self.rfile.read(size)  # before answering, so the browser sees the answer
            if len(data) < size:
                return
            if not name.isprintable() or name.startswith(".") or Path(name).suffix.lower() not in AVATAR_EXT or data[:4] != b"glTF":
                self.send_text(400, "Not a .glb or .vrm model")
                return
            try:
                with open(folder / name, "xb") as f:
                    f.write(data)
            except FileExistsError:
                self.send_text(409, "A file with that name is already there")
                return
            except OSError as e:
                self.send_text(500, f"Couldn't save it: {e.strerror}")
                return
            print(f"Received {folder.name}/{name} ({size} bytes)", flush=True)
            self.send_text(200, "ok")

        def do_PUT(self):
            path = urllib.parse.urlsplit(self.path).path
            if lib := self.library(path):
                self.put_model(*lib)
                return
            if path.startswith("/splats/"):
                self.put_scene(urllib.parse.unquote(path[len("/splats/"):]))
                return
            dest = relay.avatar_path(path[len("/avatars/"):]) if path.startswith("/avatars/") else None
            size = int(self.headers.get("Content-Length") or 0)
            if not dest or not 0 < size <= MAX_AVATAR:
                self.send_error(400)
                return
            data = self.rfile.read(size)
            tmp = dest.with_suffix(".part")
            tmp.write_bytes(data)
            tmp.replace(dest)
            self.send_bytes(b"ok", "text/plain")

        def put_scene(self, name: str):
            """A headset shares a scan it opened in a room: stream it into --dir (never overwrite)."""
            name = Path(name).name
            size = int(self.headers.get("Content-Length") or 0)
            dest = splat_dir / name
            if not name or name.startswith(".") or Path(name).suffix.lower() not in SPLAT_EXT or size <= 0:
                self.send_error(400)
                return
            if dest.exists():
                self.send_error(409, "A file with that name is already on the server")
                return
            tmp = splat_dir / f".{name}.part"
            left = size
            with open(tmp, "wb") as f:
                while left > 0:
                    chunk = self.rfile.read(min(left, 1 << 20))
                    if not chunk:
                        break
                    f.write(chunk)
                    left -= len(chunk)
            if left:
                tmp.unlink(missing_ok=True)
                self.send_error(400, "Upload incomplete")
                return
            tmp.replace(dest)
            print(f"Received scene {name} ({size} bytes)", flush=True)
            self.send_bytes(b"ok", "text/plain")

        def do_GET(self):
            path = urllib.parse.urlsplit(self.path).path
            if path == "/relay":
                # Long-lived room connection; framed protocol after the response line.
                self.send_response(200)
                self.end_headers()
                self.wfile.flush()
                drop_dead_peers(self.connection)
                relay.serve(self.rfile, self.wfile)
                self.close_connection = True
                return
            if path == "/relay-ws" and self.headers.get("Sec-WebSocket-Key"):
                self.send_response(101, "Switching Protocols")
                self.send_header("Upgrade", "websocket")
                self.send_header("Connection", "Upgrade")
                self.send_header("Sec-WebSocket-Accept", ws_accept(self.headers["Sec-WebSocket-Key"]))
                self.end_headers()
                self.wfile.flush()
                drop_dead_peers(self.connection)
                relay.serve_websocket(self.rfile, self.wfile)
                self.close_connection = True
                return
            if path == "/server.txt":
                # Every address we have, so a headset can find us again from another network.
                port = self.server.server_address[1]
                self.send_bytes("".join(f"http://{ip}:{port}\n" for ip in lan_addresses()).encode(), "text/plain; charset=utf-8")
                return
            if path == "/rooms.txt":
                self.send_bytes(relay.rooms_text().encode(), "text/plain; charset=utf-8")
                return
            if path in ("/avatars/index.txt", "/accessories/index.txt"):
                folder = libs[path.split("/")[1]]
                lines = [f"{f.name}\t{f.stat().st_size}" for f in sorted(folder.iterdir(), key=lambda f: f.name.lower())
                         if f.is_file() and f.suffix.lower() in AVATAR_EXT]
                self.send_bytes(("\n".join(lines) + "\n").encode(), "text/plain; charset=utf-8")
                return
            if lib := self.library(path):
                f = lib[0] / lib[1]
                if not f.is_file() or f.suffix.lower() not in AVATAR_EXT:
                    self.send_error(404)
                    return
                self.send_bytes(f.read_bytes(), "model/gltf-binary")
                return
            if path.startswith("/avatars/"):
                f = relay.avatar_path(path[len("/avatars/"):])
                if not f or not f.is_file():
                    self.send_error(404)
                    return
                self.send_bytes(f.read_bytes(), "model/gltf-binary")
                return
            if path == "/splats/index.json":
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


def drop_dead_peers(sock):
    """A headset that slept or left Wi-Fi never says goodbye: end its connection within ~15 s so
    it doesn't linger in the room (or hold up what's sent to the others)."""
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
    for opt, value in (("TCP_KEEPIDLE", 6), ("TCP_KEEPINTVL", 3), ("TCP_KEEPCNT", 3), ("TCP_USER_TIMEOUT", 15000)):
        if hasattr(socket, opt):  # not all of them exist outside Linux
            sock.setsockopt(socket.IPPROTO_TCP, getattr(socket, opt), value)


def lan_addresses():
    """Best-effort list of this machine's LAN (and Tailscale) IPv4 addresses."""
    ips = set()
    for target in ("192.0.2.1", "100.100.100.100"):  # default route, Tailscale
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
                s.connect((target, 9))  # no packet is sent; picks the address that would be used
                ips.add(s.getsockname()[0])
        except OSError:
            pass
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            ips.add(info[4][0])
    except OSError:
        pass
    return sorted(ip for ip in ips if not ip.startswith("127.")) or ["localhost"]


def answer_discovery(port: int):
    """Native clients broadcast "SPLATQUEST?" on UDP 8089 to find this server on the LAN."""
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind(("", 8089))
    except OSError as e:
        print(f"LAN discovery off: {e}", flush=True)
        return
    while True:
        data, addr = s.recvfrom(64)
        if data == b"SPLATQUEST?":
            s.sendto(f"SPLATQUEST {port}".encode(), addr)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", default=os.path.expanduser("~/Splats"))
    ap.add_argument("--port", type=int, default=8089)
    ap.add_argument("--bind", default="0.0.0.0")
    a = ap.parse_args()
    splat_dir = Path(a.dir).expanduser().resolve()
    splat_dir.mkdir(parents=True, exist_ok=True)
    relay = Relay(splat_dir / ".avatars")
    libs = {kind: splat_dir / kind for kind in ("avatars", "accessories")}
    for folder in libs.values():
        folder.mkdir(exist_ok=True)
    try:
        srv = http.server.ThreadingHTTPServer((a.bind, a.port), make_handler(splat_dir, relay, libs))
    except OSError as e:
        sys.exit(f"Can't use port {a.port}: {e.strerror}. Is the server already running? Otherwise pick another with --port.")
    srv.daemon_threads = True
    threading.Thread(target=answer_discovery, args=(a.port,), daemon=True).start()
    print(f"SplatQuest server on port {a.port}", flush=True)
    for ip in lan_addresses():
        print(f"  http://{ip}:{a.port}", flush=True)
    print(f"  scenes:  {splat_dir}  (.ply .spz .splat)\n  avatars: {libs['avatars']}  (.glb .vrm)\n"
          f"  accessories: {libs['accessories']}  (.glb .vrm)\n"
          f"  Add models from a browser: http://localhost:{a.port}/upload.html\n"
          "  Headsets on this network find it automatically (Together > Find server).", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
