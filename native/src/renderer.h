#pragma once
#include <vulkan/vulkan.h>

#include <cstdint>
#include <map>
#include <memory>
#include <vector>

#include "avatar_model.h"
#include "sorter.h"
#include "splat_scene.h"
#include "vmath.h"

// Who sees a thing: you directly, you in a mirror, or both.
enum Visible : uint8_t { SEE_DIRECT = 1, SEE_MIRROR = 2, SEE_BOTH = 3 };

// Everything drawn in one eye's view this frame, besides the splats and avatars.
struct Prim {
  Mat4 model;     // world (tracking) space
  float color[4];
  bool quad = false;  // textured quad instead of a cube (drawn on top, no depth test)
  int texture = 0;    // quads: 0 = menu panel, 1 = name-tag atlas
  float uv[4] = {0, 0, 1, 1};  // quads: u0 v0 u1 v1
  uint8_t visible = SEE_BOTH;  // quads never show in mirrors
};

struct EyeView {
  Mat4 view;  // world -> eye
  Mat4 proj;
  VkRect2D rect;  // part of the target image to draw into
};

// One avatar to draw this frame: a model added with addAvatar() and its joint matrices.
struct AvatarDraw {
  int handle;
  const std::vector<Mat4>* joints;
  float tint[4] = {1, 1, 1, 1};
  uint8_t visible = SEE_BOTH;
};

// A flat mirror. It reflects avatars and objects but not the splats: those would need their own
// sort and projection pass per eye, which the headsets can't afford.
struct MirrorDraw {
  Mat4 model;           // unit quad (xy, facing +z) -> world
  Vec3 center, normal;  // world
};

class Renderer {
 public:
  static constexpr int FRAMES = 2;
  static constexpr uint32_t PANEL_W = 1024, PANEL_H = 1024;
  static constexpr uint32_t LABEL_W = 1024, LABEL_H = 512;
  static constexpr uint32_t MAX_DRAWN = 3'000'000;  // per-frame projected splats (both eyes)
  static constexpr uint32_t MAX_JOINTS = 16384;     // per frame, all avatars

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

  // RGBA8 images uploaded with the next frame: the menu (PANEL_W x PANEL_H) and the name tags
  // (LABEL_W x LABEL_H).
  void setPanelPixels(const std::vector<uint8_t>& rgba) { setDynamic(0, rgba); }
  void setLabelPixels(const std::vector<uint8_t>& rgba) { setDynamic(1, rgba); }

  // Avatar models: uploaded once (waits for the GPU), referenced by handle.
  int addAvatar(const AvatarModel& model);
  void removeAvatar(int handle);

  // One frame: begin, set avatars, project the splats for both eyes, draw each eye, submit.
  void beginFrame(Sorter& sorter);
  void setAvatarDraws(const std::vector<AvatarDraw>& draws);
  void project(const EyeView eyes[2], const Mat4& sceneModel, float splatScale, float maxRadiusPx = 512.f);
  void drawEye(int eye, uint32_t imageIndex, const EyeView& v, const std::vector<Prim>& prims,
               const MirrorDraw* mirror = nullptr);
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
  struct Texture {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
  };
  struct Dynamic {  // CPU-drawn texture, re-uploaded when it changes
    Texture tex;
    Buffer staging;
    uint32_t w = 0, h = 0;
    bool dirty = true, init = false;
  };
  struct Target {
    std::vector<VkImage> images;
    std::vector<VkImageView> views;
    std::vector<VkFramebuffer> fbs;
    std::vector<VkImageView> fdmViews;
    std::vector<Texture> depth;  // one per image
    bool fdm = false;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkRenderPass pass = VK_NULL_HANDLE;
    VkPipeline splatPipe = VK_NULL_HANDLE, cubePipe = VK_NULL_HANDLE, quadPipe = VK_NULL_HANDLE,
               avatarPipe = VK_NULL_HANDLE;
    // Mirror: glass (marks the stencil), depth (rewrites the glass's depth), and reflected contents.
    VkPipeline glassPipe = VK_NULL_HANDLE, glassDepthPipe = VK_NULL_HANDLE, cubeMirrorPipe = VK_NULL_HANDLE,
               avatarMirrorPipe = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
    bool linear = false;
  };
  struct Frame {
    VkCommandBuffer cmd;
    VkFence fence;
    Buffer ubo;
    Buffer order;
    Buffer projected;  // 2 * capacity records of 24 bytes
    Buffer joints;     // MAX_JOINTS matrices
    VkDescriptorSet set;
    uint64_t sortVersion = 0;
    uint32_t count = 0;
    struct Draw { int handle; uint32_t base; float tint[4]; uint8_t visible; };
    std::vector<Draw> avatars;
  };
  struct GpuAvatar {
    Buffer vb, ib;
    std::vector<Texture> textures;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> materialSets;  // per material
    std::vector<AvatarModel::Prim> prims;
    std::vector<AvatarModel::Material> materials;
  };

  Buffer makeBuffer(VkDeviceSize size, VkBufferUsageFlags usage);
  void freeBuffer(Buffer& b);
  Texture makeImage(uint32_t w, uint32_t h, VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect,
                    VkImageCreateFlags flags = 0, bool lazy = false);
  void freeImage(Texture& t);
  void uploadNow(Texture& t, uint32_t w, uint32_t h, const uint8_t* rgba);
  uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags flags);
  VkShaderModule shader(const uint32_t* code, size_t bytes);
  void buildPipelines(Target& t);
  void writeDescriptors(Frame& f);
  void setDynamic(int i, const std::vector<uint8_t>& rgba);
  void freeAvatar(GpuAvatar& a);

  VkInstance inst_ = VK_NULL_HANDLE;
  VkPhysicalDevice phys_ = VK_NULL_HANDLE;
  VkDevice dev_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;
  VkPhysicalDeviceMemoryProperties memProps_{};
  VkCommandPool pool_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE, materialLayout_ = VK_NULL_HANDLE;
  VkPipelineLayout splatLayout_ = VK_NULL_HANDLE, primLayout_ = VK_NULL_HANDLE, compLayout_ = VK_NULL_HANDLE,
                   avatarLayout_ = VK_NULL_HANDLE;
  VkPipeline projectPipe_ = VK_NULL_HANDLE;
  uint32_t capacity_ = 1;
  VkDescriptorPool descPool_ = VK_NULL_HANDLE;
  VkShaderModule splatVs_, splatFs_, primVs_, primFs_, projectCs_, avatarVs_, avatarFs_;
  VkFormat depthFormat_ = VK_FORMAT_D24_UNORM_S8_UINT;  // stencil: mirrors
  Target targets_[2];
  Frame frames_[FRAMES];
  int cur_ = 0;
  uint64_t frameNo_ = 0;

  std::shared_ptr<const SplatScene> scene_;
  uint64_t sceneGen_ = 0;
  Buffer splats_;
  uint32_t maxSplats_ = 0;
  uint32_t drawn_ = 0;

  VkSampler sampler_ = VK_NULL_HANDLE;
  Dynamic dyn_[2];  // 0 = menu panel, 1 = name tags
  Texture white_;
  std::map<int, GpuAvatar> avatars_;
  int nextAvatar_ = 1;
};
