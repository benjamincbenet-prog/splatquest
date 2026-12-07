import * as THREE from "three";

// Shared rooms through serve.py's relay (WebSocket), the same rooms the native Quest and
// Steam Frame clients use. Same interface as Together (together.js), which is used instead
// when the page isn't served by serve.py (e.g. GitHub Pages).
//
// Wire format: relay.py. Poses are 104 bytes in scene coordinates (the world group's local
// space), so people line up whatever each of them did to their own view.

const HELLO = 1, POSE = 2, PROFILE = 3, SCENE = 4, VOICE = 5;
const WELCOME = 10, JOIN = 11, LEAVE = 12, PEER_PROFILE = 13, PEER_POSE = 14, PEER_SCENE = 15, PEER_VOICE = 16, PEER_BALL = 17;
const POSE_HZ = 20;
const VOICE_RATE = 16000, VOICE_FRAME = 320;
const enc = new TextEncoder(), dec = new TextDecoder();

// URLs on serve.py, relative to the app root (this module's folder), so the test pages in
// tools/ resolve them the same way. In the standalone bundle there is no server.
function serverUrl(path) {
  try {
    return new URL(path, import.meta.url).href;
  } catch {
    return new URL(path, location.href).href;
  }
}

// Is this page served by serve.py with a room relay?
export async function relayAvailable() {
  try {
    const ctl = new AbortController();
    setTimeout(() => ctl.abort(), 1500);
    if (!import.meta.url.startsWith("http")) return false;
    const res = await fetch(serverUrl("rooms.txt"), { signal: ctl.signal, cache: "no-store" });
    return res.ok && (res.headers.get("content-type") || "").startsWith("text/plain");
  } catch {
    return false;
  }
}

function kv(text) {
  const out = {};
  for (const line of text.split("\n")) {
    const i = line.indexOf("=");
    if (i > 0) out[line.slice(0, i)] = line.slice(i + 1);
  }
  return out;
}
const kvText = (o) => Object.entries(o).map(([k, v]) => `${k}=${String(v).replace(/\n/g, " ")}`).join("\n") + "\n";

// G.711 mu-law, same as the native clients.
function muEncode(s) {
  const BIAS = 0x84, CLIP = 32635;
  let sign = (s >> 8) & 0x80;
  if (sign) s = -s;
  if (s > CLIP) s = CLIP;
  s += BIAS;
  let exp = 7;
  for (let mask = 0x4000; (s & mask) === 0 && exp > 0; exp--, mask >>= 1);
  const mant = (s >> (exp + 3)) & 0x0f;
  return ~(sign | (exp << 4) | mant) & 0xff;
}
function muDecode(u) {
  u = ~u & 0xff;
  const sign = u & 0x80, exp = (u >> 4) & 7, mant = u & 0x0f;
  const s = (((mant << 3) + 0x84) << exp) - 0x84;
  return sign ? -s : s;
}

export class RelayTogether {
  constructor({ world, camera, getPose, Avatar, onStatus, onSceneOffer }) {
    this.world = world;
    this.getPose = getPose;
    this.Avatar = Avatar;
    this.onStatus = onStatus;
    this.onSceneOffer = onSceneOffer;
    this.avatars = new Map();  // peer id -> Avatar
    this.names = new Map();
    this.ws = null;
    this.code = null;
    this.profile = { name: "Guest", color: "#6aa8ff" };
    this.localScene = null;
    this.listener = new THREE.AudioListener();
    camera.add(this.listener);
    this.voiceStream = null;
    this.sendTimer = 0;
    this.kind = "relay";
  }

  get active() { return !!this.ws; }

  join(code) {
    if (this.ws) this.leave();
    this.code = code;
    const url = new URL(serverUrl("relay-ws"));
    url.protocol = url.protocol === "https:" ? "wss:" : "ws:";
    const ws = new WebSocket(url);
    ws.binaryType = "arraybuffer";
    this.ws = ws;
    ws.onopen = () => this.send(HELLO, enc.encode(`${code}\n${this.profileText()}`));
    ws.onmessage = (ev) => this.receive(new Uint8Array(ev.data));
    ws.onclose = () => {
      if (this.ws !== ws) return;
      this.onStatus?.({ error: "Lost the connection to the room server." });
      this.leave();
    };
    this.status();
  }

  leave() {
    const ws = this.ws;
    this.ws = null;
    this.code = null;
    ws?.close();
    for (const id of [...this.avatars.keys()]) this.dropAvatar(id);
    this.status();
  }

  send(kind, payload) {
    if (this.ws?.readyState !== WebSocket.OPEN) return;
    const msg = new Uint8Array(1 + payload.length);
    msg[0] = kind;
    msg.set(payload, 1);
    this.ws.send(msg);
  }

  profileText() {
    return kvText({ name: this.profile.name, color: this.profile.color, height: "1.60" });
  }

  setProfile(profile) {
    this.profile = profile;
    if (this.active) this.send(PROFILE, enc.encode(this.profileText()));
  }

  status() {
    this.onStatus?.({ code: this.code, people: [...this.avatars.keys()].map((id) => this.names.get(id) || "Guest") });
  }

  avatarFor(id) {
    let a = this.avatars.get(id);
    if (!a) {
      a = new this.Avatar({ name: this.names.get(id) || "Guest", color: "#bbbbbb" });
      this.world.add(a.group);
      this.avatars.set(id, a);
    }
    return a;
  }

  dropAvatar(id) {
    const a = this.avatars.get(id);
    if (!a) return;
    a.dispose();
    this.avatars.delete(id);
  }

  setPeerProfile(id, text) {
    const p = kv(text);
    this.names.set(id, p.name || "Guest");
    this.avatarFor(id).setProfile({ name: p.name || "Guest", color: p.color || "#bbbbbb" });
  }

  receive(m) {
    const dv = new DataView(m.buffer, m.byteOffset, m.byteLength);
    const kind = m[0];
    if (m.length < 5) return;
    const id = dv.getUint32(1, true);
    const rest = m.subarray(5);
    if (kind === WELCOME) {
      let off = 5 + 4;
      const n = dv.getUint32(5, true);
      for (let i = 0; i < n; i++) {
        const pid = dv.getUint32(off, true), len = dv.getUint32(off + 4, true);
        this.setPeerProfile(pid, dec.decode(m.subarray(off + 8, off + 8 + len)));
        off += 8 + len;
      }
      const sceneLen = dv.getUint32(off, true);
      const scene = dec.decode(m.subarray(off + 4, off + 4 + sceneLen));
      if (scene) this.offerScene(scene);
      else this.publishScene();
      this.status();
    } else if (kind === JOIN || kind === PEER_PROFILE) {
      this.setPeerProfile(id, dec.decode(rest));
      this.status();
    } else if (kind === LEAVE) {
      this.dropAvatar(id);
      this.names.delete(id);
      this.status();
    } else if (kind === PEER_POSE && rest.length >= 104) {
      const f = new Float32Array(rest.buffer.slice(rest.byteOffset + 4, rest.byteOffset + 4 + 96));
      const flags = new DataView(rest.buffer, rest.byteOffset).getUint32(100, true);
      this.avatarFor(id).setPose({
        h: [...f.subarray(0, 7)],
        l: flags & 1 ? [...f.subarray(7, 14)] : null,
        r: flags & 2 ? [...f.subarray(14, 21)] : null,
        s: f[21] || 1,
      });
    } else if (kind === PEER_SCENE) {
      this.offerScene(dec.decode(rest));
    } else if (kind === PEER_VOICE) {
      this.playVoice(id, rest);
    } else if (kind === PEER_BALL && rest.length >= 60) {
      this.showBall(new DataView(rest.buffer, rest.byteOffset, 60));
    }
  }

  // ------------------------------------------------------------ scenes (by file name, from the server)

  offerScene(text) {
    const s = kv(text);
    if (!s.name) return;
    this.onSceneOffer?.({ name: s.name, size: Number(s.size) || 0, flip: s.flip !== "0", splats: null });
  }

  // `file`: the local File, if any: when the server doesn't have it, it's uploaded so the
  // native headsets (which load scenes by name from the server) can open it too.
  setLocalScene(meta, getStream, file = null) {
    this.localScene = { meta, getStream };
    this.publishScene();
    if (file) this.shareFile(file).catch((e) => this.onStatus?.({ error: `Couldn't share ${file.name}: ${e.message}` }));
  }

  async shareFile(file) {
    const index = await (await fetch(serverUrl("splats/index.json"), { cache: "no-store" })).json();
    if (index.some((f) => f.name === file.name)) return;
    const res = await fetch(serverUrl(`splats/${encodeURIComponent(file.name)}`), { method: "PUT", body: file });
    if (!res.ok && res.status !== 409) throw new Error(`HTTP ${res.status}`);
    this.publishScene();  // announce again so others retry now that it's there
  }

  publishScene() {
    if (!this.active || !this.localScene) return;
    const { name, size, flip } = this.localScene.meta;
    this.send(SCENE, enc.encode(kvText({ name, size, flip: flip ? 1 : 0 })));
  }

  // A stream of the scene file from the server (same shape as Together.requestScene).
  requestScene(meta) {
    let reader;
    return new ReadableStream({
      async start(c) {
        const res = await fetch(serverUrl(`splats/${encodeURIComponent(meta.name)}`));
        if (!res.ok) {
          c.error(new Error(`${meta.name} isn't on the server (HTTP ${res.status})`));
          return;
        }
        reader = res.body.getReader();
      },
      async pull(c) {
        if (!reader) return;
        const { done, value } = await reader.read();
        if (done) c.close();
        else c.enqueue(value);
      },
      cancel() { reader?.cancel(); },
    });
  }

  // ------------------------------------------------------------ the headsets' basketball (shown, not simulated)

  showBall(dv) {
    const active = dv.getUint32(56, true) & 1;
    if (!this.ball) {
      if (!active) return;
      this.ball = new THREE.Mesh(new THREE.SphereGeometry(0.12, 32, 16),
        new THREE.MeshStandardMaterial({ color: 0xcd5a1e, roughness: 0.8 }));
      this.ball.target = new THREE.Vector3();
      this.world.add(this.ball);
    }
    this.ball.visible = !!active;
    const f = (i) => dv.getFloat32(4 + i * 4, true);
    this.ball.target.set(f(0), f(1), f(2));
    this.ball.vel = new THREE.Vector3(f(3), f(4), f(5));
    this.ball.quaternion.set(f(6), f(7), f(8), f(9));
    if (!this.ball.shown) {
      this.ball.position.copy(this.ball.target);
      this.ball.shown = true;
    }
  }

  // ------------------------------------------------------------ per frame

  update(dt) {
    for (const a of this.avatars.values()) a.update(dt);
    if (this.ball?.visible) {
      // Extrapolate between the 20 Hz updates, then ease toward the latest state.
      this.ball.target.addScaledVector(this.ball.vel, dt);
      this.ball.position.lerp(this.ball.target, 1 - Math.exp(-20 * dt));
    }
    if (!this.active) return;
    this.sendTimer -= dt;
    if (this.sendTimer > 0) return;
    this.sendTimer = 1 / POSE_HZ;
    const { h, l, r } = this.getPose();
    const inv = this.world.matrixWorld.clone().invert();
    const buf = new ArrayBuffer(104);
    const dv = new DataView(buf);
    dv.setUint32(0, 1, true);
    const put = (m, at) => {
      const p = new THREE.Vector3(), q = new THREE.Quaternion(), s = new THREE.Vector3();
      new THREE.Matrix4().multiplyMatrices(inv, m).decompose(p, q, s);
      [p.x, p.y, p.z, q.x, q.y, q.z, q.w].forEach((v, i) => dv.setFloat32(at + i * 4, v, true));
    };
    put(h, 4);
    if (l) put(l, 32);
    if (r) put(r, 60);
    const headWorld = new THREE.Vector3().setFromMatrixPosition(h);
    const floorLocal = new THREE.Vector3(headWorld.x, 0, headWorld.z).applyMatrix4(inv);
    dv.setFloat32(88, this.world.scale.x, true);
    dv.setFloat32(92, 1.6, true);
    dv.setFloat32(96, floorLocal.y, true);
    dv.setUint32(100, (l ? 1 : 0) | (r ? 2 : 0), true);
    this.send(POSE, new Uint8Array(buf));
  }

  // ------------------------------------------------------------ voice (16 kHz mu-law, like the native clients)

  async enableVoice() {
    if (this.voiceStream) return true;
    this.voiceStream = await navigator.mediaDevices.getUserMedia({
      audio: { echoCancellation: true, noiseSuppression: true, autoGainControl: true },
    });
    this.listener.context.resume();
    const ctx = new AudioContext({ sampleRate: VOICE_RATE });
    const src = ctx.createMediaStreamSource(this.voiceStream);
    const proc = ctx.createScriptProcessor(1024, 1, 1);
    let pending = [], seq = 0, hang = 0;
    proc.onaudioprocess = (e) => {
      pending.push(...e.inputBuffer.getChannelData(0));
      while (pending.length >= VOICE_FRAME) {
        const frame = pending.slice(0, VOICE_FRAME);
        pending = pending.slice(VOICE_FRAME);
        const rms = Math.sqrt(frame.reduce((a, v) => a + v * v, 0) / VOICE_FRAME);
        if (rms > 0.012) hang = 15;
        if (hang > 0) {
          hang--;
          const out = new Uint8Array(2 + VOICE_FRAME);
          out[0] = seq & 0xff;
          out[1] = (seq >> 8) & 0xff;
          for (let i = 0; i < VOICE_FRAME; i++) out[2 + i] = muEncode(Math.max(-32768, Math.min(32767, Math.round(frame[i] * 32767))));
          this.send(VOICE, out);
        }
        seq = (seq + 1) & 0xffff;
      }
    };
    src.connect(proc);
    proc.connect(ctx.destination);  // ScriptProcessor only runs when connected (outputs silence)
    this.voiceCtx = ctx;
    return true;
  }

  disableVoice() {
    if (!this.voiceStream) return;
    this.voiceStream.getTracks().forEach((t) => t.stop());
    this.voiceCtx?.close();
    this.voiceStream = null;
    this.voiceCtx = null;
  }

  playVoice(id, data) {
    if (data.length < 2 + VOICE_FRAME) return;
    const a = this.avatarFor(id);
    const ctx = this.listener.context;
    if (!a.voice) {
      // Each speaker's frames are scheduled back to back into a gain node that a
      // PositionalAudio on their head spatializes.
      const gain = ctx.createGain();
      const pos = new THREE.PositionalAudio(this.listener);
      pos.setNodeSource(gain);
      pos.setRefDistance(1);
      pos.setRolloffFactor(1.2);
      a.head.add(pos);
      a.voice = { gain, pos, next: 0 };
    }
    const buf = ctx.createBuffer(1, VOICE_FRAME, VOICE_RATE);
    const ch = buf.getChannelData(0);
    for (let i = 0; i < VOICE_FRAME; i++) ch[i] = muDecode(data[2 + i]) / 32768;
    const v = a.voice;
    const now = ctx.currentTime;
    if (v.next < now + 0.02 || v.next > now + 0.3) v.next = now + 0.06;  // (re)prime 60 ms, cap latency
    const node = ctx.createBufferSource();
    node.buffer = buf;
    node.connect(v.gain);
    node.start(v.next);
    v.next += VOICE_FRAME / VOICE_RATE;
  }
}
