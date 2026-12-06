import * as THREE from "three";

// A remote person: head with visor, a torso that follows the head's yaw,
// two hands, and a name tag. Poses arrive ~20 Hz and are smoothed here.
// All coordinates are in scene (world-group) space; `size` compensates for
// the sender's own world scale so people keep human proportions.

const SMOOTH = 14; // 1/s, exponential follow rate

function nameTag(text, color) {
  const canvas = document.createElement("canvas");
  canvas.width = 512;
  canvas.height = 128;
  const ctx = canvas.getContext("2d");
  ctx.font = "600 64px system-ui, sans-serif";
  const w = Math.min(500, ctx.measureText(text).width + 56);
  ctx.fillStyle = "rgba(14, 16, 20, 0.8)";
  ctx.beginPath();
  ctx.roundRect((512 - w) / 2, 14, w, 100, 50);
  ctx.fill();
  ctx.fillStyle = color;
  ctx.textAlign = "center";
  ctx.textBaseline = "middle";
  ctx.fillText(text, 256, 66, 460);
  const tex = new THREE.CanvasTexture(canvas);
  tex.colorSpace = THREE.SRGBColorSpace;
  const sprite = new THREE.Sprite(new THREE.SpriteMaterial({ map: tex, depthTest: false, transparent: true }));
  sprite.scale.set(0.4, 0.1, 1);
  sprite.renderOrder = 10;
  return sprite;
}

export class Avatar {
  constructor({ name, color }) {
    this.group = new THREE.Group();
    this.color = new THREE.Color(color);
    const skin = new THREE.MeshLambertMaterial({ color: this.color });
    this.skin = skin;
    const dark = new THREE.MeshLambertMaterial({ color: 0x15181f });

    this.head = new THREE.Group();
    const skull = new THREE.Mesh(new THREE.SphereGeometry(0.1, 24, 16), skin);
    skull.scale.set(1, 1.15, 1.05);
    const visor = new THREE.Mesh(new THREE.BoxGeometry(0.17, 0.065, 0.06), dark);
    visor.position.set(0, 0.01, -0.085);
    this.head.add(skull, visor);

    this.body = new THREE.Group();
    const torso = new THREE.Mesh(new THREE.CapsuleGeometry(0.15, 0.32, 6, 16), skin);
    torso.scale.set(1, 1, 0.6);
    torso.position.y = -0.48;
    const neck = new THREE.Mesh(new THREE.CylinderGeometry(0.04, 0.05, 0.12, 12), skin);
    neck.position.y = -0.17;
    this.body.add(torso, neck);

    this.hands = [0, 1].map(() => {
      const hand = new THREE.Mesh(new THREE.BoxGeometry(0.07, 0.035, 0.11), skin);
      hand.visible = false;
      return hand;
    });

    this.tag = nameTag(name, `#${this.color.getHexString()}`);
    this.group.add(this.head, this.body, ...this.hands, this.tag);
    this.group.visible = false;
    this.target = null;
    this.size = 1;
    this.name = name;
    this.audio = null;
  }

  setProfile({ name, color }) {
    if (name === this.name && new THREE.Color(color).equals(this.color)) return;
    this.name = name;
    this.color.set(color);
    this.skin.color.copy(this.color);
    this.group.remove(this.tag);
    this.tag.material.map.dispose();
    this.tag.material.dispose();
    this.tag = nameTag(name, `#${this.color.getHexString()}`);
    this.group.add(this.tag);
  }

  // pose = { h: [x,y,z, qx,qy,qz,qw], l: [...] | null, r: [...] | null, s: senderWorldScale }
  setPose(pose) {
    const first = !this.target;
    this.target = pose;
    this.size = 1 / Math.max(1e-3, pose.s || 1);
    if (first) {
      this.group.visible = true;
      this.update(1); // snap on first pose
    }
  }

  update(dt) {
    const t = this.target;
    if (!t) return;
    const k = 1 - Math.exp(-SMOOTH * dt);
    follow(this.head, t.h, k);
    this.head.scale.setScalar(this.size);

    // Body hangs below the head and only turns with its yaw.
    const yaw = new THREE.Euler().setFromQuaternion(this.head.quaternion, "YXZ").y;
    this.body.position.copy(this.head.position);
    this.body.quaternion.setFromAxisAngle(UP, yaw);
    this.body.scale.setScalar(this.size);

    [t.l, t.r].forEach((p, i) => {
      const hand = this.hands[i];
      hand.visible = !!p;
      if (p) {
        if (!hand.userData.seen) { follow(hand, p, 1); hand.userData.seen = true; }
        follow(hand, p, k);
        hand.scale.setScalar(this.size);
      } else {
        hand.userData.seen = false;
      }
    });

    this.tag.position.copy(this.head.position).y += 0.22 * this.size;
    this.tag.scale.set(0.4 * this.size, 0.1 * this.size, 1);
  }

  dispose() {
    this.group.removeFromParent();
    this.group.traverse((o) => {
      o.geometry?.dispose();
      o.material?.map?.dispose();
      o.material?.dispose();
    });
    this.audio?.disconnect?.();
  }
}

const UP = new THREE.Vector3(0, 1, 0);
const tmpP = new THREE.Vector3();
const tmpQ = new THREE.Quaternion();
function follow(obj, p, k) {
  obj.position.lerp(tmpP.set(p[0], p[1], p[2]), k);
  obj.quaternion.slerp(tmpQ.set(p[3], p[4], p[5], p[6]), k);
}
