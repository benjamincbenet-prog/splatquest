#!/usr/bin/env python3
"""Test peer for native SplatQuest rooms: joins a room on serve.py and walks in a circle.

  room_bot.py --server http://localhost:8080 --room test [--name Bot] [--avatar model.glb]
              [--radius 1.2] [--seconds 0 (forever)]

Poses are 104 bytes: u32 version (1), head/left/right as 7 floats each (x y z, quaternion
x y z w) in scene coordinates, f32 scale, f32 eye height (m), f32 floor height (scene y),
u32 flags (1 = left valid, 2 = right valid).
"""
import argparse
import http.client
import math
import socket
import struct
import sys
import threading
import time
import urllib.parse

HELLO, POSE, PROFILE, SCENE, VOICE = 1, 2, 3, 4, 5
NAMES = {10: "WELCOME", 11: "JOIN", 12: "LEAVE", 13: "PROFILE", 14: "POSE", 15: "SCENE", 16: "VOICE", 17: "BALL"}


def mu_encode(s):
    sign = 0x80 if s < 0 else 0
    s = min(-s if sign else s, 32635) + 0x84
    exp = 7
    mask = 0x4000
    while not (s & mask) and exp > 0:
        exp -= 1
        mask >>= 1
    return ~(sign | (exp << 4) | ((s >> (exp + 3)) & 0x0F)) & 0xFF


def fnv64(data: bytes) -> str:
    h = 0xcbf29ce484222325
    for b in data:
        h = ((h ^ b) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return f"{h:016x}"


def frame(kind, payload):
    return struct.pack("<IB", len(payload) + 1, kind) + payload


def yaw_quat(a):
    return (0.0, math.sin(a / 2), 0.0, math.cos(a / 2))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", default="http://localhost:8080")
    ap.add_argument("--room", default="test")
    ap.add_argument("--name", default="Bot")
    ap.add_argument("--color", default="#ff8a65")
    ap.add_argument("--avatar")
    ap.add_argument("--radius", type=float, default=1.2)
    ap.add_argument("--scene", help="announce this scene file name (as on the server)")
    ap.add_argument("--floor", type=float, default=0.0, help="floor height in scene coordinates")
    ap.add_argument("--voice", action="store_true", help="talk: send a 440 Hz tone (mu-law, 16 kHz)")
    ap.add_argument("--seconds", type=float, default=0)
    a = ap.parse_args()
    u = urllib.parse.urlsplit(a.server)
    host, port = u.hostname, u.port or 80

    profile = f"name={a.name}\ncolor={a.color}\nheight=1.70\n"
    if a.avatar:
        data = open(a.avatar, "rb").read()
        h = fnv64(data)
        c = http.client.HTTPConnection(host, port)
        c.request("PUT", f"/avatars/{h}", body=data)
        print("avatar upload", h, c.getresponse().status, flush=True)
        profile += f"avatar={h}\navatarName={a.avatar.split('/')[-1]}\n"

    s = socket.create_connection((host, port))
    s.sendall(f"GET /relay HTTP/1.0\r\nHost: {host}\r\n\r\n".encode())
    head = b""
    while b"\r\n\r\n" not in head:
        head += s.recv(1)
    print(head.split(b"\r\n")[0].decode(), flush=True)
    s.sendall(frame(HELLO, f"{a.room}\n{profile}".encode()))

    def reader():
        f = s.makefile("rb")
        poses = 0
        voice = 0
        while True:
            h = f.read(5)
            if len(h) < 5:
                print("disconnected", flush=True)
                return
            n, kind = struct.unpack("<IB", h)
            body = f.read(n - 1)
            if kind == 17:
                balls = getattr(reader, "balls", 0) + 1
                reader.balls = balls
                if balls % 20 == 1:
                    x, y, z = struct.unpack_from("<3f", body, 8)
                    flags = struct.unpack_from("<I", body, 4 + 4 + 52)[0]
                    print(f"ball #{balls} from {struct.unpack_from('<I', body)[0]}: {x:.2f} {y:.2f} {z:.2f} flags {flags}", flush=True)
                continue
            if kind == 16:
                voice += 1
                if voice % 50 == 1:
                    print(f"voice frame #{voice} from {struct.unpack_from('<I', body)[0]}", flush=True)
                continue
            if kind == 14:
                poses += 1
                if poses % 100 == 1:
                    pid = struct.unpack_from("<I", body)[0]
                    hx, hy, hz = struct.unpack_from("<3f", body, 8)
                    print(f"pose #{poses} from {pid}: head {hx:.2f} {hy:.2f} {hz:.2f}", flush=True)
            else:
                print(NAMES.get(kind, kind), body[:4].hex(), body[4:200].decode("utf-8", "replace").replace("\n", " | "), flush=True)

    threading.Thread(target=reader, daemon=True).start()
    if a.scene:
        s.sendall(frame(SCENE, f"name={a.scene}\nflip=1\nfloor={a.floor}\n".encode()))
    t0 = time.time()
    while not a.seconds or time.time() - t0 < a.seconds:
        t = time.time() - t0
        ang = t * 0.4
        x, z = math.cos(ang) * a.radius, math.sin(ang) * a.radius
        facing = -ang  # walk tangentially
        hq = yaw_quat(facing + math.sin(t * 1.3) * 0.4)
        right = (math.cos(facing), 0, -math.sin(facing))
        fwd = (-math.sin(facing), 0, -math.cos(facing))
        def hand(side, phase):
            sw = math.sin(t * 2.6 + phase) * 0.15
            return (x + right[0] * 0.22 * side + fwd[0] * (0.2 + sw), a.floor + 1.05 + 0.25 * max(0, math.sin(t + phase)),
                    z + right[2] * 0.22 * side + fwd[2] * (0.2 + sw), *yaw_quat(facing))
        pose = struct.pack("<I7f7f7ffffI", 1, x, a.floor + 1.6, z, *hq, *hand(-1, 0), *hand(1, math.pi), 1.0, 1.60, a.floor, 3)
        s.sendall(frame(POSE, pose))
        if a.voice:  # 2.5 frames of 20 ms per 50 ms tick: alternate 2 and 3
            for _ in range(2 + (int(t * 20) % 2)):
                n0 = int((time.time() - t0) * 16000)
                tone = bytes(mu_encode(int(8000 * math.sin(2 * math.pi * 440 * (n0 + i) / 16000))) for i in range(320))
                s.sendall(frame(VOICE, struct.pack("<H", 0) + tone))
        time.sleep(0.05)
    s.close()


if __name__ == "__main__":
    sys.exit(main())
