import * as THREE from "three";
import { SparkControls, SparkRenderer, SplatMesh, unpackSplat } from "@sparkjsdev/spark";
import { Avatar } from "./avatar.js";
import { Together, newRoomCode } from "./together.js";
import { RelayTogether, relayAvailable } from "./relay-together.js";

const $ = (id) => document.getElementById(id);
const ui = {
  file: $("file"),
  status: $("status"),
  statusBox: $("status-box"),
  bar: $("bar-fill"),
  stats: $("stats"),
  lodScale: $("lod-scale"),
  maxSh: $("max-sh"),
  flip: $("flip"),
  moveMode: $("move-mode"),
  walkGain: $("walk-gain"),
  myName: $("my-name"),
  myColor: $("my-color"),
  invite: $("invite"),
  roomBox: $("room-box"),
  roomCode: $("room-code"),
  roomPeople: $("room-people"),
  inviteLink: $("invite-link"),
  copyLink: $("copy-link"),
  shareLink: $("share-link"),
  voice: $("voice"),
  leave: $("leave"),
  library: $("library"),
  libraryList: $("library-list"),
  xrSlot: $("xr-slot"),
};

// Settings persist per headset; storage can be unavailable, so every access is guarded.
const SETTINGS_KEY = "splatquest.settings";
function loadSettings() {
  try {
    const s = JSON.parse(localStorage.getItem(SETTINGS_KEY) || "{}");
    if (s.lodScale) ui.lodScale.value = s.lodScale;
    if (s.maxSh !== undefined) ui.maxSh.value = s.maxSh;
    if (s.flip !== undefined) ui.flip.checked = s.flip;
    if (s.moveMode) ui.moveMode.value = s.moveMode;
    if (s.walkGain) ui.walkGain.value = s.walkGain;
    if (s.name) ui.myName.value = s.name;
    if (s.color) ui.myColor.dataset.value = s.color;
  } catch {}
}
function saveSettings() {
  try {
    localStorage.setItem(SETTINGS_KEY, JSON.stringify({
      lodScale: ui.lodScale.value, maxSh: ui.maxSh.value, flip: ui.flip.checked,
      moveMode: ui.moveMode.value, walkGain: ui.walkGain.value,
      name: ui.myName.value, color: ui.myColor.dataset.value,
    }));
  } catch {}
}
loadSettings();

// ---------------------------------------------------------------- scene

const canvas = $("view");
const renderer = new THREE.WebGLRenderer({ canvas, antialias: false });
renderer.setPixelRatio(Math.min(window.devicePixelRatio, 2));
renderer.setClearColor(0x0e1014);
renderer.xr.enabled = true;
renderer.xr.setReferenceSpaceType("local-floor");
renderer.xr.setFoveation(1);
// Splats are fill-rate bound; 0.75 of Quest 3's native eye buffer keeps 72 Hz on most scenes.
renderer.xr.setFramebufferScaleFactor(0.75);

const scene = new THREE.Scene();
// Only the avatars are lit meshes; splats ignore lights.
scene.add(new THREE.HemisphereLight(0xffffff, 0x445066, 2.2));
const spark = new SparkRenderer({ renderer, lodSplatScale: Number(ui.lodScale.value) });
scene.add(spark);

// rig = the player (camera + controllers); world = the splat scene the grips manipulate.
const rig = new THREE.Group();
scene.add(rig);
const camera = new THREE.PerspectiveCamera(70, 1, 0.02, 2000);
camera.position.set(0, 1.6, 0);
rig.add(camera);
const world = new THREE.Group();
scene.add(world);

const desktopControls = new SparkControls({ canvas });

function resize() {
  if (renderer.xr.isPresenting) return;
  renderer.setSize(window.innerWidth, window.innerHeight, false);
  camera.aspect = window.innerWidth / window.innerHeight;
  camera.updateProjectionMatrix();
}
window.addEventListener("resize", resize);
resize();

// ---------------------------------------------------------------- loading

let mesh = null;
let homePlacement = null;
let loadToken = 0;
let loaded = null; // { name, size } of the scene on screen

function fmtBytes(n) {
  if (n >= 1e9) return `${(n / 1e9).toFixed(2)} GB`;
  if (n >= 1e6) return `${(n / 1e6).toFixed(1)} MB`;
  return `${(n / 1e3).toFixed(0)} kB`;
}

function setStatus(text, frac, isError = false) {
  ui.statusBox.hidden = false;
  ui.status.textContent = text;
  ui.status.classList.toggle("err", isError);
  if (frac !== undefined) ui.bar.style.width = `${Math.round(frac * 100)}%`;
}

// Counts bytes as they flow so progress is exact even for multi-GB streams.
function countingStream(stream, total, onBytes) {
  let seen = 0;
  return stream.pipeThrough(new TransformStream({
    transform(chunk, controller) {
      seen += chunk.byteLength;
      onBytes(seen, total);
      controller.enqueue(chunk);
    },
  }));
}

// Splat count straight from the PLY header (other formats report nothing).
async function plyVertexCount(blob) {
  try {
    const head = await blob.slice(0, 65536).text();
    const m = /element vertex (\d+)/.exec(head.slice(0, head.indexOf("end_header")));
    return m ? Number(m[1]) : null;
  } catch {
    return null;
  }
}

// remote: the scene comes from someone else in the room, so we don't re-share it.
async function openSource({ name, size, getStream, count, verb = "Reading", remote = false, file = null }) {
  const token = ++loadToken;
  if (mesh) {
    world.remove(mesh);
    mesh.dispose();
    mesh = null;
  }
  ui.stats.textContent = "";
  const t0 = performance.now();
  setStatus(`${verb} ${name} (${fmtBytes(size)})…`, 0);

  let streamDone = false;
  try {
    const stream = countingStream(await getStream(), size, (seen, total) => {
      if (token !== loadToken) return;
      const frac = total ? seen / total : 0;
      setStatus(`${verb} ${name}: ${fmtBytes(seen)} / ${fmtBytes(total)}`, frac * 0.9);
      if (seen >= total && !streamDone) {
        streamDone = true;
        setStatus("Decoding and building level of detail…", 0.92);
      }
    });
    const next = new SplatMesh({
      stream,
      streamLength: size,
      fileName: name,
      lod: true,
    });
    await next.initialized;
    if (token !== loadToken) {
      next.dispose();
      return;
    }
    mesh = next;
    applyMeshSettings();
    world.add(mesh);
    const secs = ((performance.now() - t0) / 1000).toFixed(1);
    setStatus(`Loaded ${name}`, 1);
    const n = await count;
    ui.stats.textContent = `${n ? `${n.toLocaleString()} splats · ` : ""}${fmtBytes(size)} · ${secs} s`;
    loaded = { name, size };
    placeScene();
    if (!remote) together.setLocalScene({ name, size, splats: n ?? null, flip: ui.flip.checked }, getStream, file);
  } catch (err) {
    console.error(err);
    if (token === loadToken) setStatus(`Could not load ${name}: ${err.message ?? err}`, 0, true);
  }
}

function openFile(file) {
  openSource({
    name: file.name,
    size: file.size,
    getStream: async () => file.stream(),
    count: plyVertexCount(file),
    file,
  });
}

// URL loads need the size up front for progress; ask with HEAD first.
async function openUrlWithSize(url, name) {
  let size = 0;
  try {
    const head = await fetch(url, { method: "HEAD" });
    size = Number(head.headers.get("content-length")) || 0;
  } catch {}
  openSource({
    name: name ?? decodeURIComponent(url.split("/").pop()),
    size,
    getStream: async () => {
      const res = await fetch(url);
      if (!res.ok) throw new Error(`HTTP ${res.status}`);
      return res.body;
    },
  });
}

function applyMeshSettings() {
  if (!mesh) return;
  mesh.quaternion.set(ui.flip.checked ? 1 : 0, 0, 0, ui.flip.checked ? 0 : 1);
  mesh.maxSh = Number(ui.maxSh.value);
  mesh.updateGenerator?.();
  spark.lodSplatScale = Number(ui.lodScale.value);
}

// Robust bounds from a sample of splat centers, so stray floaters far away
// don't push the scene off into the distance.
function robustBounds() {
  const xs = [], ys = [], zs = [];
  // With LoD on, Spark frees the source splats and keeps only the LoD tree.
  const src = mesh.packedSplats?.lodSplats ?? mesh.packedSplats;
  const total = src?.numSplats ?? 0;
  if (!src?.packedArray) return null;
  const stride = Math.max(1, Math.floor(total / 200000));
  const p = new THREE.Vector3();
  for (let i = 0; i < total; i += stride) {
    p.copy(unpackSplat(src.packedArray, i, src.splatEncoding).center).applyQuaternion(mesh.quaternion);
    xs.push(p.x); ys.push(p.y); zs.push(p.z);
  }
  if (!xs.length) return null;
  const q = (arr, f) => {
    arr.sort((a, b) => a - b);
    return arr[Math.min(arr.length - 1, Math.floor(arr.length * f))];
  };
  const lo = new THREE.Vector3(q(xs, 0.05), q(ys, 0.05), q(zs, 0.05));
  const hi = new THREE.Vector3(q(xs, 0.95), q(ys, 0.95), q(zs, 0.95));
  return {
    center: lo.clone().add(hi).multiplyScalar(0.5),
    size: hi.clone().sub(lo),
    floorY: estimateFloor(ys),
  };
}

// The floor is the densest horizontal band of splats in the lower part of the scene.
// ys must already be sorted.
function estimateFloor(ys) {
  const lo = ys[Math.floor(ys.length * 0.01)];
  const hi = ys[Math.floor(ys.length * 0.99)];
  const top = lo + (hi - lo) * 0.4;
  const BIN = 0.05;
  const bins = new Array(Math.max(1, Math.ceil((top - lo) / BIN))).fill(0);
  for (const y of ys) {
    if (y < lo || y >= top) continue;
    bins[Math.floor((y - lo) / BIN)]++;
  }
  let best = 0;
  for (let i = 1; i < bins.length; i++) if (bins[i] > bins[best]) best = i;
  return lo + (best + 0.5) * BIN;
}

const isWalk = () => ui.moveMode.value === "walk";

// Fly mode: small captures (objects) go in front of you at chest height,
// large ones (rooms, outdoor) are centered on you at eye height.
// Walk mode: true scale, scene floor on the real floor, you standing at its center.
function placeScene() {
  world.position.set(0, 0, 0);
  world.quaternion.identity();
  world.scale.setScalar(1);
  rig.position.set(0, 0, 0);
  rig.quaternion.identity();
  lastHead = null;
  const b = mesh && robustBounds();
  if (!b) return;
  const radius = b.size.length() / 2;
  let target;
  if (isWalk()) {
    world.position.set(-b.center.x, -b.floorY, -b.center.z);
  } else {
    target = radius < 2.5
      ? new THREE.Vector3(0, 1.1, -(radius + 0.7))
      : new THREE.Vector3(0, 1.5, 0);
    world.position.copy(target.sub(b.center));
  }
  homePlacement = {
    pos: world.position.clone(),
    quat: world.quaternion.clone(),
    scale: world.scale.x,
  };
  if (!renderer.xr.isPresenting) {
    camera.position.set(0, 1.6, radius < 2.5 ? 0 : 0.01);
    camera.quaternion.identity();
  }
}

function resetView() {
  rig.position.set(0, 0, 0);
  rig.quaternion.identity();
  lastHead = null;
  if (homePlacement) {
    world.position.copy(homePlacement.pos);
    world.quaternion.copy(homePlacement.quat);
    world.scale.setScalar(homePlacement.scale);
  }
}

ui.file.addEventListener("change", () => {
  const f = ui.file.files?.[0];
  if (f) openFile(f);
  ui.file.value = "";
});
ui.lodScale.addEventListener("change", () => { saveSettings(); applyMeshSettings(); });
ui.maxSh.addEventListener("change", () => { saveSettings(); applyMeshSettings(); });
ui.flip.addEventListener("change", () => {
  saveSettings();
  applyMeshSettings();
  if (mesh) placeScene();
  if (together.localScene) together.setLocalScene({ ...together.localScene.meta, flip: ui.flip.checked }, together.localScene.getStream);
});
ui.moveMode.addEventListener("change", () => { saveSettings(); if (mesh) placeScene(); });
ui.walkGain.addEventListener("change", saveSettings);

// Optional library: the bundled server lists splat files at splats/index.json.
async function loadLibrary() {
  try {
    const res = await fetch("splats/index.json", { cache: "no-store" });
    if (!res.ok) return;
    const files = await res.json();
    if (!files.length) return;
    ui.libraryList.replaceChildren(...files.map((f) => {
      const li = document.createElement("li");
      const btn = document.createElement("button");
      btn.innerHTML = `<small>${fmtBytes(f.size)}</small>`;
      btn.prepend(document.createTextNode(f.name));
      btn.addEventListener("click", () => openSource({
        name: f.name,
        size: f.size,
        count: f.splats,
        getStream: async () => {
          const r = await fetch(`splats/${encodeURIComponent(f.name)}`);
          if (!r.ok) throw new Error(`HTTP ${r.status}`);
          return r.body;
        },
      }));
      li.append(btn);
      return li;
    }));
    ui.library.hidden = false;
  } catch {}
}
loadLibrary();

const params = new URLSearchParams(location.search);
if (params.get("url")) openUrlWithSize(params.get("url"));

// ---------------------------------------------------------------- together

const PUBLIC_URL = "https://benjamincbenet-prog.github.io/splatquest/";
const COLORS = ["#6aa8ff", "#ff8a65", "#7ed99a", "#f6c945", "#c792ea", "#ff6b9a"];

// Served by serve.py: use its room relay, shared with the native Quest / Steam Frame clients.
// Elsewhere (GitHub Pages, file://): peer-to-peer rooms over WebRTC.
const useRelay = await relayAvailable();
const together = new (useRelay ? RelayTogether : Together)({
  world,
  camera,
  Avatar,
  getPose: () => {
    const head = renderer.xr.isPresenting ? renderer.xr.getCamera() : camera;
    head.updateMatrixWorld();
    return {
      h: head.matrixWorld,
      l: hands.left?.grip.matrixWorld ?? null,
      r: hands.right?.grip.matrixWorld ?? null,
    };
  },
  onStatus: renderRoom,
  onSceneOffer: (meta) => {
    ui.flip.checked = meta.flip;
    if (loaded && loaded.name === meta.name && loaded.size === meta.size) {
      // Same file already open locally (they picked their own copy): just match orientation.
      applyMeshSettings();
      placeScene();
      return;
    }
    openSource({
      name: meta.name,
      size: meta.size,
      count: meta.splats,
      verb: "Receiving",
      remote: true,
      getStream: async () => together.requestScene(meta),
    });
  },
});

function inviteUrl(code) {
  if (useRelay) return `${location.origin}${location.pathname}?room=${encodeURIComponent(code)}`;
  const local = location.protocol === "file:" || ["localhost", "127.0.0.1"].includes(location.hostname);
  const base = local ? PUBLIC_URL : location.origin + location.pathname;
  return `${base}?room=${encodeURIComponent(code)}`;
}

function renderRoom({ code, people, error } = {}) {
  if (error) setStatus(`Room: ${error}`, undefined, true);
  if (code === undefined) return;
  ui.roomBox.hidden = !code;
  ui.invite.hidden = !!code;
  if (!code) return;
  ui.roomCode.textContent = code;
  ui.inviteLink.value = inviteUrl(code);
  ui.roomPeople.textContent = people.length
    ? `With ${people.join(", ")}`
    : "Waiting for someone to join…";
}

function profile() {
  return { name: ui.myName.value.trim() || "Guest", color: ui.myColor.dataset.value || COLORS[0] };
}

ui.myColor.dataset.value ||= COLORS[Math.floor(Math.random() * COLORS.length)];
for (const c of COLORS) {
  const b = document.createElement("button");
  b.style.background = c;
  b.title = c;
  b.addEventListener("click", () => {
    ui.myColor.dataset.value = c;
    markColor();
    saveSettings();
    together.setProfile(profile());
  });
  ui.myColor.append(b);
}
function markColor() {
  for (const b of ui.myColor.children) b.classList.toggle("on", b.title === ui.myColor.dataset.value);
}
markColor();
together.setProfile(profile());
ui.myName.addEventListener("change", () => { saveSettings(); together.setProfile(profile()); });

function joinRoom(code) {
  together.setProfile(profile());
  together.join(code);
  const url = new URL(location.href);
  url.searchParams.set("room", code);
  history.replaceState(null, "", url);
}

ui.invite.addEventListener("click", () => joinRoom(newRoomCode()));
ui.leave.addEventListener("click", () => {
  together.leave();
  together.disableVoice();
  ui.voice.textContent = "Turn on voice";
  const url = new URL(location.href);
  url.searchParams.delete("room");
  history.replaceState(null, "", url);
});
ui.copyLink.addEventListener("click", async () => {
  try {
    await navigator.clipboard.writeText(ui.inviteLink.value);
    ui.copyLink.textContent = "Copied";
  } catch {
    ui.inviteLink.select();
    document.execCommand("copy");
    ui.copyLink.textContent = "Copied";
  }
  setTimeout(() => { ui.copyLink.textContent = "Copy link"; }, 1500);
});
if (navigator.share) {
  ui.shareLink.addEventListener("click", () => navigator.share({
    title: "Join me in SplatQuest",
    url: ui.inviteLink.value,
  }).catch(() => {}));
} else {
  ui.shareLink.hidden = true;
}
ui.voice.addEventListener("click", async () => {
  if (together.voiceStream) {
    together.disableVoice();
    ui.voice.textContent = "Turn on voice";
    return;
  }
  try {
    await together.enableVoice();
    ui.voice.textContent = "Mute voice";
  } catch (err) {
    setStatus(`Microphone: ${err.message}`, undefined, true);
  }
});

if (params.get("room")) joinRoom(params.get("room"));

// ---------------------------------------------------------------- XR session

const xrButton = document.createElement("button");
xrButton.textContent = "Checking VR support…";
xrButton.disabled = true;
ui.xrSlot.append(xrButton);

let session = null;
async function initXr() {
  const ok = navigator.xr && await navigator.xr.isSessionSupported("immersive-vr").catch(() => false);
  if (!ok) {
    xrButton.textContent = window.isSecureContext ? "VR not available in this browser" : "VR needs https or localhost";
    return;
  }
  xrButton.disabled = false;
  xrButton.textContent = "Enter VR";
  xrButton.addEventListener("click", async () => {
    if (session) { session.end(); return; }
    try {
      session = await navigator.xr.requestSession("immersive-vr", {
        requiredFeatures: ["local-floor"],
        optionalFeatures: ["hand-tracking"],
      });
      session.addEventListener("end", () => {
        session = null;
        lastHead = null;
        xrButton.textContent = "Enter VR";
        camera.position.set(0, 1.6, 0);
        resize();
      });
      await renderer.xr.setSession(session);
      xrButton.textContent = "Exit VR";
    } catch (err) {
      console.error(err);
      session = null;
      setStatus(`Could not start VR: ${err.message}`, undefined, true);
    }
  });
}
initXr();

// ---------------------------------------------------------------- XR controls

const hands = {};
for (let i = 0; i < 2; i++) {
  const grip = renderer.xr.getControllerGrip(i);
  rig.add(grip);
  grip.addEventListener("connected", (e) => {
    hands[e.data.handedness] = { grip, source: e.data, prevButtons: [] };
  });
  grip.addEventListener("disconnected", (e) => {
    delete hands[e.data.handedness];
  });
  // Small marker so you can see where your hands are inside dense scenes.
  const marker = new THREE.Mesh(
    new THREE.SphereGeometry(0.015, 12, 8),
    new THREE.MeshBasicMaterial({ color: 0x6aa8ff }),
  );
  grip.add(marker);
}

const MOVE_SPEED = 1.5;
const SNAP_TURN = Math.PI / 6;
const TURN_SPEED = 1.8;
const FAST = 4;
const DEADZONE = 0.15;
const dz = (v) => (Math.abs(v) < DEADZONE ? 0 : (v - Math.sign(v) * DEADZONE) / (1 - DEADZONE));

let grab = null;
const tmpV = new THREE.Vector3();
const tmpQ = new THREE.Quaternion();
const UP = new THREE.Vector3(0, 1, 0);

function handPos(h) {
  return h.grip.getWorldPosition(new THREE.Vector3());
}
function gripping(h) {
  return !!h?.source.gamepad?.buttons[1]?.pressed;
}
function pressedEdge(h, idx) {
  const now = !!h?.source.gamepad?.buttons[idx]?.pressed;
  const was = !!h?.prevButtons[idx];
  return now && !was;
}

function updateGrab() {
  const active = ["left", "right"].filter((k) => gripping(hands[k]));
  const key = active.join("+");
  if (!active.length) { grab = null; return; }
  if (!grab || grab.key !== key) {
    const pts = active.map((k) => handPos(hands[k]));
    grab = {
      key,
      pts,
      pos: world.position.clone(),
      quat: world.quaternion.clone(),
      scale: world.scale.x,
    };
    return;
  }
  const pts = active.map((k) => handPos(hands[k]));
  const walk = isWalk();
  if (pts.length === 1) {
    tmpV.subVectors(pts[0], grab.pts[0]);
    if (walk) tmpV.y = 0; // keep the scene floor on the real floor
    world.position.copy(grab.pos).add(tmpV);
    return;
  }
  // Two hands: scale by hand distance, yaw by the horizontal hand axis, pivot at the midpoint.
  const m0 = grab.pts[0].clone().add(grab.pts[1]).multiplyScalar(0.5);
  const m1 = pts[0].clone().add(pts[1]).multiplyScalar(0.5);
  const d0 = grab.pts[0].distanceTo(grab.pts[1]);
  const d1 = pts[0].distanceTo(pts[1]);
  const s = walk ? 1 : THREE.MathUtils.clamp(d1 / Math.max(d0, 1e-3), 0.02, 50);
  if (walk) m0.y = m1.y = 0;
  const a0 = Math.atan2(grab.pts[1].x - grab.pts[0].x, grab.pts[1].z - grab.pts[0].z);
  const a1 = Math.atan2(pts[1].x - pts[0].x, pts[1].z - pts[0].z);
  tmpQ.setFromAxisAngle(UP, a1 - a0);
  world.scale.setScalar(grab.scale * s);
  world.quaternion.copy(tmpQ).multiply(grab.quat);
  world.position.copy(grab.pos).sub(m0).multiplyScalar(s).applyQuaternion(tmpQ).add(m1);
}

function updateSticks(dt) {
  const l = hands.left?.source.gamepad;
  const r = hands.right?.source.gamepad;
  const fast = (l?.buttons[0]?.pressed || r?.buttons[0]?.pressed) ? FAST : 1;
  const speed = MOVE_SPEED * fast * dt;

  const head = renderer.xr.getCamera();
  if (l) {
    const x = dz(l.axes[2] ?? 0), y = dz(l.axes[3] ?? 0);
    if (x || y) {
      const yaw = new THREE.Euler().setFromQuaternion(head.getWorldQuaternion(tmpQ), "YXZ").y;
      tmpV.set(x, 0, y).applyAxisAngle(UP, yaw).multiplyScalar(speed);
      rig.position.add(tmpV);
    }
  }
  if (r && isWalk()) {
    // Snap turn: smooth yaw while walking is a fast way to get sick.
    const x = r.axes[2] ?? 0;
    if (Math.abs(x) > 0.7 && !snapLatched) {
      snapLatched = true;
      turnRig(head, -Math.sign(x) * SNAP_TURN);
    } else if (Math.abs(x) < 0.3) {
      snapLatched = false;
    }
  } else if (r) {
    const x = dz(r.axes[2] ?? 0), y = dz(r.axes[3] ?? 0);
    if (x) {
      turnRig(head, -x * TURN_SPEED * dt);
    }
    if (y) rig.position.y -= y * speed;
  }
}

let snapLatched = false;

// Turn around the head, not the rig origin, so you don't swing sideways.
function turnRig(head, angle) {
  const pivot = head.getWorldPosition(new THREE.Vector3());
  tmpQ.setFromAxisAngle(UP, angle);
  rig.position.sub(pivot).applyQuaternion(tmpQ).add(pivot);
  rig.quaternion.premultiply(tmpQ);
}

// Walk gain: each real step also pushes the rig, so one meter walked covers
// `gain` meters of the scene. Head motion is measured in rig space, which the
// rig's own movement doesn't affect.
let lastHead = null;
function updateWalkGain() {
  const gain = Number(ui.walkGain.value);
  const head = rig.worldToLocal(renderer.xr.getCamera().getWorldPosition(new THREE.Vector3()));
  if (lastHead && gain !== 1) {
    tmpV.set(head.x - lastHead.x, 0, head.z - lastHead.z);
    // Ignore tracking jumps (recenter, guardian reset).
    if (tmpV.length() < 0.5) {
      rig.position.add(tmpV.multiplyScalar(gain - 1).applyQuaternion(rig.quaternion));
    }
  }
  lastHead = head;
}

function updateButtons() {
  for (const k of ["left", "right"]) {
    const h = hands[k];
    if (!h?.source.gamepad) continue;
    if (pressedEdge(h, 4)) resetView();      // A / X
    if (pressedEdge(h, 5)) session?.end();   // B / Y
    if (pressedEdge(h, 3)) {                 // stick click: fly <-> walk
      ui.moveMode.value = isWalk() ? "fly" : "walk";
      saveSettings();
      if (mesh) placeScene();
    }
    h.prevButtons = h.source.gamepad.buttons.map((b) => b.pressed);
  }
}

// ---------------------------------------------------------------- loop

let last = performance.now();
renderer.setAnimationLoop((time) => {
  const now = performance.now();
  const dt = Math.min(0.1, (now - last) / 1000);
  last = now;
  if (renderer.xr.isPresenting) {
    updateGrab();
    updateSticks(dt);
    if (isWalk()) updateWalkGain();
    updateButtons();
  } else {
    desktopControls.update(camera);
  }
  together.update(dt);
  renderer.render(scene, camera);
});

// Exposed for debugging from the console / test harness.
window.splatquest = { scene, world, rig, spark, together, get mesh() { return mesh; }, openUrlWithSize };
