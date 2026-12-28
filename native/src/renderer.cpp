#include "renderer.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>

#include "log.h"

namespace {
const uint32_t kSplatVert[] = {
#include "splat.vert.inc"
};
const uint32_t kSplatFrag[] = {
#include "splat.frag.inc"
};
const uint32_t kPrimVert[] = {
#include "prim.vert.inc"
};
const uint32_t kPrimFrag[] = {
#include "prim.frag.inc"
};
const uint32_t kProjectComp[] = {
#include "project.comp.inc"
};
const uint32_t kAvatarVert[] = {
#include "avatar.vert.inc"
};
const uint32_t kAvatarFrag[] = {
#include "avatar.frag.inc"
};
constexpr VkDeviceSize PROJECTED_BYTES = 24;

void check(VkResult r, const char* what) {
  if (r != VK_SUCCESS) throw std::runtime_error(std::string(what) + " failed: " + std::to_string(int(r)));
}

struct FrameUbo {
  float modelView[2][16];
  float proj[2][16];
  float viewport[2][4];
  float params[4];
};

struct PrimPush {
  float mvp[16];
  float color[4];
  float misc[4];  // x: quad, y: linear output, z: texture (0 panel, 1 labels)
  float uv[4];
};

struct AvatarPush {
  float viewProj[16];
  float color[4];
  float misc[4];  // x: joint base, y: textured, z: linear output, w: alpha cutoff
  float plane[4];  // mirrors: clip plane, world space
};

void barrier(VkCommandBuffer cmd, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags srcA,
             VkAccessFlags dstA, VkPipelineStageFlags srcS, VkPipelineStageFlags dstS) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.oldLayout = from;
  b.newLayout = to;
  b.srcAccessMask = srcA;
  b.dstAccessMask = dstA;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(cmd, srcS, dstS, 0, 0, nullptr, 0, nullptr, 1, &b);
}
}  // namespace

// ------------------------------------------------------------------ resources

uint32_t Renderer::memoryType(uint32_t bits, VkMemoryPropertyFlags flags) {
  for (uint32_t i = 0; i < memProps_.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (memProps_.memoryTypes[i].propertyFlags & flags) == flags) return i;
  throw std::runtime_error("No suitable Vulkan memory type");
}

Renderer::Buffer Renderer::makeBuffer(VkDeviceSize size, VkBufferUsageFlags usage) {
  Buffer b;
  b.size = size;
  VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  ci.size = size;
  ci.usage = usage;
  check(vkCreateBuffer(dev_, &ci, nullptr, &b.buf), "vkCreateBuffer");
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(dev_, b.buf, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  // Everything lives in host-visible memory: on the headsets' unified memory that's also device
  // memory, and it lets us write splats and sort orders straight in without staging copies.
  ai.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  check(vkAllocateMemory(dev_, &ai, nullptr, &b.mem), "vkAllocateMemory");
  vkBindBufferMemory(dev_, b.buf, b.mem, 0);
  check(vkMapMemory(dev_, b.mem, 0, VK_WHOLE_SIZE, 0, &b.map), "vkMapMemory");
  return b;
}

void Renderer::freeBuffer(Buffer& b) {
  if (b.buf) vkDestroyBuffer(dev_, b.buf, nullptr);
  if (b.mem) vkFreeMemory(dev_, b.mem, nullptr);
  b = Buffer{};
}

Renderer::Texture Renderer::makeImage(uint32_t w, uint32_t h, VkFormat format, VkImageUsageFlags usage,
                                      VkImageAspectFlags aspect, VkImageCreateFlags flags, bool lazy) {
  Texture t;
  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ici.flags = flags;
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = format;
  ici.extent = {w, h, 1};
  ici.mipLevels = 1;
  ici.arrayLayers = 1;
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = usage;
  check(vkCreateImage(dev_, &ici, nullptr, &t.image), "vkCreateImage");
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(dev_, t.image, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = UINT32_MAX;
  if (lazy) {  // transient depth: tile memory only, on GPUs that support it
    try {
      ai.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT);
    } catch (const std::exception&) {
    }
  }
  if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(dev_, &ai, nullptr, &t.mem), "vkAllocateMemory");
  vkBindImageMemory(dev_, t.image, t.mem, 0);
  VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vci.image = t.image;
  vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vci.format = format;
  vci.subresourceRange = {aspect, 0, 1, 0, 1};
  check(vkCreateImageView(dev_, &vci, nullptr, &t.view), "vkCreateImageView");
  return t;
}

void Renderer::freeImage(Texture& t) {
  if (t.view) vkDestroyImageView(dev_, t.view, nullptr);
  if (t.image) vkDestroyImage(dev_, t.image, nullptr);
  if (t.mem) vkFreeMemory(dev_, t.mem, nullptr);
  t = Texture{};
}

// Copies RGBA8 pixels into a sampled image right away (waits for the GPU).
void Renderer::uploadNow(Texture& t, uint32_t w, uint32_t h, const uint8_t* rgba) {
  Buffer staging = makeBuffer(VkDeviceSize(w) * h * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
  memcpy(staging.map, rgba, size_t(w) * h * 4);
  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = pool_;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = 1;
  VkCommandBuffer cmd;
  check(vkAllocateCommandBuffers(dev_, &cai, &cmd), "vkAllocateCommandBuffers");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(cmd, &bi);
  barrier(cmd, t.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  VkBufferImageCopy copy{};
  copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  copy.imageExtent = {w, h, 1};
  vkCmdCopyBufferToImage(cmd, staging.buf, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
  barrier(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
          VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
  vkEndCommandBuffer(cmd);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  vkQueueSubmit(queue_, 1, &si, VK_NULL_HANDLE);
  vkQueueWaitIdle(queue_);
  vkFreeCommandBuffers(dev_, pool_, 1, &cmd);
  freeBuffer(staging);
}

VkShaderModule Renderer::shader(const uint32_t* code, size_t bytes) {
  VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  ci.codeSize = bytes;
  ci.pCode = code;
  VkShaderModule m;
  check(vkCreateShaderModule(dev_, &ci, nullptr, &m), "vkCreateShaderModule");
  return m;
}

// ------------------------------------------------------------------ init

void Renderer::init(VkInstance instance, VkPhysicalDevice phys, VkDevice device, uint32_t queueFamily, uint32_t queueIndex) {
  inst_ = instance;
  phys_ = phys;
  dev_ = device;
  vkGetDeviceQueue(dev_, queueFamily, queueIndex, &queue_);
  vkGetPhysicalDeviceMemoryProperties(phys_, &memProps_);
  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(phys_, &props);
  maxSplats_ = uint32_t(std::min<uint64_t>(props.limits.maxStorageBufferRange / sizeof(GpuSplat), 50'000'000));
  LOGI("GPU %s, max storage buffer %u MB -> %u splats", props.deviceName,
       props.limits.maxStorageBufferRange >> 20, maxSplats_);
  for (VkFormat f : {VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT}) {
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(phys_, f, &fp);
    if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
      depthFormat_ = f;
      break;
    }
  }

  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = queueFamily;
  check(vkCreateCommandPool(dev_, &pci, nullptr, &pool_), "vkCreateCommandPool");

  const VkShaderStageFlags vc = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
  VkDescriptorSetLayoutBinding binds[7] = {
      {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, vc, nullptr},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, vc, nullptr},
      {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, vc, nullptr},
      {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, vc, nullptr},
      {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      {6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
  };
  VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  lci.bindingCount = 7;
  lci.pBindings = binds;
  check(vkCreateDescriptorSetLayout(dev_, &lci, nullptr, &setLayout_), "vkCreateDescriptorSetLayout");
  VkDescriptorSetLayoutBinding matBind{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
  lci.bindingCount = 1;
  lci.pBindings = &matBind;
  check(vkCreateDescriptorSetLayout(dev_, &lci, nullptr, &materialLayout_), "vkCreateDescriptorSetLayout");

  VkPushConstantRange splatPush{VK_SHADER_STAGE_VERTEX_BIT, 0, 8};
  VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plci.setLayoutCount = 1;
  plci.pSetLayouts = &setLayout_;
  plci.pushConstantRangeCount = 1;
  plci.pPushConstantRanges = &splatPush;
  check(vkCreatePipelineLayout(dev_, &plci, nullptr, &splatLayout_), "vkCreatePipelineLayout");
  VkPushConstantRange primPush{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PrimPush)};
  plci.pPushConstantRanges = &primPush;
  check(vkCreatePipelineLayout(dev_, &plci, nullptr, &primLayout_), "vkCreatePipelineLayout");
  VkPushConstantRange compPush{VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
  plci.pPushConstantRanges = &compPush;
  check(vkCreatePipelineLayout(dev_, &plci, nullptr, &compLayout_), "vkCreatePipelineLayout");
  VkDescriptorSetLayout avatarSets[2] = {setLayout_, materialLayout_};
  VkPushConstantRange avatarPush{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(AvatarPush)};
  plci.setLayoutCount = 2;
  plci.pSetLayouts = avatarSets;
  plci.pPushConstantRanges = &avatarPush;
  check(vkCreatePipelineLayout(dev_, &plci, nullptr, &avatarLayout_), "vkCreatePipelineLayout");

  VkDescriptorPoolSize sizes[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, FRAMES},
                                   {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4 * FRAMES},
                                   {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * FRAMES}};
  VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dpci.maxSets = FRAMES;
  dpci.poolSizeCount = 3;
  dpci.pPoolSizes = sizes;
  check(vkCreateDescriptorPool(dev_, &dpci, nullptr, &descPool_), "vkCreateDescriptorPool");

  splatVs_ = shader(kSplatVert, sizeof kSplatVert);
  splatFs_ = shader(kSplatFrag, sizeof kSplatFrag);
  primVs_ = shader(kPrimVert, sizeof kPrimVert);
  primFs_ = shader(kPrimFrag, sizeof kPrimFrag);
  projectCs_ = shader(kProjectComp, sizeof kProjectComp);
  avatarVs_ = shader(kAvatarVert, sizeof kAvatarVert);
  avatarFs_ = shader(kAvatarFrag, sizeof kAvatarFrag);
  VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
  cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  cpi.stage.module = projectCs_;
  cpi.stage.pName = "main";
  cpi.layout = compLayout_;
  check(vkCreateComputePipelines(dev_, VK_NULL_HANDLE, 1, &cpi, nullptr, &projectPipe_), "project pipeline");

  VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
  sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  check(vkCreateSampler(dev_, &sci, nullptr, &sampler_), "vkCreateSampler");

  // Menu panel and name tag textures, drawn on the CPU.
  const uint32_t dims[2][2] = {{PANEL_W, PANEL_H}, {LABEL_W, LABEL_H}};
  for (int i = 0; i < 2; i++) {
    Dynamic& d = dyn_[i];
    d.w = dims[i][0];
    d.h = dims[i][1];
    d.tex = makeImage(d.w, d.h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT);
    d.staging = makeBuffer(VkDeviceSize(d.w) * d.h * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    memset(d.staging.map, 0, d.staging.size);
  }
  white_ = makeImage(1, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                     VK_IMAGE_ASPECT_COLOR_BIT);
  const uint8_t whitePx[4] = {255, 255, 255, 255};
  uploadNow(white_, 1, 1, whitePx);

  // Placeholder splat buffer so descriptors are always valid.
  splats_ = makeBuffer(sizeof(GpuSplat), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);

  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = pool_;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = 1;
  for (Frame& f : frames_) {
    check(vkAllocateCommandBuffers(dev_, &cai, &f.cmd), "vkAllocateCommandBuffers");
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    check(vkCreateFence(dev_, &fci, nullptr, &f.fence), "vkCreateFence");
    f.ubo = makeBuffer(sizeof(FrameUbo), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    f.order = makeBuffer(4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    f.projected = makeBuffer(2 * PROJECTED_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    f.joints = makeBuffer(MAX_JOINTS * 64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = descPool_;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &setLayout_;
    check(vkAllocateDescriptorSets(dev_, &dai, &f.set), "vkAllocateDescriptorSets");
    writeDescriptors(f);
  }
}

void Renderer::writeDescriptors(Frame& f) {
  VkDescriptorBufferInfo ubo{f.ubo.buf, 0, VK_WHOLE_SIZE};
  VkDescriptorBufferInfo spl{splats_.buf, 0, VK_WHOLE_SIZE};
  VkDescriptorBufferInfo ord{f.order.buf, 0, VK_WHOLE_SIZE};
  VkDescriptorImageInfo panel{sampler_, dyn_[0].tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkDescriptorBufferInfo prj{f.projected.buf, 0, VK_WHOLE_SIZE};
  VkDescriptorImageInfo labels{sampler_, dyn_[1].tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkDescriptorBufferInfo jnt{f.joints.buf, 0, VK_WHOLE_SIZE};
  VkWriteDescriptorSet w[7]{};
  for (int i = 0; i < 7; i++) {
    w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[i].dstSet = f.set;
    w[i].dstBinding = uint32_t(i);
    w[i].descriptorCount = 1;
    w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  }
  w[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  w[0].pBufferInfo = &ubo;
  w[1].pBufferInfo = &spl;
  w[2].pBufferInfo = &ord;
  w[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  w[3].pImageInfo = &panel;
  w[4].pBufferInfo = &prj;
  w[5].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  w[5].pImageInfo = &labels;
  w[6].pBufferInfo = &jnt;
  vkUpdateDescriptorSets(dev_, 7, w, 0, nullptr);
}

// ------------------------------------------------------------------ targets and pipelines

void Renderer::buildPipelines(Target& t) {
  // Attachments: 0 color (swapchain), 1 depth (avatars only; splats are sorted), 2 density map.
  VkAttachmentDescription atts[3]{};
  atts[0].format = t.format;
  atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
  atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  atts[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  atts[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  atts[1] = atts[0];
  atts[1].format = depthFormat_;
  atts[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  atts[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
  atts[2].format = VK_FORMAT_R8G8_UNORM;
  atts[2].samples = VK_SAMPLE_COUNT_1_BIT;
  atts[2].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  atts[2].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  atts[2].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  atts[2].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  atts[2].initialLayout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;
  atts[2].finalLayout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;
  VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkAttachmentReference depthRef{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sub{};
  sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  sub.colorAttachmentCount = 1;
  sub.pColorAttachments = &colorRef;
  sub.pDepthStencilAttachment = &depthRef;
  VkRenderPassFragmentDensityMapCreateInfoEXT fdm{VK_STRUCTURE_TYPE_RENDER_PASS_FRAGMENT_DENSITY_MAP_CREATE_INFO_EXT};
  fdm.fragmentDensityMapAttachment = {2, VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT};
  VkRenderPassCreateInfo rci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
  rci.attachmentCount = t.fdm ? 3 : 2;
  rci.pAttachments = atts;
  if (t.fdm) rci.pNext = &fdm;
  rci.subpassCount = 1;
  rci.pSubpasses = &sub;
  check(vkCreateRenderPass(dev_, &rci, nullptr, &t.pass), "vkCreateRenderPass");

  VkPipelineVertexInputStateCreateInfo vin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
  vp.viewportCount = vp.scissorCount = 1;
  VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  rs.polygonMode = VK_POLYGON_MODE_FILL;
  rs.lineWidth = 1;
  VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
  VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
  VkPipelineColorBlendAttachmentState blend{};
  blend.blendEnable = VK_TRUE;
  blend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
  blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
  blend.colorBlendOp = VK_BLEND_OP_ADD;
  blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
  blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
  blend.alphaBlendOp = VK_BLEND_OP_ADD;
  blend.colorWriteMask = 0xf;
  VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  cb.attachmentCount = 1;
  cb.pAttachments = &blend;
  VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
  ds.dynamicStateCount = 2;
  ds.pDynamicStates = dyn;
  VkPipelineShaderStageCreateInfo st[2]{};
  st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  st[0].pName = st[1].pName = "main";

  VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
  gp.stageCount = 2;
  gp.pStages = st;
  gp.pVertexInputState = &vin;
  gp.pInputAssemblyState = &ia;
  gp.pViewportState = &vp;
  gp.pRasterizationState = &rs;
  gp.pMultisampleState = &ms;
  gp.pDepthStencilState = &dss;
  gp.pColorBlendState = &cb;
  gp.pDynamicState = &ds;
  gp.renderPass = t.pass;

  // Reversed Z (near = 1), cleared to 0. Avatars and controllers are drawn first and write
  // depth; splats then test against it without writing (they arrive sorted), so splats in
  // front of an avatar cover it and those behind it are skipped.
  dss.depthTestEnable = VK_TRUE;
  dss.depthWriteEnable = VK_FALSE;
  dss.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;

  // Splats: instanced 4-vertex strips, no culling.
  st[0].module = splatVs_;
  st[1].module = splatFs_;
  ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
  rs.cullMode = VK_CULL_MODE_NONE;
  gp.layout = splatLayout_;
  check(vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &t.splatPipe), "splat pipeline");
  dss.depthWriteEnable = VK_TRUE;

  // Cubes (controllers, default avatars): back faces culled. The projection flips y, which flips winding.
  st[0].module = primVs_;
  st[1].module = primFs_;
  ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  rs.cullMode = VK_CULL_MODE_BACK_BIT;
  rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
  gp.layout = primLayout_;
  check(vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &t.cubePipe), "cube pipeline");
  // Quads (menu, name tags): always on top.
  rs.cullMode = VK_CULL_MODE_NONE;
  dss.depthTestEnable = VK_FALSE;
  dss.depthWriteEnable = VK_FALSE;
  check(vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &t.quadPipe), "quad pipeline");

  // Avatars: skinned triangle meshes, double-sided (many avatar meshes rely on it).
  VkVertexInputBindingDescription vb{0, sizeof(AvatarModel::Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
  VkVertexInputAttributeDescription va[5] = {
      {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0},
      {1, 0, VK_FORMAT_R32G32B32_SFLOAT, 12},
      {2, 0, VK_FORMAT_R32G32_SFLOAT, 24},
      {3, 0, VK_FORMAT_R16G16B16A16_UINT, 32},
      {4, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 40},
  };
  vin.vertexBindingDescriptionCount = 1;
  vin.pVertexBindingDescriptions = &vb;
  vin.vertexAttributeDescriptionCount = 5;
  vin.pVertexAttributeDescriptions = va;
  st[0].module = avatarVs_;
  st[1].module = avatarFs_;
  dss.depthTestEnable = VK_TRUE;
  dss.depthWriteEnable = VK_TRUE;
  gp.layout = avatarLayout_;
  check(vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &t.avatarPipe), "avatar pipeline");

  // Mirrors. The glass marks its visible pixels in the stencil; reflections draw only there.
  VkStencilOpState mark{VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, 0xff, 0xff, 1};
  VkStencilOpState inside{VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_EQUAL, 0xff, 0, 1};
  dss.stencilTestEnable = VK_TRUE;
  dss.front = dss.back = inside;
  check(vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &t.avatarMirrorPipe), "avatar mirror pipeline");
  vin = VkPipelineVertexInputStateCreateInfo{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  st[0].module = primVs_;
  st[1].module = primFs_;
  gp.layout = primLayout_;
  check(vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &t.cubeMirrorPipe), "cube mirror pipeline");
  dss.depthCompareOp = VK_COMPARE_OP_ALWAYS;
  blend.colorWriteMask = 0;
  check(vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &t.glassDepthPipe), "mirror depth pipeline");
  dss.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
  dss.depthWriteEnable = VK_FALSE;
  dss.front = dss.back = mark;
  blend.colorWriteMask = 0xf;
  check(vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &t.glassPipe), "mirror glass pipeline");
}

void Renderer::setTargets(int eye, const std::vector<VkImage>& images, VkFormat viewFormat, uint32_t w, uint32_t h,
                          bool linearOutput, const std::vector<VkImage>& fdm) {
  clearTarget(eye);
  Target& t = targets_[eye];
  t.images = images;
  t.format = viewFormat;
  t.w = w;
  t.h = h;
  t.linear = linearOutput;
  t.fdm = fdm.size() == images.size();
  buildPipelines(t);
  for (size_t i = 0; i < images.size(); i++) {
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = images[i];
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = viewFormat;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView views[3];
    check(vkCreateImageView(dev_, &vci, nullptr, &views[0]), "swapchain image view");
    t.views.push_back(views[0]);
    // With foveation every attachment must be subsampled like the swapchain image.
    t.depth.push_back(makeImage(w, h, depthFormat_, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT,
                                VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, t.fdm ? VK_IMAGE_CREATE_SUBSAMPLED_BIT_EXT : 0, true));
    views[1] = t.depth.back().view;
    if (t.fdm) {
      vci.image = fdm[i];
      vci.format = VK_FORMAT_R8G8_UNORM;
      check(vkCreateImageView(dev_, &vci, nullptr, &views[2]), "density map view");
      t.fdmViews.push_back(views[2]);
    }
    VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fci.renderPass = t.pass;
    fci.attachmentCount = t.fdm ? 3 : 2;
    fci.pAttachments = views;
    fci.width = w;
    fci.height = h;
    fci.layers = 1;
    VkFramebuffer fb;
    check(vkCreateFramebuffer(dev_, &fci, nullptr, &fb), "vkCreateFramebuffer");
    t.fbs.push_back(fb);
  }
}

void Renderer::clearTarget(int eye) {
  Target& t = targets_[eye];
  if (!t.pass) return;
  vkDeviceWaitIdle(dev_);
  for (auto fb : t.fbs) vkDestroyFramebuffer(dev_, fb, nullptr);
  for (auto v : t.views) vkDestroyImageView(dev_, v, nullptr);
  for (auto v : t.fdmViews) vkDestroyImageView(dev_, v, nullptr);
  for (auto& d : t.depth) freeImage(d);
  for (VkPipeline p : {t.splatPipe, t.cubePipe, t.quadPipe, t.avatarPipe, t.glassPipe, t.glassDepthPipe, t.cubeMirrorPipe,
                       t.avatarMirrorPipe}) vkDestroyPipeline(dev_, p, nullptr);
  vkDestroyRenderPass(dev_, t.pass, nullptr);
  t = Target{};
}

// ------------------------------------------------------------------ content

void Renderer::setScene(std::shared_ptr<const SplatScene> scene, uint64_t generation) {
  vkDeviceWaitIdle(dev_);
  freeBuffer(splats_);
  for (Frame& f : frames_) {
    freeBuffer(f.order);
    freeBuffer(f.projected);
    f.count = 0;
    f.sortVersion = 0;
  }
  scene_ = std::move(scene);
  sceneGen_ = generation;
  size_t n = scene_ ? scene_->splats.size() : 0;
  splats_ = makeBuffer(std::max<size_t>(1, n) * sizeof(GpuSplat), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  if (n) memcpy(splats_.map, scene_->splats.data(), n * sizeof(GpuSplat));
  capacity_ = uint32_t(std::max<size_t>(1, std::min<size_t>(n, MAX_DRAWN)));
  for (Frame& f : frames_) {
    f.order = makeBuffer(std::max<size_t>(1, n) * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    f.projected = makeBuffer(2 * capacity_ * PROJECTED_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    writeDescriptors(f);
  }
}

void Renderer::setDynamic(int i, const std::vector<uint8_t>& rgba) {
  // The staging buffer may be read by an in-flight upload; wait for both frames.
  VkFence fences[FRAMES];
  for (int k = 0; k < FRAMES; k++) fences[k] = frames_[k].fence;
  vkWaitForFences(dev_, FRAMES, fences, VK_TRUE, UINT64_MAX);
  memcpy(dyn_[i].staging.map, rgba.data(), std::min<size_t>(rgba.size(), dyn_[i].staging.size));
  dyn_[i].dirty = true;
}

int Renderer::addAvatar(const AvatarModel& m) {
  vkDeviceWaitIdle(dev_);
  GpuAvatar a;
  a.vb = makeBuffer(m.vertices.size() * sizeof(AvatarModel::Vertex), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
  memcpy(a.vb.map, m.vertices.data(), a.vb.size);
  a.ib = makeBuffer(m.indices.size() * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
  memcpy(a.ib.map, m.indices.data(), a.ib.size);
  a.prims = m.prims;
  a.materials = m.materials;
  std::vector<int> texOfImage(m.images.size(), -1);
  for (size_t i = 0; i < m.images.size(); i++) {
    const AvatarModel::Image& img = m.images[i];
    if (img.rgba.empty()) continue;
    Texture t = makeImage(img.w, img.h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT);
    uploadNow(t, img.w, img.h, img.rgba.data());
    texOfImage[i] = int(a.textures.size());
    a.textures.push_back(t);
  }
  VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, uint32_t(m.materials.size())};
  VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dpci.maxSets = uint32_t(m.materials.size());
  dpci.poolSizeCount = 1;
  dpci.pPoolSizes = &ps;
  check(vkCreateDescriptorPool(dev_, &dpci, nullptr, &a.pool), "avatar descriptor pool");
  for (const AvatarModel::Material& mat : m.materials) {
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = a.pool;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &materialLayout_;
    VkDescriptorSet set;
    check(vkAllocateDescriptorSets(dev_, &dai, &set), "avatar descriptor set");
    int tex = mat.image >= 0 ? texOfImage[size_t(mat.image)] : -1;
    VkDescriptorImageInfo ii{sampler_, tex >= 0 ? a.textures[size_t(tex)].view : white_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    vkUpdateDescriptorSets(dev_, 1, &w, 0, nullptr);
    a.materialSets.push_back(set);
    if (tex < 0) a.materials[a.materialSets.size() - 1].image = -1;
  }
  int h = nextAvatar_++;
  avatars_[h] = std::move(a);
  return h;
}

void Renderer::freeAvatar(GpuAvatar& a) {
  freeBuffer(a.vb);
  freeBuffer(a.ib);
  for (auto& t : a.textures) freeImage(t);
  if (a.pool) vkDestroyDescriptorPool(dev_, a.pool, nullptr);
}

void Renderer::removeAvatar(int handle) {
  auto it = avatars_.find(handle);
  if (it == avatars_.end()) return;
  vkDeviceWaitIdle(dev_);
  freeAvatar(it->second);
  avatars_.erase(it);
}

// ------------------------------------------------------------------ frame

void Renderer::beginFrame(Sorter& sorter) {
  cur_ = int(frameNo_++ % FRAMES);
  Frame& f = frames_[cur_];
  vkWaitForFences(dev_, 1, &f.fence, VK_TRUE, UINT64_MAX);
  vkResetFences(dev_, 1, &f.fence);

  if (scene_) {
    sorter.consume(f.sortVersion, [&](const uint32_t* idx, uint32_t n, uint64_t gen) {
      if (gen != sceneGen_ || n * 4ull > f.order.size) return;
      memcpy(f.order.map, idx, n * 4ull);
      f.count = std::min(n, capacity_);
    });
  }
  drawn_ = scene_ ? f.count : 0;
  f.avatars.clear();

  vkResetCommandBuffer(f.cmd, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(f.cmd, &bi);
  for (Dynamic& d : dyn_) {
    if (!d.dirty) continue;
    barrier(f.cmd, d.tex.image, d.init ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {d.w, d.h, 1};
    vkCmdCopyBufferToImage(f.cmd, d.staging.buf, d.tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barrier(f.cmd, d.tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    d.dirty = false;
    d.init = true;
  }
}

void Renderer::setAvatarDraws(const std::vector<AvatarDraw>& draws) {
  Frame& f = frames_[cur_];
  auto* dst = static_cast<float*>(f.joints.map);
  uint32_t used = 0;
  for (const AvatarDraw& d : draws) {
    if (!avatars_.count(d.handle) || !d.joints) continue;
    uint32_t n = uint32_t(d.joints->size());
    if (used + n > MAX_JOINTS) break;
    for (uint32_t i = 0; i < n; i++) memcpy(dst + (used + i) * 16, (*d.joints)[i].m, 64);
    Frame::Draw fd{d.handle, used, {}, d.visible};
    memcpy(fd.tint, d.tint, 16);
    f.avatars.push_back(fd);
    used += n;
  }
}

void Renderer::project(const EyeView eyes[2], const Mat4& sceneModel, float splatScale, float maxRadiusPx) {
  Frame& f = frames_[cur_];
  auto* ubo = static_cast<FrameUbo*>(f.ubo.map);
  for (int eye = 0; eye < 2; eye++) {
    const EyeView& v = eyes[eye];
    Mat4 mv = v.view * sceneModel;
    memcpy(ubo->modelView[eye], mv.m, 64);
    memcpy(ubo->proj[eye], v.proj.m, 64);
    float rw = float(v.rect.extent.width), rh = float(v.rect.extent.height);
    ubo->viewport[eye][0] = rw;
    ubo->viewport[eye][1] = rh;
    ubo->viewport[eye][2] = v.proj.at(0, 0) * rw * 0.5f;
    ubo->viewport[eye][3] = v.proj.at(1, 1) * rh * 0.5f;
  }
  ubo->params[0] = splatScale;
  ubo->params[1] = targets_[0].linear ? 1.f : 0.f;
  ubo->params[2] = maxRadiusPx;
  if (!drawn_) return;
  vkCmdBindPipeline(f.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, projectPipe_);
  vkCmdBindDescriptorSets(f.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, compLayout_, 0, 1, &f.set, 0, nullptr);
  uint32_t pc[2] = {drawn_, capacity_};
  vkCmdPushConstants(f.cmd, compLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
  vkCmdDispatch(f.cmd, (drawn_ + 63) / 64, 1, 1);
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(f.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, 1, &mb, 0,
                       nullptr, 0, nullptr);
}

void Renderer::drawEye(int eye, uint32_t imageIndex, const EyeView& v, const std::vector<Prim>& prims,
                       const MirrorDraw* mirror) {
  Frame& f = frames_[cur_];
  Target& t = targets_[eye];
  float rw = float(v.rect.extent.width), rh = float(v.rect.extent.height);
  VkClearValue clear[2]{};
  clear[0].color = {{0.f, 0.f, 0.f, 1.f}};
  clear[1].depthStencil = {0.f, 0};
  VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rbi.renderPass = t.pass;
  rbi.framebuffer = t.fbs[imageIndex];
  rbi.renderArea = {{0, 0}, {t.w, t.h}};
  rbi.clearValueCount = 2;
  rbi.pClearValues = clear;
  VkCommandBuffer cmd = f.cmd;
  vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
  VkViewport vp{float(v.rect.offset.x), float(v.rect.offset.y), rw, rh, 0.f, 1.f};
  vkCmdSetViewport(cmd, 0, 1, &vp);
  vkCmdSetScissor(cmd, 0, 1, &v.rect);

  const Mat4 vpm = v.proj * v.view;
  const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  // `plane`: mirrors only; clips what's behind the glass.
  auto drawAvatars = [&](VkPipeline pipe, const Mat4& viewProj, uint8_t who, const float* plane) {
    bool bound = false;
    for (const Frame::Draw& d : f.avatars) {
      if (!(d.visible & who)) continue;
      if (!bound) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, avatarLayout_, 0, 1, &f.set, 0, nullptr);
        bound = true;
      }
      const GpuAvatar& a = avatars_[d.handle];
      VkDeviceSize off = 0;
      vkCmdBindVertexBuffers(cmd, 0, 1, &a.vb.buf, &off);
      vkCmdBindIndexBuffer(cmd, a.ib.buf, 0, VK_INDEX_TYPE_UINT32);
      for (const AvatarModel::Prim& p : a.prims) {
        const AvatarModel::Material& mat = a.materials[size_t(p.material)];
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, avatarLayout_, 1, 1, &a.materialSets[size_t(p.material)], 0, nullptr);
        AvatarPush ap{};
        memcpy(ap.viewProj, viewProj.m, 64);
        for (int k = 0; k < 4; k++) ap.color[k] = mat.color[k] * d.tint[k];
        ap.misc[0] = float(d.base);
        ap.misc[1] = mat.image >= 0 ? 1.f : 0.f;
        ap.misc[2] = t.linear ? 1.f : 0.f;
        ap.misc[3] = mat.alphaCutoff;
        if (plane) memcpy(ap.plane, plane, 16);
        vkCmdPushConstants(cmd, avatarLayout_, both, 0, sizeof ap, &ap);
        vkCmdDrawIndexed(cmd, p.indexCount, 1, p.firstIndex, 0, 0);
      }
    }
  };
  // kind: 0 cube, 1 textured quad, 2 / 3 mirror glass (see prim.vert)
  auto drawPrim = [&](VkPipeline pipe, const Mat4& viewProj, const Prim& p, float kind) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, primLayout_, 0, 1, &f.set, 0, nullptr);
    PrimPush pp{};
    Mat4 mvp = viewProj * p.model;
    memcpy(pp.mvp, mvp.m, 64);
    memcpy(pp.color, p.color, 16);
    pp.misc[0] = kind;
    pp.misc[1] = t.linear ? 1.f : 0.f;
    pp.misc[2] = float(p.texture);
    memcpy(pp.uv, p.uv, 16);
    vkCmdPushConstants(cmd, primLayout_, both, 0, sizeof pp, &pp);
    vkCmdDraw(cmd, kind > 0 ? 6 : 36, 1, 0, 0);
  };
  // Cubes are depth-tested with the avatars; quads (menu, name tags) go on top of everything.
  auto drawPrims = [&](bool quads) {
    for (const Prim& p : prims)
      if (p.quad == quads && (p.visible & SEE_DIRECT)) drawPrim(quads ? t.quadPipe : t.cubePipe, vpm, p, quads ? 1.f : 0.f);
  };

  drawAvatars(t.avatarPipe, vpm, SEE_DIRECT, nullptr);
  drawPrims(false);

  if (mirror) {
    // Glass -> push its depth to infinity -> reflected contents -> put its depth back, so the
    // splats that follow cover it from the front and are hidden behind it.
    const Vec3 n = mirror->normal;
    const float d = dot(n, mirror->center);
    Prim glass;
    glass.model = mirror->model;
    const float tint[4] = {0.30f, 0.35f, 0.42f, 1};
    memcpy(glass.color, tint, sizeof tint);
    drawPrim(t.glassPipe, vpm, glass, 2);
    if (dot(n, v.view.inverseTRS().translation()) > d) {  // from behind it's just a panel
      Mat4 reflect = Mat4::identity();
      const float nv[3] = {n.x, n.y, n.z};
      for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) reflect.at(r, c) -= 2 * nv[r] * nv[c];
        reflect.at(r, 3) = 2 * d * nv[r];
      }
      const Mat4 mvpm = vpm * reflect;
      const float plane[4] = {n.x, n.y, n.z, -d};
      drawPrim(t.glassDepthPipe, vpm, glass, 3);
      drawAvatars(t.avatarMirrorPipe, mvpm, SEE_MIRROR, plane);
      for (const Prim& p : prims)
        if (!p.quad && (p.visible & SEE_MIRROR) && dot(n, p.model.translation()) > d) drawPrim(t.cubeMirrorPipe, mvpm, p, 0);
    }
    drawPrim(t.glassDepthPipe, vpm, glass, 2);
  }
  if (drawn_) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t.splatPipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, splatLayout_, 0, 1, &f.set, 0, nullptr);
    uint32_t pc[2] = {uint32_t(eye), capacity_};
    vkCmdPushConstants(cmd, splatLayout_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, pc);
    vkCmdDraw(cmd, 4, drawn_, 0, 0);
  }

  drawPrims(true);
  vkCmdEndRenderPass(cmd);
}

void Renderer::endFrame() {
  Frame& f = frames_[cur_];
  vkEndCommandBuffer(f.cmd);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &f.cmd;
  check(vkQueueSubmit(queue_, 1, &si, f.fence), "vkQueueSubmit");
}

std::vector<uint8_t> Renderer::readback(uint32_t index, uint32_t w, uint32_t h) {
  vkDeviceWaitIdle(dev_);
  Buffer buf = makeBuffer(VkDeviceSize(w) * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
  VkCommandBuffer cmd = frames_[0].cmd;
  vkResetCommandBuffer(cmd, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  vkBeginCommandBuffer(cmd, &bi);
  VkImage img = targets_[0].images[index];
  barrier(cmd, img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  VkBufferImageCopy copy{};
  copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  copy.imageExtent = {w, h, 1};
  vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf.buf, 1, &copy);
  vkEndCommandBuffer(cmd);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  vkResetFences(dev_, 1, &frames_[0].fence);
  vkQueueSubmit(queue_, 1, &si, frames_[0].fence);
  vkWaitForFences(dev_, 1, &frames_[0].fence, VK_TRUE, UINT64_MAX);
  std::vector<uint8_t> out(size_t(w) * h * 4);
  memcpy(out.data(), buf.map, out.size());
  freeBuffer(buf);
  return out;
}

void Renderer::destroy() {
  if (!dev_) return;
  vkDeviceWaitIdle(dev_);
  clearTarget(0);
  clearTarget(1);
  for (auto& [h, a] : avatars_) freeAvatar(a);
  avatars_.clear();
  for (Frame& f : frames_) {
    freeBuffer(f.ubo);
    freeBuffer(f.order);
    freeBuffer(f.projected);
    freeBuffer(f.joints);
    vkDestroyFence(dev_, f.fence, nullptr);
  }
  freeBuffer(splats_);
  for (Dynamic& d : dyn_) {
    freeBuffer(d.staging);
    freeImage(d.tex);
  }
  freeImage(white_);
  vkDestroySampler(dev_, sampler_, nullptr);
  for (auto m : {splatVs_, splatFs_, primVs_, primFs_, projectCs_, avatarVs_, avatarFs_}) vkDestroyShaderModule(dev_, m, nullptr);
  vkDestroyPipeline(dev_, projectPipe_, nullptr);
  for (auto l : {splatLayout_, primLayout_, compLayout_, avatarLayout_}) vkDestroyPipelineLayout(dev_, l, nullptr);
  vkDestroyDescriptorPool(dev_, descPool_, nullptr);
  vkDestroyDescriptorSetLayout(dev_, setLayout_, nullptr);
  vkDestroyDescriptorSetLayout(dev_, materialLayout_, nullptr);
  vkDestroyCommandPool(dev_, pool_, nullptr);
  dev_ = VK_NULL_HANDLE;
}
