#pragma once
#include <cstdint>
#include <memory>
#include <vector>

#include "avatar_model.h"
#include "splat_scene.h"
#include "vmath.h"

// Basketball physics in scene coordinates (the frame poses are shared in, Y up, metric for
// real scans). The scan itself is the collider: opaque splat centers are bucketed in a grid,
// and the ball is pushed out of whatever surface those points form around it. The shared
// floor is an extra plane, so the ball can't fall through gaps in the scan.
class BallSim {
 public:
  static constexpr float RADIUS = 0.12f;  // m (size 7 ball)

  // Indexes the scene's opaque splats (flip: the file is Y-down). Null clears.
  void setScene(std::shared_ptr<const SplatScene> scene, bool flip);
  // Advances the free ball; no-op while held or asleep.
  void step(float dt, float floorY);
  void wake();

  Vec3 pos, vel;
  Quat rot;
  Vec3 spin;  // angular velocity, rad/s
  bool asleep = false, held = false;

 private:
  Vec3 toFile(Vec3 p) const;
  void collide(float floorY, float dt);
  void bounceOff(Vec3 n, float dt);

  std::shared_ptr<const SplatScene> scene_;
  bool flip_ = false;
  std::vector<uint64_t> keys_;  // grid: sorted cell keys, with the splat index alongside
  std::vector<uint32_t> idx_;
  float cell_ = 0.3f;
  float stillTime_ = 0;
  bool contact_ = false;
};

// A procedurally built basketball model (orange, pebbled, black seams) for the renderer.
std::unique_ptr<AvatarModel> makeBasketballModel();
