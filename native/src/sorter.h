#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "splat_scene.h"

// Background thread that picks which splats to draw and orders them back to front.
//
// Each pass: drop splats behind the viewer and those smaller than a fraction of a pixel,
// keep the `budget` largest on screen if there are more, then counting-sort the rest by
// distance (16-bit keys, finer near the viewer). Positions are in the scene's own space,
// so the main thread only has to send the eye position and direction in that space.
class Sorter {
 public:
  struct View {
    Vec3 eye, forward;     // scene space
    float pxPerUnit = 1000;  // pixels per radian, roughly
    uint32_t budget = 1'000'000;
  };

  Sorter();
  ~Sorter();

  void setScene(std::shared_ptr<const SplatScene> scene, uint64_t generation);
  void request(const View& v);

  // Calls fn(indices, count, generation) with the newest result, under the lock, if it is
  // newer than `version`; updates `version`. Returns true if fn was called.
  bool consume(uint64_t& version, const std::function<void(const uint32_t*, uint32_t, uint64_t)>& fn);

  float lastPassMs() const { return passMs_; }
  uint32_t lastCount() const { return lastCount_; }

 private:
  void run();
  void pass(const SplatScene& s, const View& v, std::vector<uint32_t>& out);

  std::mutex mu_;
  std::condition_variable cv_;
  std::thread thread_;
  bool quit_ = false;
  bool hasRequest_ = false;
  View view_;
  std::shared_ptr<const SplatScene> scene_;
  uint64_t generation_ = 0;

  std::vector<uint32_t> out_[2];
  int ready_ = -1;
  uint64_t readyGen_ = 0, readyVersion_ = 0;

  // scratch
  std::vector<uint32_t> kept_;
  std::vector<float> dist_;
  std::vector<float> size_;
  std::vector<uint16_t> keys_;
  std::vector<uint32_t> counts_;
  std::atomic<float> passMs_{0};
  std::atomic<uint32_t> lastCount_{0};
};
