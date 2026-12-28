#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "vmath.h"

// 32 bytes per splat, read by the vertex shader as a storage buffer (std430).
struct GpuSplat {
  float x, y, z;
  uint32_t rgba;  // unorm8x4: base color (SH band 0) + opacity
  uint32_t q01;   // snorm16x2: rotation quaternion x, y
  uint32_t q23;   // snorm16x2: z, w
  uint32_t s01;   // half2: scale x, y (linear, not log)
  uint32_t s2;    // half2: scale z, unused
};
static_assert(sizeof(GpuSplat) == 32, "GpuSplat must match the shader layout");

struct SceneStats {
  Vec3 lo, hi;           // 5th / 95th percentile of centers, file coordinates
  float floorUp = 0;     // floor height if the file is Y-up
  float floorFlipped = 0;  // floor height after flipping (rotating 180 degrees about X), for Y-down files
};

struct SplatScene {
  std::string name;
  std::vector<GpuSplat> splats;
  std::vector<float> weight;  // 3-sigma radius * opacity, used by the sorter to cull and budget
  SceneStats stats;
  uint64_t bytes = 0;
};

// Byte stream the loaders read from: a local file, an HTTP response, or gzip on top of either.
class ByteSource {
 public:
  virtual ~ByteSource() = default;
  // Reads up to n bytes; returns 0 at end of stream. Throws on error.
  virtual size_t read(void* dst, size_t n) = 0;
  virtual uint64_t size() const { return 0; }  // 0 if unknown
  void readExact(void* dst, size_t n);
};

std::unique_ptr<ByteSource> openFile(const std::string& path);
std::unique_ptr<ByteSource> openHttp(const std::string& url, const std::atomic<bool>* cancel = nullptr);
std::unique_ptr<ByteSource> openGzip(std::unique_ptr<ByteSource> inner);

struct LoadProgress {
  std::atomic<uint64_t> bytesRead{0};
  std::atomic<uint64_t> bytesTotal{0};
  std::atomic<bool> cancel{false};
};

// Loads .ply (binary 3DGS), .spz or .splat, chosen by the name's extension. Throws std::runtime_error.
std::unique_ptr<SplatScene> loadScene(const std::string& name, std::unique_ptr<ByteSource> src, LoadProgress& progress);

// Fills scene.stats from the splat centers.
void computeStats(SplatScene& scene);

// Nearest reasonably opaque splat along a world-space ray (model: scene -> world), as a world point.
bool raycastSplats(const SplatScene& scene, const Mat4& model, Vec3 origin, Vec3 dir, Vec3& hit);

// Simple HTTP GET of a small body (for the serve.py library index).
std::string httpGetText(const std::string& url);
