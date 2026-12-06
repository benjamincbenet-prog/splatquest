import * as THREE from "three";
import { joinRoom } from "trystero";

// Shared rooms over WebRTC. Signaling goes through public Nostr relays (Trystero),
// so there is no server of our own: GitHub Pages hosting is enough.
//
// Everything sent is in scene coordinates (the world group's local space), so
// people line up in the same place in the scan whatever each of them did to
// move, turn or scale it locally.

const APP_ID = "benjamincbenet-prog/splatquest";
const POSE_HZ = 20;
const CHUNK = 1 << 20;

const WORDS = ["amber", "birch", "cedar", "coral", "delta", "ember", "fern", "frost", "harbor",
  "indigo", "jade", "lumen", "maple", "mesa", "nova", "onyx", "pine", "quartz", "river",
  "sable", "slate", "tide", "umber", "vale", "willow", "zephyr"];

export function newRoomCode() {
  const r = crypto.getRandomValues(new Uint32Array(3));
  return `${WORDS[r[0] % WORDS.length]}-${WORDS[r[1] % WORDS.length]}-${100 + (r[2] % 900)}`;
}

export class Together {
  // world: THREE.Group the scan lives in; getPose(): {h, l, r} as world-space Matrix4s (l/r may be null)
  constructor({ world, camera, getPose, Avatar, onStatus, onSceneOffer }) {
    this.world = world;
    this.getPose = getPose;
    this.Avatar = Avatar;
    this.onStatus = onStatus;
    this.onSceneOffer = onSceneOffer;
    this.avatars = new Map();
    this.room = null;
    this.code = null;
    this.profile = { name: "Guest", color: "#6aa8ff" };
    this.localScene = null; // { meta, getStream } of what we loaded ourselves
    this.incoming = null; // transfer we are receiving
    this.listener = new THREE.AudioListener();
    camera.add(this.listener);
    this.voiceStream = null;
    this.sendTimer = 0;
  }

  get active() { return !!this.room; }

  peerCount() { return this.avatars.size; }

  join(code) {
    if (this.room) this.leave();
    this.code = code;
    // identity "none": every tab is its own person, which also makes testing with two tabs work.
    const room = joinRoom({ appId: APP_ID, password: code, identity: "none" }, code);
    this.room = room;

    // Initial values aren't broadcast; only set() publishes our slot.
    this.profileState = room.makeUserState("profile", null);
    this.profileState.set(this.profile);
    this.sceneState = room.makeState("scene", null);
    const [pose, sceneReq, sceneChunk] = ["pose", "scene-req", "scene-chunk"].map((n) => room.makeAction(n));
    this.poseAction = pose;
    this.sceneReq = sceneReq;
    this.sceneChunk = sceneChunk;

    this.profileState.onChange((value, ctx) => {
      if (ctx.self) return;
      if (ctx.removed || !value) { this.dropAvatar(ctx.userId); return; }
      this.avatarFor(ctx.userId, value).setProfile(value);
      this.status();
    }, { replay: true });

    room.onUserJoin(({ userId, peerId }) => {
      this.avatarFor(userId);
      if (this.voiceStream) room.addStream(this.voiceStream, { target: peerId });
      this.status();
    }, { replay: true });
    room.onUserLeave(({ userId }) => {
      this.dropAvatar(userId);
      if (this.incoming?.ownerId === userId) this.failIncoming("The person sharing the scene left.");
      this.status();
    });

    pose.onMessage((p, { userId }) => {
      if (Array.isArray(p?.h)) this.avatarFor(userId).setPose(p);
    });

    this.sceneState.onChange((meta, ctx) => {
      if (!meta || meta.owner === this.selfId) return;
      this.onSceneOffer?.(meta, ctx);
    }, { replay: true });

    sceneReq.onMessage((req, { peerId }) => {
      if (this.localScene && req?.id === this.localScene.meta.id) this.sendScene(peerId);
    });
    sceneChunk.onMessage((bytes, { userId, metadata }) => this.receiveChunk(bytes, userId, metadata));

    room.onPeerStream((stream, { userId }) => this.attachVoice(userId, stream));
    room.onError((err) => {
      console.warn("room error", err);
      this.onStatus?.({ error: err.message });
    });

    room.getSelf().then((self) => {
      this.selfId = self.userId;
      if (this.localScene) this.publishScene();
    });
    this.status();
  }

  leave() {
    if (!this.room) return;
    this.room.leave();
    this.room = null;
    this.code = null;
    for (const id of [...this.avatars.keys()]) this.dropAvatar(id);
    this.failIncoming("Left the room.");
    this.status();
  }

  setProfile(profile) {
    this.profile = profile;
    this.profileState?.set(profile);
  }

  status() {
    this.onStatus?.({ code: this.code, people: [...this.avatars.values()].map((a) => a.name) });
  }

  avatarFor(userId, profile) {
    let a = this.avatars.get(userId);
    if (!a) {
      a = new this.Avatar(profile ?? this.profileState?.get(userId) ?? { name: "Guest", color: "#bbbbbb" });
      this.world.add(a.group);
      this.avatars.set(userId, a);
    }
    return a;
  }

  dropAvatar(userId) {
    const a = this.avatars.get(userId);
    if (!a) return;
    a.dispose();
    this.avatars.delete(userId);
  }

  // ------------------------------------------------------------ per frame

  update(dt) {
    for (const a of this.avatars.values()) a.update(dt);
    if (!this.room || !this.avatars.size) return;
    this.sendTimer -= dt;
    if (this.sendTimer > 0) return;
    this.sendTimer = 1 / POSE_HZ;
    const { h, l, r } = this.getPose();
    const inv = this.world.matrixWorld.clone().invert();
    this.poseAction.send({
      h: toLocal(h, inv),
      l: l ? toLocal(l, inv) : null,
      r: r ? toLocal(r, inv) : null,
      s: this.world.scale.x,
    });
  }

  // ------------------------------------------------------------ scene sharing

  // Called after we load a file ourselves: everyone else in the room gets it.
  setLocalScene(meta, getStream) {
    this.localScene = { meta: { ...meta, id: crypto.randomUUID() }, getStream };
    this.publishScene();
  }

  publishScene() {
    if (!this.room || !this.selfId || !this.localScene) return;
    this.sceneState.set({ ...this.localScene.meta, owner: this.selfId });
  }

  async sendScene(peerId) {
    const reader = (await this.localScene.getStream()).getReader();
    const id = this.localScene.meta.id;
    let buf = new Uint8Array(CHUNK);
    let fill = 0;
    let i = 0;
    const flush = async (last) => {
      await this.sceneChunk.send(buf.subarray(0, fill), { target: peerId, metadata: { id, i: i++, last } });
      buf = new Uint8Array(CHUNK);
      fill = 0;
    };
    try {
      for (;;) {
        const { done, value } = await reader.read();
        if (done) break;
        let off = 0;
        while (off < value.byteLength) {
          const n = Math.min(CHUNK - fill, value.byteLength - off);
          buf.set(value.subarray(off, off + n), fill);
          fill += n;
          off += n;
          if (fill === CHUNK) await flush(false);
        }
      }
      await flush(true);
    } catch (err) {
      console.warn("scene send stopped", err);
    }
  }

  // Ask the owner for the scene; returns a ReadableStream that fills as chunks arrive,
  // so decoding starts before the transfer finishes.
  requestScene(meta) {
    this.failIncoming();
    let controller;
    const stream = new ReadableStream({ start(c) { controller = c; } });
    this.incoming = { id: meta.id, ownerId: meta.owner, next: 0, pending: new Map(), controller };
    this.sceneReq.send({ id: meta.id });
    return stream;
  }

  receiveChunk(bytes, userId, meta) {
    const inc = this.incoming;
    if (!inc || meta?.id !== inc.id) return;
    inc.pending.set(meta.i, { bytes: new Uint8Array(bytes), last: meta.last });
    while (inc.pending.has(inc.next)) {
      const c = inc.pending.get(inc.next);
      inc.pending.delete(inc.next++);
      inc.controller.enqueue(c.bytes);
      if (c.last) {
        inc.controller.close();
        this.incoming = null;
        return;
      }
    }
  }

  failIncoming(reason) {
    if (!this.incoming) return;
    try { this.incoming.controller.error(new Error(reason ?? "Transfer cancelled")); } catch {}
    this.incoming = null;
  }

  // ------------------------------------------------------------ voice

  async enableVoice() {
    if (this.voiceStream) return true;
    this.voiceStream = await navigator.mediaDevices.getUserMedia({
      audio: { echoCancellation: true, noiseSuppression: true, autoGainControl: true },
    });
    this.listener.context.resume();
    if (this.room) await this.room.addStream(this.voiceStream);
    return true;
  }

  disableVoice() {
    if (!this.voiceStream) return;
    this.room?.removeStream(this.voiceStream);
    this.voiceStream.getTracks().forEach((t) => t.stop());
    this.voiceStream = null;
  }

  attachVoice(userId, stream) {
    const a = this.avatarFor(userId);
    // Chrome only pulls WebRTC audio into Web Audio if a media element also plays it.
    const el = new Audio();
    el.muted = true;
    el.srcObject = stream;
    el.play().catch(() => {});
    this.listener.context.resume();
    a.audio?.disconnect?.();
    const audio = new THREE.PositionalAudio(this.listener);
    audio.setMediaStreamSource(stream);
    audio.setRefDistance(1);
    audio.setRolloffFactor(1.2);
    a.head.add(audio);
    a.audio = audio;
  }
}

const tp = new THREE.Vector3();
const tq = new THREE.Quaternion();
const ts = new THREE.Vector3();
function toLocal(m, inv) {
  new THREE.Matrix4().multiplyMatrices(inv, m).decompose(tp, tq, ts);
  return [tp.x, tp.y, tp.z, tq.x, tq.y, tq.z, tq.w].map((v) => Math.round(v * 1e4) / 1e4);
}
