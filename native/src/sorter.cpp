#include "sorter.h"

#include <algorithm>
#include <chrono>

namespace {
// Keep splats up to 95 degrees off the view direction: the result lags the head by a pass
// or two, so this leaves room for fast turns.
constexpr float COS_CULL = -0.087f;
constexpr float MIN_PX = 0.35f;
}  // namespace

Sorter::Sorter() : counts_(65536) { thread_ = std::thread([this] { run(); }); }

Sorter::~Sorter() {
  {
    std::lock_guard<std::mutex> l(mu_);
    quit_ = true;
  }
  cv_.notify_all();
  thread_.join();
}

void Sorter::setScene(std::shared_ptr<const SplatScene> scene, uint64_t generation) {
  std::lock_guard<std::mutex> l(mu_);
  scene_ = std::move(scene);
  generation_ = generation;
}

void Sorter::request(const View& v) {
  {
    std::lock_guard<std::mutex> l(mu_);
    view_ = v;
    hasRequest_ = true;
  }
  cv_.notify_one();
}

bool Sorter::consume(uint64_t& version, const std::function<void(const uint32_t*, uint32_t, uint64_t)>& fn) {
  std::lock_guard<std::mutex> l(mu_);
  if (ready_ < 0 || readyVersion_ == version) return false;
  version = readyVersion_;
  fn(out_[ready_].data(), uint32_t(out_[ready_].size()), readyGen_);
  return true;
}

void Sorter::run() {
  for (;;) {
    View v;
    std::shared_ptr<const SplatScene> scene;
    uint64_t gen;
    int slot;
    {
      std::unique_lock<std::mutex> l(mu_);
      cv_.wait(l, [&] { return quit_ || (hasRequest_ && scene_); });
      if (quit_) return;
      hasRequest_ = false;
      v = view_;
      scene = scene_;
      gen = generation_;
      slot = ready_ == 0 ? 1 : 0;
    }
    auto t0 = std::chrono::steady_clock::now();
    pass(*scene, v, out_[slot]);
    passMs_ = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::lock_guard<std::mutex> l(mu_);
    ready_ = slot;
    readyGen_ = gen;
    readyVersion_++;
    lastCount_ = uint32_t(out_[slot].size());
  }
}

void Sorter::pass(const SplatScene& s, const View& v, std::vector<uint32_t>& out) {
  const size_t n = s.splats.size();
  kept_.clear();
  dist_.clear();
  size_.clear();
  kept_.reserve(n);
  dist_.reserve(n);
  size_.reserve(n);
  const GpuSplat* sp = s.splats.data();
  const float* w = s.weight.data();
  float maxDist = 1e-3f;
  for (size_t i = 0; i < n; i++) {
    float dx = sp[i].x - v.eye.x, dy = sp[i].y - v.eye.y, dz = sp[i].z - v.eye.z;
    float d = std::sqrt(dx * dx + dy * dy + dz * dz) + 1e-6f;
    float along = dx * v.forward.x + dy * v.forward.y + dz * v.forward.z;
    if (along < COS_CULL * d && d > w[i]) continue;
    float px = w[i] / d * v.pxPerUnit;
    if (px < MIN_PX) continue;
    kept_.push_back(uint32_t(i));
    dist_.push_back(d);
    size_.push_back(px);
    maxDist = std::max(maxDist, d);
  }

  size_t m = kept_.size();
  if (m > v.budget) {
    // Keep the `budget` splats that cover the most screen.
    std::vector<uint32_t> order(m);
    for (size_t i = 0; i < m; i++) order[i] = uint32_t(i);
    std::nth_element(order.begin(), order.begin() + v.budget, order.end(),
                     [&](uint32_t a, uint32_t b) { return size_[a] > size_[b]; });
    order.resize(v.budget);
    std::vector<uint32_t> k2(v.budget);
    std::vector<float> d2(v.budget);
    for (size_t i = 0; i < v.budget; i++) {
      k2[i] = kept_[order[i]];
      d2[i] = dist_[order[i]];
    }
    kept_.swap(k2);
    dist_.swap(d2);
    m = v.budget;
  }

  // Counting sort on sqrt-scaled distance: more key resolution close to the viewer.
  keys_.resize(m);
  std::fill(counts_.begin(), counts_.end(), 0);
  float inv = 1.f / maxDist;
  for (size_t i = 0; i < m; i++) {
    uint16_t k = uint16_t(std::sqrt(std::min(dist_[i] * inv, 1.f)) * 65535.f);
    keys_[i] = k;
    counts_[k]++;
  }
  // Far to near: start offsets from the top key down.
  uint32_t sum = 0;
  for (int k = 65535; k >= 0; k--) {
    uint32_t c = counts_[k];
    counts_[k] = sum;
    sum += c;
  }
  out.resize(m);
  for (size_t i = 0; i < m; i++) out[counts_[keys_[i]]++] = kept_[i];
}
