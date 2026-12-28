// The mirror (stands in the scan, moved by gripping it) and the things avatars wear.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "app.h"
#include "log.h"

namespace {
constexpr float MIRROR_W = 1.1f, MIRROR_H = 1.9f, MIRROR_FRAME = 0.035f;  // meters
constexpr float MIRROR_REACH = 0.18f;  // m from the grip to the mirror to grab it
// Fields of an accessory's menu rows.
enum { F_WEAR, F_SIZE, F_UP, F_FWD, F_TURN, FIELDS = 8 };
}  // namespace

// ------------------------------------------------------------------ mirror

void App::spawnMirror() {
  if (!headValid_) return;
  Quat yaw = Quat::axisAngle({0, 1, 0}, yawOf(headRot_));
  // On the floor under us, 1.5 m ahead, facing back (its normal is +Z).
  float floorY = commonFloorY(headPos_, settings_.eyeHeight, 1, 0);
  Vec3 world = headPos_ + yaw.rotate({0, 0, -1.5f});
  world.y = floorY + MIRROR_H / 2 + 0.08f;
  mirrorPos_ = placeFrame().inverseTRS().point(world);
  mirrorRot_ = (place_.rot.conj() * yaw).normalized();
  mirrorScale_ = 1 / std::max(place_.scale, 1e-4f);
  mirrorActive_ = true;
  mirrorHand_ = -1;
}

void App::updateMirror() {
  for (Hand& h : hands_) h.holdingMirror = false;
  if (!mirrorActive_) return;
  Mat4 frame = placeFrame();
  float s = mirrorScale_ * place_.scale;
  Vec3 center = frame.point(mirrorPos_);
  Quat rot = (place_.rot * mirrorRot_).normalized();
  if (mirrorHand_ < 0 && !menuOpen_) {
    for (int i = 0; i < 2; i++) {
      Hand& h = hands_[i];
      if (!h.squeezeDown || !h.gripValid || h.holdingBall) continue;
      Vec3 l = rot.conj().rotate(h.gripPos - center);
      Vec3 out(std::max(0.f, std::fabs(l.x) - MIRROR_W / 2 * s), std::max(0.f, std::fabs(l.y) - MIRROR_H / 2 * s), l.z);
      if (length(out) > MIRROR_REACH) continue;
      mirrorHand_ = i;
      mirrorGrabYaw_ = yawOf(rot) - yawOf(h.gripRot);
      mirrorGrabOffset_ = Quat::axisAngle({0, 1, 0}, -yawOf(h.gripRot)).rotate(center - h.gripPos);
      break;
    }
  }
  if (mirrorHand_ < 0) return;
  Hand& h = hands_[mirrorHand_];
  if (h.squeeze < 0.35f || !h.gripValid) {
    mirrorHand_ = -1;
    return;
  }
  // Follows the hand, always upright.
  h.holdingMirror = true;
  float yaw = yawOf(h.gripRot);
  mirrorPos_ = frame.inverseTRS().point(h.gripPos + Quat::axisAngle({0, 1, 0}, yaw).rotate(mirrorGrabOffset_));
  mirrorRot_ = (place_.rot.conj() * Quat::axisAngle({0, 1, 0}, yaw + mirrorGrabYaw_)).normalized();
}

bool App::mirrorDrawable(MirrorDraw& out, std::vector<Prim>& prims) const {
  if (!mirrorActive_) return false;
  float s = mirrorScale_ * place_.scale, w = MIRROR_W * s, h = MIRROR_H * s, f = MIRROR_FRAME * s;
  out.center = placeFrame().point(mirrorPos_);
  Quat rot = (place_.rot * mirrorRot_).normalized();
  out.normal = rot.rotate({0, 0, 1});
  out.model = Mat4::trs3(out.center, rot, Vec3(w, h, 1));
  const Vec3 bars[4][2] = {{{-(w + f) / 2, 0, 0}, {f, h + 2 * f, f}}, {{(w + f) / 2, 0, 0}, {f, h + 2 * f, f}},
                           {{0, (h + f) / 2, 0}, {w, f, f}}, {{0, -(h + f) / 2, 0}, {w, f, f}}};
  for (auto& b : bars) {
    Prim p;
    p.model = Mat4::trs3(out.center + rot.rotate(b[0]), rot, b[1]);
    const float wood[4] = {0.45f, 0.31f, 0.20f, 1}, held[4] = {0.42f, 0.66f, 1.f, 1};
    memcpy(p.color, mirrorHand_ >= 0 ? held : wood, sizeof wood);
    p.visible = SEE_DIRECT;
    prims.push_back(p);
  }
  return true;
}

// ------------------------------------------------------------------ accessories

// Draws worn items; for ourselves, things around our own head only show in mirrors.
void App::wearDrawables(const std::vector<WearItem>& items, const AvatarPose* pose, const BodyInput& in, bool self,
                        std::vector<AvatarDraw>& draws) {
  for (const WearItem& w : items) {
    auto it = avatarCache_.find(w.hash);
    if (w.hash.empty() || it == avatarCache_.end()) continue;
    if (!pose && ((w.slot == SLOT_LEFT_HAND && !in.leftValid) || (w.slot == SLOT_RIGHT_HAND && !in.rightValid))) continue;
    const AvatarModel& m = *it->second.model;
    Mat4 base = wearMatrix(m, w, pose ? pose->attach(w.slot) : simpleAttach(in, w.slot));
    wearJoints_.emplace_back();
    std::vector<Mat4>& joints = wearJoints_.back();
    joints.reserve(m.restJoints.size());
    for (const Mat4& r : m.restJoints) joints.push_back(base * r);
    AvatarDraw d{it->second.handle, &joints};
    bool inHand = w.slot == SLOT_LEFT_HAND || w.slot == SLOT_RIGHT_HAND;
    bool onBody = w.slot == SLOT_BACK && selfPose_ && settings_.showBody;
    if (self && !inHand && !onBody) d.visible = SEE_MIRROR;
    draws.push_back(d);
  }
}

void App::loadWorn() {
  for (const WearItem& w : settings_.wear) loadWornItem(w.location, true);
}

void App::loadWornItem(const std::string& location, bool quiet) {
  auto adopt = [this, location](const std::string& hash) {
    for (WearItem& w : settings_.wear)
      if (w.location == location) w.hash = hash;
    if (roomClient_.active()) roomClient_.sendProfile(profileText());
  };
  if (location.rfind("builtin-", 0) == 0) {
    ensureAvatar(location);
    if (avatarCache_.count(location)) adopt(location);
    return;
  }
  loadModel(location, [this, location, quiet, adopt](const std::string& hash, const std::string& note) {
    adopt(hash);
    if (!quiet) message_ = "Wearing " + displayName(location) + note;
    buildRows();
    panelTimer_ = 0;
  });
}

// Built-ins, files on this headset and the server's, plus anything worn that isn't listed right now.
std::vector<std::string> App::accessoryList() const {
  std::vector<std::string> all = builtinAccessories();
  all.insert(all.end(), accessoryFiles_.begin(), accessoryFiles_.end());
  for (const WearItem& w : settings_.wear)
    if (std::find(all.begin(), all.end(), w.location) == all.end()) all.push_back(w.location);
  return all;
}

void App::addAccessoryRows(const std::function<void(const std::string&, const std::string&, int, bool)>& add) {
  add("Accessories (trigger: on/off, stick: adjust)", "", ROW_T_NONE, true);
  accessoryRows_ = accessoryList();
  for (size_t i = 0; i < accessoryRows_.size(); i++) {
    const std::string& loc = accessoryRows_[i];
    const WearItem* w = nullptr;
    for (const WearItem& x : settings_.wear)
      if (x.location == loc) w = &x;
    int id = ROW_A0 - int(i) * FIELDS;
    std::string where = !w ? "Off" : kSlotNames[w->slot];
    if (w && w->hash.empty()) where += " (not loaded)";
    add((loc.rfind("http://", 0) == 0 ? "[PC] " : "") + displayName(loc), where, id - F_WEAR, false);
    if (!w) continue;
    char b[32];
    snprintf(b, sizeof b, "%d%%", int(std::lround(w->scale * 100)));
    add("    Size", b, id - F_SIZE, false);
    snprintf(b, sizeof b, "%+.1f cm", w->up * 100);
    add("    Up / down", b, id - F_UP, false);
    snprintf(b, sizeof b, "%+.1f cm", w->fwd * 100);
    add("    Forward / back", b, id - F_FWD, false);
    add("    Turn", std::to_string(w->turn) + " deg", id - F_TURN, false);
  }
}

// `stick`: from the stick (dir = left/right) rather than a press.
bool App::activateAccessoryRow(int a, int dir, bool stick) {
  if (a > ROW_A0) return false;
  size_t i = size_t(ROW_A0 - a) / FIELDS;
  int field = (ROW_A0 - a) % FIELDS;
  if (i >= accessoryRows_.size()) return true;
  const std::string loc = accessoryRows_[i];
  auto it = std::find_if(settings_.wear.begin(), settings_.wear.end(), [&](const WearItem& w) { return w.location == loc; });
  if (it == settings_.wear.end()) {
    if (settings_.wear.size() >= MAX_WORN) {
      message_ = "That's the most you can wear at once; take something off first.";
      return true;
    }
    WearItem w;
    w.location = loc;
    w.slot = defaultSlot(displayName(loc));
    settings_.wear.push_back(w);
    loadWornItem(loc, false);
  } else if (field == F_WEAR && !stick) {
    settings_.wear.erase(it);
  } else {
    switch (field) {
      case F_WEAR: it->slot = (it->slot + SLOT_COUNT + dir) % SLOT_COUNT; break;
      case F_SIZE: it->scale = std::clamp(it->scale * (dir > 0 ? 1.1f : 1 / 1.1f), 0.1f, 8.f); break;
      case F_UP: it->up = std::clamp(it->up + dir * 0.01f, -1.f, 1.f); break;
      case F_FWD: it->fwd = std::clamp(it->fwd + dir * 0.01f, -1.f, 1.f); break;
      case F_TURN: it->turn = (it->turn + 360 + dir * 15) % 360; break;
      default: break;
    }
  }
  if (roomClient_.active()) roomClient_.sendProfile(profileText());
  settings_.save(hooks_.settingsPath);
  buildRows();
  return true;
}
