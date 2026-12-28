#include "accessories.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

const char* kSlotNames[SLOT_COUNT] = {"Head", "Face", "Neck", "Back", "Left hand", "Right hand"};

namespace {

constexpr float PI = 3.14159265f;
// Largest dimension an item gets when the file's units are clearly not meters.
const float kSlotSize[SLOT_COUNT] = {0.30f, 0.16f, 0.30f, 0.45f, 0.35f, 0.35f};

struct Builder {
  std::unique_ptr<AvatarModel> m = std::make_unique<AvatarModel>();

  void material(float r, float g, float b) {
    finishPrim();
    AvatarModel::Material mat;
    mat.color[0] = r;
    mat.color[1] = g;
    mat.color[2] = b;
    m->materials.push_back(mat);
  }
  void finishPrim() {
    uint32_t first = m->prims.empty() ? 0 : m->prims.back().firstIndex + m->prims.back().indexCount;
    if (m->indices.size() > first)
      m->prims.push_back({first, uint32_t(m->indices.size()) - first, int(m->materials.size()) - 1});
  }
  uint32_t vertex(Vec3 p, Vec3 n) {
    AvatarModel::Vertex v{};
    v.pos[0] = p.x; v.pos[1] = p.y; v.pos[2] = p.z;
    v.nrm[0] = n.x; v.nrm[1] = n.y; v.nrm[2] = n.z;
    v.weights[0] = 1;
    m->vertices.push_back(v);
    return uint32_t(m->vertices.size() - 1);
  }
  // Surface of revolution about Y through (radius, height) points; each segment is flat shaded.
  void lathe(const std::vector<std::pair<float, float>>& prof) {
    const int SEG = 36;
    for (size_t k = 0; k + 1 < prof.size(); k++) {
      auto [r0, y0] = prof[k];
      auto [r1, y1] = prof[k + 1];
      Vec3 n2 = normalize(Vec3(y1 - y0, r0 - r1, 0));
      uint32_t base = uint32_t(m->vertices.size());
      for (int s = 0; s <= SEG; s++) {
        float a = float(s) / SEG * 2 * PI, c = std::cos(a), sn = std::sin(a);
        Vec3 n(n2.x * c, n2.y, n2.x * sn);
        vertex({r0 * c, y0, r0 * sn}, n);
        vertex({r1 * c, y1, r1 * sn}, n);
      }
      for (uint32_t s = 0; s < uint32_t(SEG); s++) {
        uint32_t i = base + s * 2;
        for (uint32_t x : {i, i + 1, i + 2, i + 2, i + 1, i + 3}) m->indices.push_back(x);
      }
    }
  }
  void box(Vec3 c, Vec3 size) {
    const Vec3 N[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (Vec3 n : N) {
      Vec3 u = std::fabs(n.x) > 0.5f ? Vec3(0, 1, 0) : Vec3(1, 0, 0), v = cross(n, u);
      uint32_t b = uint32_t(m->vertices.size());
      for (int i = 0; i < 4; i++) {
        Vec3 p = n * 0.5f + u * (i & 1 ? 0.5f : -0.5f) + v * (i & 2 ? 0.5f : -0.5f);
        vertex(c + Vec3(p.x * size.x, p.y * size.y, p.z * size.z), n);
      }
      for (uint32_t i : {0u, 1u, 2u, 2u, 1u, 3u}) m->indices.push_back(b + i);
    }
  }
  std::unique_ptr<AvatarModel> done(const std::string& name) {
    finishPrim();
    m->name = name;
    std::fill(std::begin(m->bones), std::end(m->bones), -1);
    m->nodes.push_back({});
    m->order.push_back(0);
    m->palette.push_back({0, Mat4::identity()});
    m->restJoints.push_back(Mat4::identity());
    m->boundsMin = Vec3(1e9f, 1e9f, 1e9f);
    m->boundsMax = -m->boundsMin;
    for (const auto& v : m->vertices) {
      m->boundsMin = Vec3(std::min(m->boundsMin.x, v.pos[0]), std::min(m->boundsMin.y, v.pos[1]), std::min(m->boundsMin.z, v.pos[2]));
      m->boundsMax = Vec3(std::max(m->boundsMax.x, v.pos[0]), std::max(m->boundsMax.y, v.pos[1]), std::max(m->boundsMax.z, v.pos[2]));
    }
    return std::move(m);
  }
};

}  // namespace

const std::vector<std::string>& builtinAccessories() {
  static const std::vector<std::string> ids = {"builtin-top-hat", "builtin-party-hat", "builtin-sunglasses"};
  return ids;
}

std::unique_ptr<AvatarModel> makeBuiltinAccessory(const std::string& id) {
  Builder b;
  if (id == "builtin-top-hat") {
    b.material(0.09f, 0.09f, 0.11f);
    b.lathe({{0.0f, 0.004f}, {0.155f, 0.004f}, {0.155f, 0.010f}, {0.096f, 0.010f}, {0.102f, 0.165f}, {0.0f, 0.165f}});
    b.material(0.72f, 0.12f, 0.14f);
    b.lathe({{0.098f, 0.011f}, {0.100f, 0.042f}});
    return b.done("Top hat");
  }
  if (id == "builtin-party-hat") {
    const float H = 0.19f, R = 0.075f;
    const float col[2][3] = {{0.95f, 0.30f, 0.55f}, {1.0f, 0.85f, 0.25f}};
    for (int i = 0; i < 6; i++) {
      float a = float(i) / 6, c = float(i + 1) / 6;
      b.material(col[i & 1][0], col[i & 1][1], col[i & 1][2]);
      b.lathe({{R * (1 - a), H * a}, {R * (1 - c), H * c}});
    }
    b.material(0.35f, 0.75f, 1.0f);
    std::vector<std::pair<float, float>> ball;
    for (int i = 0; i <= 8; i++) {
      float t = (float(i) / 8 - 0.5f) * PI;
      ball.push_back({0.02f * std::cos(t), H + 0.02f * std::sin(t)});
    }
    b.lathe(ball);
    return b.done("Party hat");
  }
  if (id == "builtin-sunglasses") {
    b.material(0.05f, 0.05f, 0.07f);
    for (float s : {-1.f, 1.f}) {
      b.box({s * 0.035f, 0, 0}, {0.058f, 0.040f, 0.006f});
      b.box({s * 0.070f, 0.012f, -0.055f}, {0.004f, 0.007f, 0.116f});
    }
    b.material(0.85f, 0.65f, 0.2f);
    b.box({0, 0.010f, 0}, {0.146f, 0.005f, 0.008f});
    return b.done("Sunglasses");
  }
  return nullptr;
}

int defaultSlot(const std::string& name) {
  std::string n;
  for (char c : name) n += char(tolower(static_cast<unsigned char>(c)));
  auto has = [&](std::initializer_list<const char*> words) {
    return std::any_of(words.begin(), words.end(), [&](const char* w) { return n.find(w) != std::string::npos; });
  };
  if (has({"glass", "goggle", "mask", "visor", "monocle", "mustache", "moustache", "beard"})) return SLOT_FACE;
  if (has({"scarf", "tie", "necklace", "collar", "pendant"})) return SLOT_NECK;
  if (has({"backpack", "wing", "cape", "jetpack", "quiver"})) return SLOT_BACK;
  if (has({"sword", "wand", "staff", "shield", "torch", "mug", "cup", "guitar", "umbrella"})) return SLOT_RIGHT_HAND;
  return SLOT_HEAD;
}

std::string wearFit(const WearItem& w) {
  char b[96];
  snprintf(b, sizeof b, "%d,%.3f,%.3f,%.3f,%d", w.slot, w.scale, w.up, w.fwd, w.turn);
  return b;
}

bool parseWearFit(const std::string& text, WearItem& w) {
  int slot, turn;
  float s, u, f;
  if (sscanf(text.c_str(), "%d,%f,%f,%f,%d", &slot, &s, &u, &f, &turn) != 5) return false;
  if (slot < 0 || slot >= SLOT_COUNT || !std::isfinite(s) || !std::isfinite(u) || !std::isfinite(f)) return false;
  w.slot = slot;
  w.scale = std::clamp(s, 0.1f, 8.f);
  w.up = std::clamp(u, -1.f, 1.f);
  w.fwd = std::clamp(f, -1.f, 1.f);
  w.turn = (turn % 360 + 360) % 360;
  return true;
}

std::string encodeWear(const std::vector<WearItem>& items) {
  std::string out;
  for (const WearItem& w : items)
    if (!w.hash.empty()) out += (out.empty() ? "" : ";") + w.hash + "," + wearFit(w);
  return out;
}

std::vector<WearItem> decodeWear(const std::string& text) {
  std::vector<WearItem> out;
  for (size_t p = 0; p < text.size() && out.size() < MAX_WORN;) {
    size_t end = std::min(text.find(';', p), text.size());
    std::string part = text.substr(p, end - p);
    p = end + 1;
    size_t comma = part.find(',');
    if (comma == std::string::npos) continue;
    WearItem w;
    w.hash = part.substr(0, comma);
    // It becomes part of a URL: only hashes and built-in names.
    bool ok = !w.hash.empty() && w.hash.size() <= 40 &&
              std::all_of(w.hash.begin(), w.hash.end(), [](unsigned char c) { return isalnum(c) || c == '-'; });
    if (ok && parseWearFit(part.substr(comma + 1), w)) out.push_back(w);
  }
  return out;
}

Mat4 wearMatrix(const AvatarModel& m, const WearItem& w, const Mat4& attach) {
  Vec3 lo = m.boundsMin, hi = m.boundsMax, size = hi - lo, c = (lo + hi) * 0.5f;
  float largest = std::max({size.x, size.y, size.z, 1e-6f});
  float s = w.scale * (largest >= 0.04f && largest <= 1.2f ? 1.f : kSlotSize[w.slot] / largest);
  Vec3 anchor = c, off(0, w.up, -w.fwd);
  Quat pre;
  switch (w.slot) {
    case SLOT_HEAD: anchor.y = lo.y; off.y -= 0.02f; break;  // sits down over the hair a little
    case SLOT_FACE: anchor.z = hi.z; off.y -= 0.018f; off.z -= 0.012f; break;
    case SLOT_BACK: off.z += size.z * 0.5f * s; break;
    case SLOT_LEFT_HAND:
    case SLOT_RIGHT_HAND:
      anchor.y = lo.y + 0.15f * size.y;                 // held near the bottom
      pre = Quat::axisAngle({1, 0, 0}, -PI / 2);        // up the fist: grip -Z
      break;
    default: break;
  }
  // glTF models face +Z, bodies face -Z.
  Quat face = Quat::axisAngle({0, 1, 0}, PI + float(w.turn) * PI / 180);
  return attach * Mat4::trs({0, 0, 0}, pre, 1) * Mat4::trs(off, face, s) * Mat4::trs(-anchor, Quat(), 1);
}

Mat4 simpleAttach(const BodyInput& in, int slot) {
  float s = in.worldScale;
  Quat yaw = Quat::axisAngle({0, 1, 0}, yawOf(in.headRot));
  switch (slot) {
    case SLOT_HEAD: return Mat4::trs(in.headPos + in.headRot.rotate(Vec3(0, 0.12f, 0) * s), in.headRot, s);
    case SLOT_FACE: return Mat4::trs(in.headPos + in.headRot.rotate(Vec3(0, 0.01f, -0.11f) * s), in.headRot, s);
    case SLOT_NECK: return Mat4::trs(in.headPos + Vec3(0, -0.17f * s, 0), yaw, s);
    case SLOT_BACK: return Mat4::trs(in.headPos + yaw.rotate(Vec3(0, -0.45f, 0.09f) * s), yaw, s);
    case SLOT_LEFT_HAND: return Mat4::trs(in.leftPos, in.leftRot, s);
    default: return Mat4::trs(in.rightPos, in.rightRot, s);
  }
}
