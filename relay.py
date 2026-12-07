"""Room relay for the native SplatQuest clients (Quest APK, Steam Frame).

A native client opens `GET /relay` on serve.py; after the `200` response the connection
carries framed messages in both directions:

    u32 length (of what follows) | u8 type | payload          (little-endian)

The web app connects to `/relay-ws` instead (WebSocket): each binary message is one frame
without the length prefix (u8 type | payload).

Client -> server                         Server -> client
  1 HELLO    room "\n" profile             10 WELCOME  u32 you, u32 n, n * (u32 id, u32 len, profile),
  2 POSE     pose bytes (forwarded)                    u32 len, scene
  3 PROFILE  profile                       11 JOIN     u32 id, profile
  4 SCENE    scene                         12 LEAVE    u32 id
  5 VOICE    voice frame (forwarded)       13 PROFILE  u32 id, profile
  6 BALL     ball state (forwarded, kept)  17 BALL     u32 id, ball state
                                           14 POSE     u32 id, pose bytes
                                           15 SCENE    u32 id, scene
                                           16 VOICE    u32 id, voice frame

Profiles and scenes are "key=value" lines (UTF-8). Poses are opaque to the server.
Avatar models are stored by content hash: PUT /avatars/<hash>, GET /avatars/<hash>.
"""
import base64
import hashlib
import os
import re
import struct
import threading
from pathlib import Path

HELLO, POSE, PROFILE, SCENE, VOICE, BALL = 1, 2, 3, 4, 5, 6
WELCOME, JOIN, LEAVE, PEER_PROFILE, PEER_POSE, PEER_SCENE, PEER_VOICE, PEER_BALL = 10, 11, 12, 13, 14, 15, 16, 17
MAX_FRAME = 1 << 20
MAX_AVATAR = 64 << 20
HASH_RE = re.compile(r"^[0-9a-f]{16}$")
DEBUG = bool(os.environ.get("SPLATQUEST_RELAY_DEBUG"))


WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def ws_accept(key: str) -> str:
    return base64.b64encode(hashlib.sha1((key + WS_GUID).encode()).digest()).decode()


class Client:
    def __init__(self, cid, wfile, websocket=False):
        self.id = cid
        self.wfile = wfile
        self.websocket = websocket
        self.lock = threading.Lock()
        self.room = None
        self.profile = b""

    def send(self, kind: int, payload: bytes):
        if self.websocket:
            body = bytes([kind]) + payload
            n = len(body)
            head = bytes([0x82]) + (bytes([n]) if n < 126 else
                                    struct.pack(">BH", 126, n) if n < 65536 else struct.pack(">BQ", 127, n))
            data = head + body
        else:
            data = struct.pack("<IB", len(payload) + 1, kind) + payload
        with self.lock:
            try:
                self.wfile.write(data)
                self.wfile.flush()
            except OSError:
                pass


class Relay:
    def __init__(self, avatar_dir: Path):
        self.lock = threading.Lock()
        self.rooms = {}   # name -> {id: Client}
        self.scenes = {}  # name -> (owner id, scene bytes)
        self.balls = {}   # name -> (sender id, last ball state), replayed to people who join
        self.next_id = 1
        self.avatar_dir = avatar_dir
        avatar_dir.mkdir(parents=True, exist_ok=True)

    # ------------------------------------------------------------ rooms

    def rooms_text(self) -> str:
        lines = []
        with self.lock:
            for name, members in sorted(self.rooms.items()):
                people = ",".join(_field(c.profile, "name") or "?" for c in members.values())
                scene = _field(self.scenes.get(name, (0, b""))[1], "name")
                lines.append(f"{name}\t{len(members)}\t{people}\t{scene}")
        return "\n".join(lines) + ("\n" if lines else "")

    def serve(self, rfile, wfile):
        """Native clients: length-prefixed frames."""
        def frames():
            while True:
                head = rfile.read(5)
                if len(head) < 5:
                    return
                length, kind = struct.unpack("<IB", head)
                if length < 1 or length > MAX_FRAME:
                    return
                payload = rfile.read(length - 1)
                if len(payload) < length - 1:
                    return
                yield kind, payload
        self._run(Client(0, wfile), frames())

    def serve_websocket(self, rfile, wfile):
        """Web clients: one frame per binary WebSocket message."""
        client = Client(0, wfile, websocket=True)

        def messages():
            buf = b""
            while True:
                head = rfile.read(2)
                if len(head) < 2:
                    return
                op, n = head[0] & 0x0F, head[1] & 0x7F
                if n == 126:
                    n = struct.unpack(">H", rfile.read(2))[0]
                elif n == 127:
                    n = struct.unpack(">Q", rfile.read(8))[0]
                if n > MAX_FRAME:
                    return
                mask = rfile.read(4) if head[1] & 0x80 else b"\0\0\0\0"
                data = bytearray(rfile.read(n))
                for i in range(len(data)):
                    data[i] ^= mask[i & 3]
                if op == 8:  # close
                    return
                if op == 9:  # ping
                    with client.lock:
                        wfile.write(bytes([0x8A, len(data)]) + bytes(data[:125]))
                    continue
                if op in (0, 1, 2):
                    buf += bytes(data)
                    if head[0] & 0x80 and buf:  # final fragment
                        yield buf[0], buf[1:]
                        buf = b""
        self._run(client, messages())

    def _run(self, client, frames):
        with self.lock:
            client.id = self.next_id
            self.next_id += 1
        try:
            for kind, payload in frames:
                self.handle(client, kind, payload)
        except (OSError, struct.error):
            pass
        finally:
            self.drop(client)

    def handle(self, c: Client, kind: int, payload: bytes):
        if DEBUG:
            print(f"relay: client {c.id} room {c.room} kind {kind} {len(payload)} bytes", flush=True)
        if kind == HELLO and c.room is None:
            room, _, profile = payload.partition(b"\n")
            room = room.decode("utf-8", "replace").strip()[:64] or "lobby"
            c.profile = profile
            with self.lock:
                members = self.rooms.setdefault(room, {})
                peers = list(members.values())
                members[c.id] = c
                c.room = room
                owner, scene = self.scenes.get(room, (0, b""))
            body = struct.pack("<II", c.id, len(peers))
            for p in peers:
                body += struct.pack("<II", p.id, len(p.profile)) + p.profile
            body += struct.pack("<I", len(scene)) + scene
            c.send(WELCOME, body)
            with self.lock:
                ball = self.balls.get(room)
            if ball:
                c.send(PEER_BALL, struct.pack("<I", ball[0]) + ball[1])
            self.broadcast(c, JOIN, struct.pack("<I", c.id) + c.profile)
        elif c.room is None:
            return
        elif kind == POSE:
            self.broadcast(c, PEER_POSE, struct.pack("<I", c.id) + payload)
        elif kind == BALL:
            with self.lock:
                self.balls[c.room] = (c.id, payload)
            self.broadcast(c, PEER_BALL, struct.pack("<I", c.id) + payload)
        elif kind == VOICE:
            self.broadcast(c, PEER_VOICE, struct.pack("<I", c.id) + payload)
        elif kind == PROFILE:
            c.profile = payload
            self.broadcast(c, PEER_PROFILE, struct.pack("<I", c.id) + payload)
        elif kind == SCENE:
            with self.lock:
                self.scenes[c.room] = (c.id, payload)
            self.broadcast(c, PEER_SCENE, struct.pack("<I", c.id) + payload)

    def broadcast(self, sender: Client, kind: int, payload: bytes):
        with self.lock:
            targets = [p for p in self.rooms.get(sender.room, {}).values() if p is not sender]
        for p in targets:
            p.send(kind, payload)

    def drop(self, c: Client):
        if c.room is None:
            return
        with self.lock:
            members = self.rooms.get(c.room, {})
            members.pop(c.id, None)
            if not members:
                self.rooms.pop(c.room, None)
                self.scenes.pop(c.room, None)
                self.balls.pop(c.room, None)
        self.broadcast(c, LEAVE, struct.pack("<I", c.id))

    # ------------------------------------------------------------ avatars

    def avatar_path(self, h: str):
        return self.avatar_dir / f"{h}.glb" if HASH_RE.match(h) else None


def _field(text: bytes, key: str) -> str:
    for line in text.decode("utf-8", "replace").splitlines():
        k, _, v = line.partition("=")
        if k == key:
            return v
    return ""
