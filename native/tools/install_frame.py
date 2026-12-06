#!/usr/bin/env python3
"""Installs build/frame on a Steam Frame in developer mode, as a VR app in its Steam library.

  tools/install_frame.py [--host frame]      (after tools/build_frame.sh)

1. Pairs once: registers an SSH key (~/.config/splatquest/frame_devkit) with the Frame's
   devkit service, like the SteamOS Devkit Client does. Open Settings > Developer > Pair new
   host on the Frame first.
2. Copies the app to ~/devkit-game/SplatQuest (upload then rename, so a running copy is fine).
3. Adds a "SplatQuest" non-Steam shortcut marked as VR, through the Steam client's CEF
   debugger (which SteamOS enables in developer mode), unless it already exists.
The binary runs directly on SteamOS (no runtime container needed).
"""
import argparse
import base64
import json
import os
import socket
import struct
import subprocess
import sys
import time
import urllib.parse
import urllib.request
from pathlib import Path

KEY = Path.home() / ".config/splatquest/frame_devkit"
ROOT = Path(__file__).resolve().parent.parent
DEST = "devkit-game/SplatQuest"


def ssh(host, cmd, check=True):
    return subprocess.run(["ssh", "-i", str(KEY), "-o", "BatchMode=yes", "-o", "IdentitiesOnly=yes",
                           "-o", "StrictHostKeyChecking=accept-new", f"steamos@{host}", cmd],
                          capture_output=True, text=True, check=check, stdin=subprocess.DEVNULL)


def pair(host):
    if not KEY.exists():
        KEY.parent.mkdir(parents=True, exist_ok=True)
        # The devkit service only accepts RSA keys with this comment.
        subprocess.run(["ssh-keygen", "-q", "-t", "rsa", "-b", "4096", "-N", "", "-C", "steamos-devkit",
                        "-f", str(KEY)], check=True)
    if ssh(host, "true", check=False).returncode == 0:
        return
    print("Pairing: confirm on the Frame (Settings > Developer > Pair new host must be open)...")
    req = urllib.request.Request(f"http://{host}:32000/register", data=KEY.with_suffix(".pub").read_bytes(), method="POST")
    try:
        print(urllib.request.urlopen(req, timeout=120).read().decode().strip())
    except Exception as e:
        sys.exit(f"Pairing failed ({e}). Open Pair new host on the Frame and try again.")


def copy(host):
    build = ROOT / "build/frame"
    if not (build / "splatquest").exists():
        sys.exit("No build/frame/splatquest; run tools/build_frame.sh first.")
    ssh(host, f"mkdir -p {DEST}/lib {DEST}/splats")
    files = ["splatquest", "README.md", "lib/libopenxr_loader.so.1"]
    for f in files:
        src = build / f
        subprocess.run(["scp", "-q", "-i", str(KEY), "-o", "IdentitiesOnly=yes", str(src.resolve()),
                        f"steamos@{host}:{DEST}/{f}.new"], check=True)
        ssh(host, f"mv {DEST}/{f}.new {DEST}/{f}")
    print(f"Copied to ~/{DEST}")


def ws_connect(url):
    u = urllib.parse.urlparse(url)
    s = socket.create_connection((u.hostname, u.port))
    key = base64.b64encode(os.urandom(16)).decode()
    s.sendall((f"GET {u.path} HTTP/1.1\r\nHost: {u.hostname}:{u.port}\r\nUpgrade: websocket\r\n"
               f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
    head = b""
    while b"\r\n\r\n" not in head:
        head += s.recv(1)
    return s


def ws_send(s, obj):
    data = json.dumps(obj).encode()
    n = len(data)
    hdr = bytes([0x81]) + (bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack(">H", n))
    mask = os.urandom(4)
    s.sendall(hdr + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))


def ws_recv(s):
    def rn(n):
        b = b""
        while len(b) < n:
            b += s.recv(n - len(b))
        return b
    h = rn(2)
    n = h[1] & 0x7F
    if n == 126:
        n = struct.unpack(">H", rn(2))[0]
    elif n == 127:
        n = struct.unpack(">Q", rn(8))[0]
    return rn(n)


def evaluate(ws_url, js):
    s = ws_connect(ws_url)
    ws_send(s, {"id": 1, "method": "Runtime.evaluate", "params": {"expression": js, "awaitPromise": True, "returnByValue": True}})
    while True:
        msg = json.loads(ws_recv(s))
        if msg.get("id") == 1:
            s.close()
            return msg.get("result", {}).get("result", {}).get("value")


def add_shortcut(host):
    port = 9223
    tunnel = subprocess.Popen(["ssh", "-i", str(KEY), "-o", "BatchMode=yes", "-o", "IdentitiesOnly=yes", "-N",
                               "-L", f"{port}:127.0.0.1:8080", f"steamos@{host}"], stdin=subprocess.DEVNULL)
    try:
        for _ in range(20):
            try:
                targets = json.load(urllib.request.urlopen(f"http://localhost:{port}/json", timeout=2))
                break
            except OSError:
                time.sleep(0.5)
        else:
            sys.exit("Couldn't reach the Steam client's debugger on the Frame.")
        ctx = next(t["webSocketDebuggerUrl"] for t in targets if t["title"] == "SharedJSContext")
        exe = f'"/home/steamos/{DEST}/splatquest"'
        start = f'"/home/steamos/{DEST}/"'
        js = """(async () => {
          const have = (window.appStore?.allApps || []).find(a => a.app_type == 1073741824 && a.display_name == "SplatQuest");
          if (have) return "exists " + have.appid;
          const id = await SteamClient.Apps.AddShortcut("SplatQuest", %s, %s, "");
          SteamClient.Apps.SetShortcutName(id, "SplatQuest");
          SteamClient.Apps.SetShortcutStartDir(id, %s);
          SteamClient.Apps.SetShortcutIsVR(id, true);
          return "added " + id;
        })()""" % (json.dumps(exe), json.dumps(start), json.dumps(start))
        print("Steam shortcut:", evaluate(ctx, js))
    finally:
        tunnel.terminate()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="frame")
    a = ap.parse_args()
    pair(a.host)
    copy(a.host)
    add_shortcut(a.host)
    print("Done: launch SplatQuest from the Frame's library (Non-Steam).")


if __name__ == "__main__":
    main()
