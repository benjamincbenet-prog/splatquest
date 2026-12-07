// The basketball: spawn, grab and throw with either grip, physics against the scan, and room
// sync (whoever last touched the ball runs its physics and sends its state at 20 Hz).
#include <cmath>
#include <cstring>

#include "app.h"
#include "log.h"

namespace {
constexpr uint32_t BALL_VERSION = 1;
constexpr uint32_t BALL_ACTIVE = 1, BALL_HELD = 2, BALL_ASLEEP = 4;
constexpr float GRAB_REACH = 0.25f;  // m from the grip to the ball's surface
constexpr float SEND_HZ = 20;
}  // namespace

void App::spawnBall() {
  if (!headValid_) return;
  if (!ballModel_) {
    ballModel_ = makeBasketballModel();
    ballHandle_ = renderer_.addAvatar(*ballModel_);
  }
  Vec3 fwd = headRot_.rotate({0, 0, -1});
  fwd.y = 0;
  Vec3 world = headPos_ + normalize(fwd) * 0.6f + Vec3(0, -0.3f, 0);
  double t0 = now();
  ball_.setScene(scene_, settings_.flip);
  LOGI("Basketball: collision grid in %.0f ms", (now() - t0) * 1000);
  ball_.pos = placeFrame().inverseTRS().point(world);
  ball_.vel = ball_.spin = Vec3(0, 0, 0);
  ball_.rot = Quat();
  ball_.held = false;
  ball_.wake();
  ballShown_ = ball_.pos;
  ballActive_ = ballMine_ = true;
  ballHeldRemote_ = false;
  sendBallState();
}

void App::removeBall(bool tell) {
  if (!ballActive_) return;
  ballActive_ = false;
  for (Hand& h : hands_) h.holdingBall = false;
  ballHand_ = -1;
  if (tell && roomClient_.active()) {
    std::vector<uint8_t> out(4 + 13 * 4 + 4, 0);
    memcpy(out.data(), &BALL_VERSION, 4);
    roomClient_.sendBall(out);  // flags 0: gone
  }
}

void App::sendBallState() {
  if (!roomClient_.active()) return;
  // u32 version, f32 pos[3] vel[3] rot[4] spin[3] (scene space), u32 flags
  std::vector<uint8_t> out(4 + 13 * 4 + 4);
  float f[13] = {ball_.pos.x, ball_.pos.y, ball_.pos.z, ball_.vel.x, ball_.vel.y, ball_.vel.z,
                 ball_.rot.x, ball_.rot.y, ball_.rot.z, ball_.rot.w, ball_.spin.x, ball_.spin.y, ball_.spin.z};
  uint32_t flags = BALL_ACTIVE | (ball_.held ? BALL_HELD : 0) | (ball_.asleep ? BALL_ASLEEP : 0);
  memcpy(out.data(), &BALL_VERSION, 4);
  memcpy(out.data() + 4, f, sizeof f);
  memcpy(out.data() + 4 + sizeof f, &flags, 4);
  roomClient_.sendBall(out);
}

void App::receiveBall(uint32_t, const std::vector<uint8_t>& data) {
  if (data.size() < 4 + 13 * 4 + 4) return;
  uint32_t ver, flags;
  memcpy(&ver, data.data(), 4);
  if (ver != BALL_VERSION) return;
  memcpy(&flags, data.data() + 4 + 13 * 4, 4);
  if (!(flags & BALL_ACTIVE)) {
    removeBall(false);
    return;
  }
  float f[13];
  memcpy(f, data.data() + 4, sizeof f);
  if (!ballModel_) {
    ballModel_ = makeBasketballModel();
    ballHandle_ = renderer_.addAvatar(*ballModel_);
  }
  if (!ballActive_) {
    ball_.setScene(scene_, settings_.flip);
    ballShown_ = Vec3(f[0], f[1], f[2]);
  }
  // Someone else touched it last: their state wins; we keep simulating between updates.
  ballActive_ = true;
  ballMine_ = false;
  for (Hand& h : hands_) h.holdingBall = false;
  ballHand_ = -1;
  ball_.pos = Vec3(f[0], f[1], f[2]);
  ball_.vel = Vec3(f[3], f[4], f[5]);
  ball_.rot = Quat(f[6], f[7], f[8], f[9]).normalized();
  ball_.spin = Vec3(f[10], f[11], f[12]);
  ballHeldRemote_ = flags & BALL_HELD;
  ball_.held = ballHeldRemote_;
  if (flags & BALL_ASLEEP) ball_.asleep = true;
  else ball_.wake();
}

void App::updateBall(float dt) {
  if (!ballActive_ || !scene_) return;
  Mat4 frame = placeFrame();
  Mat4 inv = frame.inverseTRS();
  Quat rinv = place_.rot.conj();
  double t = now();

  // Track the grips (scene space) for throw velocity; grab with a grip near the ball.
  for (int i = 0; i < 2; i++) {
    Hand& h = hands_[i];
    if (!h.gripValid) continue;
    Vec3 hp = inv.point(h.gripPos);
    h.history.push_back({t, hp});
    while (h.history.size() > 2 && t - h.history.front().first > 0.09) h.history.pop_front();
    if (h.squeezeDown && ballHand_ < 0 && !menuOpen_ &&
        length(hp - ball_.pos) < (BallSim::RADIUS + GRAB_REACH) / std::max(place_.scale, 1e-3f)) {
      ballHand_ = i;
      h.holdingBall = true;
      Quat hr = rinv * h.gripRot;
      ballGrabOffset_ = hr.conj().rotate(ball_.pos - hp);
      ballGrabRot_ = hr.conj() * ball_.rot;
      ball_.held = true;
      ball_.wake();
      ballMine_ = true;
      ballHeldRemote_ = false;
    }
  }

  if (ballHand_ >= 0) {
    Hand& h = hands_[ballHand_];
    Vec3 hp = inv.point(h.gripPos);
    Quat hr = rinv * h.gripRot;
    ball_.pos = hp + hr.rotate(ballGrabOffset_);
    ball_.rot = (hr * ballGrabRot_).normalized();
    if (h.squeeze < 0.35f || !h.gripValid) {
      // Throw: the hand's velocity over the last ~90 ms (a little boost feels right in VR).
      Vec3 v(0, 0, 0);
      if (h.history.size() >= 2) {
        auto& a = h.history.front();
        auto& b = h.history.back();
        if (b.first - a.first > 1e-3) v = (b.second - a.second) * float(1.0 / (b.first - a.first));
      }
      ball_.vel = v * 1.15f;
      ball_.spin = Vec3(0, 0, 0);
      ball_.held = false;
      h.holdingBall = false;
      ballHand_ = -1;
      ball_.wake();
      sendBallState();
    }
  }

  ball_.step(dt, sceneFloor());
  // Fell out of the scan (through a hole and past the floor plane's edge, or thrown away).
  if (ball_.pos.y < sceneFloor() - 20 || length(ball_.pos) > 500) {
    if (ballMine_) spawnBall();
  }

  if (ballMine_) {
    if (!ball_.asleep || ball_.held) {
      ballSettledSent_ = false;
      ballSendTimer_ -= dt;
      if (ballSendTimer_ <= 0) {
        ballSendTimer_ = 1 / SEND_HZ;
        sendBallState();
      }
    } else if (!ballSettledSent_) {
      ballSettledSent_ = true;  // settled: one final state, then quiet
      sendBallState();
    }
  }

  // Display smoothing hides network corrections; held-by-me is exact.
  float k = ballHand_ >= 0 ? 1.f : 1 - std::exp(-25 * dt);
  ballShown_ = ballShown_ + (ball_.pos - ballShown_) * k;
}

void App::ballDrawables(std::vector<AvatarDraw>& draws) {
  if (!ballActive_ || !ballHandle_) return;
  ballJoints_[0] = placeFrame() * Mat4::trs(ballShown_, ball_.rot, BallSim::RADIUS);
  draws.push_back({ballHandle_, &ballJoints_, {1, 1, 1, 1}});
}
