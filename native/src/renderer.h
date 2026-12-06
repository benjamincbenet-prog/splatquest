#pragma once
#include <vulkan/vulkan.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "sorter.h"
#include "splat_scene.h"
#include "vmath.h"

// Everything drawn in one eye's view this frame, besides the splats.
struct Prim {
  Mat4 model;     // world (tracking) space
  float color[4];
  bool quad = false;  // textured panel quad instead of a cube
};

struct EyeView {
  Mat4 view;  // world -> eye
  Mat4 proj;
  VkRect2D rect;  // part of the target image to draw into
};

class Renderer {
 public:
  static constexpr int FRAMES = 2;
  static constexpr uint32_t PANEL_W = 1024, PANEL_H = 1024;
  static constexpr uint32_t MAX_DRAWN = 3'000'000;  // per-frame projected splats (both eyes)

  // The instance and device come from OpenXR (XR_KHR_vulkan_enable2) or from the standalone test.
  void init(VkInstance instance, VkPhysicalDevice phys, VkDevice device, uint32_t queueFamily, uint32_t queueIndex);
  void destroy();

  // colorFormat: format of the image views we render through. linearOutput: the target is
  // sRGB-encoded storage but we couldn't get a raw (UNORM) view, so shaders convert to linear.
  // fdm: optional fragment density maps (one per image, XR_FB_foveation_vulkan) for foveated rendering.
  void setTargets(int eye, const std::vector<VkImage>& images, VkFormat viewFormat, uint32_t w, uint32_t h,
                  bool linearOutput, const std::vector<VkImage>& fdm = {});
  void clearTarget(int eye);

  // Waits for the GPU and swaps in a new scene (null clears it).
  void setScene(std::shared_ptr<const SplatScene> scene, uint64_t generation);
  uint32_t maxSplats() const { return maxSplats_; }

  // RGBA8, PANEL_W x PANEL_H; uploaded with the next frame.
  void setPanelPixels(const std::vector<uint8_t>& rgba);

  // One frame: begin, project the splats for both eyes, draw each eye into its image, submit.
  void beginFrame(Sorter& sorter);
  void project(const EyeView eyes[2], const Mat4& sceneModel, float splatScale, float maxRadiusPx = 512.f);
  void drawEye(int eye, uint32_t imageIndex, const EyeView& v, const std::vector<Prim>& prims);
  void endFrame();

  uint32_t drawnSplats() const { return drawn_; }
  VkDevice device() const { return dev_; }
  VkQueue queue() const { return queue_; }

  // For the standalone test: copies image `index` of eye 0 to host memory as RGBA8.
  std::vector<uint8_t> readback(uint32_t index, uint32_t w, uint32_t h);

 private:
  struct Buffer {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void* map = nullptr;
    VkDeviceSize size = 0;
  };
  struct Target {
    std::vector<VkImage> images;
    std::vector<VkImageView> views;
    std::vector<VkFramebuffer> fbs;
    std::vector<VkImageView> fdmViews;
    bool fdm = false;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkRenderPass pass = VK_NULL_HANDLE;
    VkPipeline splatPipe = VK_NULL_HANDLE, cubePipe = VK_NULL_HANDLE, quadPipe = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
    bool linear = false;
  };
  struct Frame {
    VkCommandBuffer cmd;
    VkFence fence;
    Buffer ubo;
    Buffer order;
    Buffer projected;  // 2 * capacity records of 24 bytes
    VkDescriptorSet set;
    uint64_t sortVersion = 0;
    uint32_t count = 0;
  };

  Buffer makeBuffer(VkDeviceSize size, VkBufferUsageFlags usage);
  void freeBuffer(Buffer& b);
  uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags flags);
  VkShaderModule shader(const uint32_t* code, size_t bytes);
  void buildPipelines(Target& t);
  void writeDescriptors(Frame& f);

  VkInstance inst_ = VK_NULL_HANDLE;
  VkPhysicalDevice phys_ = VK_NULL_HANDLE;
  VkDevice dev_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;
  VkPhysicalDeviceMemoryProperties memProps_{};
  VkCommandPool pool_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
  VkPipelineLayout splatLayout_ = VK_NULL_HANDLE, primLayout_ = VK_NULL_HANDLE, compLayout_ = VK_NULL_HANDLE;
  VkPipeline projectPipe_ = VK_NULL_HANDLE;
  uint32_t capacity_ = 1;
  VkDescriptorPool descPool_ = VK_NULL_HANDLE;
  VkShaderModule splatVs_, splatFs_, primVs_, primFs_, projectCs_;
  Target targets_[2];
  Frame frames_[FRAMES];
  int cur_ = 0;
  uint64_t frameNo_ = 0;

  std::shared_ptr<const SplatScene> scene_;
  uint64_t sceneGen_ = 0;
  Buffer splats_;
  uint32_t maxSplats_ = 0;
  uint32_t drawn_ = 0;

  VkImage panelImg_ = VK_NULL_HANDLE;
  VkDeviceMemory panelMem_ = VK_NULL_HANDLE;
  VkImageView panelView_ = VK_NULL_HANDLE;
  VkSampler sampler_ = VK_NULL_HANDLE;
  Buffer panelStaging_;
  bool panelDirty_ = false, panelInit_ = false;
};
