"""Room relay for the native SplatQuest clients (Quest APK, Steam Frame).

A client opens `GET /relay` on serve.py; after the `200` response the connection carries
framed messages in both directions:

    u32 length (of what follows) | u8 type | payload          (little-endian)

Client -> server                         Server -> client
  1 HELLO    room "\n" profile             10 WELCOME  u32 you, u32 n, n * (u32 id, u32 len, profile),
  2 POSE     pose bytes (forwarded)                    u32 len, scene
  3 PROFILE  profile                       11 JOIN     u32 id, profile
  4 SCENE    scene                         12 LEAVE    u32 id
                                           13 PROFILE  u32 id, profile
                                           14 POSE     u32 id, pose bytes
                                           15 SCENE    u32 id, scene

Profiles and scenes are "key=value" lines (UTF-8). Poses are opaque to the server.
Avatar models are stored by content hash: PUT /avatars/<hash>, GET /avatars/<hash>.
"""
import re
import struct
import threading
from pathlib import Path

HELLO, POSE, PROFILE, SCENE = 1, 2, 3, 4
WELCOME, JOIN, LEAVE, PEER_PROFILE, PEER_POSE, PEER_SCENE = 10, 11, 12, 13, 14, 15
MAX_FRAME = 1 << 20
MAX_AVATAR = 64 << 20
HASH_RE = re.compile(r"^[0-9a-f]{16}$")


def frame(kind: int, payload: bytes) -> bytes:
    return struct.pack("<IB", len(payload) + 1, kind) + payload


class Client:
    def __init__(self, cid, wfile):
        self.id = cid
        self.wfile = wfile
        self.lock = threading.Lock()
        self.room = None
        self.profile = b""

    def send(self, data: bytes):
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
        with self.lock:
            client = Client(self.next_id, wfile)
            self.next_id += 1
        try:
            while True:
                head = rfile.read(5)
                if len(head) < 5:
                    break
                length, kind = struct.unpack("<IB", head)
                if length < 1 or length > MAX_FRAME:
                    break
                payload = rfile.read(length - 1)
                if len(payload) < length - 1:
                    break
                self.handle(client, kind, payload)
        finally:
            self.drop(client)

    def handle(self, c: Client, kind: int, payload: bytes):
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
            c.send(frame(WELCOME, body))
            self.broadcast(c, frame(JOIN, struct.pack("<I", c.id) + c.profile))
        elif c.room is None:
            return
        elif kind == POSE:
            self.broadcast(c, frame(PEER_POSE, struct.pack("<I", c.id) + payload))
        elif kind == PROFILE:
            c.profile = payload
            self.broadcast(c, frame(PEER_PROFILE, struct.pack("<I", c.id) + payload))
        elif kind == SCENE:
            with self.lock:
                self.scenes[c.room] = (c.id, payload)
            self.broadcast(c, frame(PEER_SCENE, struct.pack("<I", c.id) + payload))

    def broadcast(self, sender: Client, data: bytes):
        with self.lock:
            targets = [p for p in self.rooms.get(sender.room, {}).values() if p is not sender]
        for p in targets:
            p.send(data)

    def drop(self, c: Client):
        if c.room is None:
            return
        with self.lock:
            members = self.rooms.get(c.room, {})
            members.pop(c.id, None)
            if not members:
                self.rooms.pop(c.room, None)
                self.scenes.pop(c.room, None)
        self.broadcast(c, frame(LEAVE, struct.pack("<I", c.id)))

    # ------------------------------------------------------------ avatars

    def avatar_path(self, h: str):
        return self.avatar_dir / f"{h}.glb" if HASH_RE.match(h) else None


def _field(text: bytes, key: str) -> str:
    for line in text.decode("utf-8", "replace").splitlines():
        k, _, v = line.partition("=")
        if k == key:
            return v
    return ""
