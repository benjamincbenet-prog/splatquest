#include "ball.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

constexpr float GRAVITY = 9.81f;
constexpr float BOUNCE = 0.78f;       // restitution of a well-inflated ball
constexpr float SURFACE_FRICTION = 0.12f;

uint64_t cellKey(int x, int y, int z) {
  const int64_t o = 1 << 20;
  return (uint64_t(x + o) & 0x1fffff) << 42 | (uint64_t(y + o) & 0x1fffff) << 21 | (uint64_t(z + o) & 0x1fffff);
}

}  // namespace

namespace {

float halfToFloat(uint16_t h) {
  uint32_t sign = uint32_t(h & 0x8000) << 16, e = (h >> 10) & 0x1f, m = h & 0x3ff;
  if (e == 0) {
    float f = std::ldexp(float(m), -24);
    return sign ? -f : f;
  }
  uint32_t x = sign | ((e + 112) << 23) | (m << 13);
  float f;
  memcpy(&f, &x, 4);
  return f;
}

float snorm(uint32_t v) { return std::max(-1.f, float(int16_t(v & 0xffff)) / 32767.f); }

// A splat as a collider: center, orientation and 2-sigma extents (file coordinates).
struct Shape {
  Vec3 c;
  Quat q;
  float ext[3];
  float alpha;
};

Shape shapeOf(const GpuSplat& s) {
  Shape sh;
  sh.c = Vec3(s.x, s.y, s.z);
  sh.q = Quat(snorm(s.q01), snorm(s.q01 >> 16), snorm(s.q23), snorm(s.q23 >> 16)).normalized();
  sh.ext[0] = 2 * halfToFloat(uint16_t(s.s01));
  sh.ext[1] = 2 * halfToFloat(uint16_t(s.s01 >> 16));
  sh.ext[2] = 2 * halfToFloat(uint16_t(s.s2));
  sh.alpha = float(s.rgba >> 24) / 255.f;
  return sh;
}

constexpr float MAX_EXTENT = 1.5f;  // bigger splats are haze, not surfaces
constexpr float MIN_ALPHA = 0.45f;

}  // namespace

// Grid and collisions work in the file's own coordinates; the ball lives in scene
// coordinates (flipped files are turned 180 degrees about X).
Vec3 BallSim::toFile(Vec3 p) const { return flip_ ? Vec3(p.x, -p.y, -p.z) : p; }

void BallSim::setScene(std::shared_ptr<const SplatScene> scene, bool flip) {
  scene_ = std::move(scene);
  flip_ = flip;
  keys_.clear();
  idx_.clear();
  if (!scene_) return;
  // Each opaque splat goes into every cell its extent overlaps, so big flat wall splats
  // are found wherever the ball touches them.
  std::vector<std::pair<uint64_t, uint32_t>> cells;
  cells.reserve(scene_->splats.size());
  for (size_t i = 0; i < scene_->splats.size(); i++) {
    Shape sh = shapeOf(scene_->splats[i]);
    float r = std::max(sh.ext[0], std::max(sh.ext[1], sh.ext[2]));
    if (sh.alpha < MIN_ALPHA || r > MAX_EXTENT) continue;
    int x0 = int(std::floor((sh.c.x - r) / cell_)), x1 = int(std::floor((sh.c.x + r) / cell_));
    int y0 = int(std::floor((sh.c.y - r) / cell_)), y1 = int(std::floor((sh.c.y + r) / cell_));
    int z0 = int(std::floor((sh.c.z - r) / cell_)), z1 = int(std::floor((sh.c.z + r) / cell_));
    for (int x = x0; x <= x1; x++)
      for (int y = y0; y <= y1; y++)
        for (int z = z0; z <= z1; z++) cells.push_back({cellKey(x, y, z), uint32_t(i)});
  }
  std::sort(cells.begin(), cells.end());
  keys_.reserve(cells.size());
  idx_.reserve(cells.size());
  for (auto& [k, i] : cells) {
    keys_.push_back(k);
    idx_.push_back(i);
  }
}

void BallSim::collide(float floorY, float dt) {
  // Scan surfaces: each nearby splat is a flat disc (or a blob, if it's round) to push out of.
  if (!keys_.empty()) {
    Vec3 p = toFile(pos);
    int x0 = int(std::floor((p.x - RADIUS) / cell_)), x1 = int(std::floor((p.x + RADIUS) / cell_));
    int y0 = int(std::floor((p.y - RADIUS) / cell_)), y1 = int(std::floor((p.y + RADIUS) / cell_));
    int z0 = int(std::floor((p.z - RADIUS) / cell_)), z1 = int(std::floor((p.z + RADIUS) / cell_));
    Vec3 push(0, 0, 0);
    float weight = 0, deepest = 0;
    bool solid = false;
    uint32_t last = UINT32_MAX;
    for (int x = x0; x <= x1; x++)
      for (int y = y0; y <= y1; y++)
        for (int z = z0; z <= z1; z++) {
          uint64_t k = cellKey(x, y, z);
          auto it = std::lower_bound(keys_.begin(), keys_.end(), k);
          for (size_t j = size_t(it - keys_.begin()); j < keys_.size() && keys_[j] == k; j++) {
            if (idx_[j] == last) continue;
            last = idx_[j];
            Shape sh = shapeOf(scene_->splats[idx_[j]]);
            Vec3 d = p - sh.c;
            Vec3 l = sh.q.conj().rotate(d);
            float* lv = &l.x;
            int n = 0;
            for (int a = 1; a < 3; a++)
              if (sh.ext[a] < sh.ext[n]) n = a;
            float emax = std::max(sh.ext[0], std::max(sh.ext[1], sh.ext[2]));
            Vec3 normal;
            float pen;
            if (sh.ext[n] > 0.4f * emax) {  // roundish: a sphere
              float dist = length(d);
              pen = RADIUS + (sh.ext[0] + sh.ext[1] + sh.ext[2]) / 3 - dist;
              if (pen <= 0 || dist < 1e-6f) continue;
              normal = d * (1 / dist);
            } else {  // flat: a disc with the smallest axis as its normal
              int a = (n + 1) % 3, b = (n + 2) % 3;
              float fa = lv[a] / sh.ext[a], fb = lv[b] / sh.ext[b];
              if (fa * fa + fb * fb > 1) continue;
              pen = RADIUS + sh.ext[n] - std::fabs(lv[n]);
              if (pen <= 0) continue;
              Vec3 ln(0, 0, 0);
              (&ln.x)[n] = lv[n] >= 0 ? 1.f : -1.f;
              normal = sh.q.rotate(ln);
            }
            push += normal * (pen * sh.alpha);
            weight += sh.alpha;
            deepest = std::max(deepest, pen);
            if (emax >= 0.1f && sh.alpha > 0.7f) solid = true;
          }
        }
    // A real surface: one big opaque splat, or several smaller ones (not a lone floater).
    if ((solid || weight >= 2.f) && dot(push, push) > 1e-12f) {
      Vec3 n = normalize(push);
      if (flip_) n = Vec3(n.x, -n.y, -n.z);
      pos += n * std::min(deepest * 0.5f, RADIUS * 0.5f);  // resolve gradually: the cloud is noisy
      bounceOff(n, dt);
    }
  }
  // The shared floor.
  if (pos.y < floorY + RADIUS) {
    pos.y = floorY + RADIUS;
    bounceOff(Vec3(0, 1, 0), dt);
  }
}

void BallSim::bounceOff(Vec3 n, float dt) {
  float vn = dot(vel, n);
  if (vn >= 0) return;
  Vec3 vt = vel - n * vn;
  // Small bounces die out instead of jittering forever.
  float out = -vn > 0.4f ? -vn * BOUNCE : 0;
  vt = vt * std::max(0.f, 1 - SURFACE_FRICTION * 60 * dt);
  vel = vt + n * out;
  contact_ = true;
  // Rolling: spin to match the surface speed.
  spin = cross(n, vt) * (1 / RADIUS);
}

void BallSim::step(float dt, float floorY) {
  if (asleep || held) return;
  const int SUB = 4;  // substeps: a 12 m/s throw moves under a radius per substep at 72 Hz
  float h = dt / SUB;
  for (int i = 0; i < SUB; i++) {
    contact_ = false;
    vel.y -= GRAVITY * h;
    vel = vel * (1 - 0.05f * h);  // air drag
    pos += vel * h;
    collide(floorY, h);
    float w = length(spin);
    if (w > 1e-4f) rot = (Quat::axisAngle(spin * (1 / w), w * h) * rot).normalized();
    if (!contact_) spin = spin * (1 - 0.2f * h);
  }
  // Settle: still on something for a moment -> sleep (wakes on touch or network).
  if (contact_ && length(vel) < 0.06f) {
    stillTime_ += dt;
    if (stillTime_ > 1.f) {
      asleep = true;
      vel = spin = Vec3(0, 0, 0);
    }
  } else {
    stillTime_ = 0;
  }
}

void BallSim::wake() {
  asleep = false;
  stillTime_ = 0;
}

// ------------------------------------------------------------------ model

std::unique_ptr<AvatarModel> makeBasketballModel() {
  auto m = std::make_unique<AvatarModel>();
  m->name = "basketball";
  std::fill(std::begin(m->bones), std::end(m->bones), -1);
  m->nodes.push_back({});
  m->order.push_back(0);
  m->palette.push_back({0, Mat4::identity()});

  // Texture: pebbled orange with black seams (equator, a meridian circle, two side circles).
  AvatarModel::Image img;
  img.w = 512;
  img.h = 256;
  img.rgba.resize(size_t(img.w) * img.h * 4);
  uint32_t rng = 12345;
  for (uint32_t y = 0; y < img.h; y++)
    for (uint32_t x = 0; x < img.w; x++) {
      float lon = (float(x) + 0.5f) / float(img.w) * 6.2831853f, lat = ((float(y) + 0.5f) / float(img.h) - 0.5f) * 3.14159265f;
      Vec3 p(std::cos(lat) * std::cos(lon), std::sin(lat), std::cos(lat) * std::sin(lon));
      const float W = 0.022f;
      bool seam = std::fabs(p.y) < W || std::fabs(p.z) < W || std::fabs(std::fabs(p.x) - 0.72f) < W * 0.8f;
      rng = rng * 1664525u + 1013904223u;
      float grain = 0.9f + 0.1f * float(rng >> 24) / 255.f;
      uint8_t* d = &img.rgba[(size_t(y) * img.w + x) * 4];
      if (seam) {
        d[0] = 22; d[1] = 18; d[2] = 16;
      } else {
        d[0] = uint8_t(205 * grain); d[1] = uint8_t(88 * grain); d[2] = uint8_t(30 * grain);
      }
      d[3] = 255;
    }
  m->images.push_back(std::move(img));
  AvatarModel::Material mat;
  mat.image = 0;
  m->materials.push_back(mat);

  // Unit sphere (scaled to the ball radius by its joint matrix).
  const int SEG = 40, RING = 20;
  for (int r = 0; r <= RING; r++)
    for (int s = 0; s <= SEG; s++) {
      float v = float(r) / RING, u = float(s) / SEG;
      float lat = (v - 0.5f) * 3.14159265f, lon = u * 6.2831853f;
      Vec3 p(std::cos(lat) * std::cos(lon), std::sin(lat), std::cos(lat) * std::sin(lon));
      AvatarModel::Vertex vx{};
      vx.pos[0] = vx.nrm[0] = p.x;
      vx.pos[1] = vx.nrm[1] = p.y;
      vx.pos[2] = vx.nrm[2] = p.z;
      vx.uv[0] = u;
      vx.uv[1] = v;
      vx.weights[0] = 1;
      m->vertices.push_back(vx);
    }
  for (int r = 0; r < RING; r++)
    for (int s = 0; s < SEG; s++) {
      uint32_t a = uint32_t(r * (SEG + 1) + s), b = a + SEG + 1;
      for (uint32_t i : {a, b, a + 1, a + 1, b, b + 1}) m->indices.push_back(i);
    }
  m->prims.push_back({0, uint32_t(m->indices.size()), 0});
  m->up = Vec3(0, 1, 0);
  m->forward = Vec3(0, 0, 1);
  m->right = Vec3(-1, 0, 0);
  m->floorY = -1;
  m->topY = m->eyeY = m->headY = 1;
  return m;
}
