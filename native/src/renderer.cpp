#include "renderer.h"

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
  float misc[4];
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

VkShaderModule Renderer::shader(const uint32_t* code, size_t bytes) {
  VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  ci.codeSize = bytes;
  ci.pCode = code;
  VkShaderModule m;
  check(vkCreateShaderModule(dev_, &ci, nullptr, &m), "vkCreateShaderModule");
  return m;
}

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

  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = queueFamily;
  check(vkCreateCommandPool(dev_, &pci, nullptr, &pool_), "vkCreateCommandPool");

  const VkShaderStageFlags vc = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
  VkDescriptorSetLayoutBinding binds[5] = {
      {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, vc, nullptr},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, vc, nullptr},
      {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, vc, nullptr},
      {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, vc, nullptr},
  };
  VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  lci.bindingCount = 5;
  lci.pBindings = binds;
  check(vkCreateDescriptorSetLayout(dev_, &lci, nullptr, &setLayout_), "vkCreateDescriptorSetLayout");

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

  VkDescriptorPoolSize sizes[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, FRAMES},
                                   {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 * FRAMES},
                                   {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, FRAMES}};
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
  VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
  cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  cpi.stage.module = projectCs_;
  cpi.stage.pName = "main";
  cpi.layout = compLayout_;
  check(vkCreateComputePipelines(dev_, VK_NULL_HANDLE, 1, &cpi, nullptr, &projectPipe_), "project pipeline");

  // Panel texture
  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = VK_FORMAT_R8G8B8A8_UNORM;
  ici.extent = {PANEL_W, PANEL_H, 1};
  ici.mipLevels = 1;
  ici.arrayLayers = 1;
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  check(vkCreateImage(dev_, &ici, nullptr, &panelImg_), "vkCreateImage");
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(dev_, panelImg_, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(dev_, &ai, nullptr, &panelMem_), "vkAllocateMemory");
  vkBindImageMemory(dev_, panelImg_, panelMem_, 0);
  VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vci.image = panelImg_;
  vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vci.format = ici.format;
  vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  check(vkCreateImageView(dev_, &vci, nullptr, &panelView_), "vkCreateImageView");
  VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
  sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  check(vkCreateSampler(dev_, &sci, nullptr, &sampler_), "vkCreateSampler");
  panelStaging_ = makeBuffer(PANEL_W * PANEL_H * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
  memset(panelStaging_.map, 0, panelStaging_.size);
  panelDirty_ = true;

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
  VkDescriptorImageInfo img{sampler_, panelView_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkDescriptorBufferInfo prj{f.projected.buf, 0, VK_WHOLE_SIZE};
  VkWriteDescriptorSet w[5]{};
  for (int i = 0; i < 5; i++) {
    w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[i].dstSet = f.set;
    w[i].dstBinding = uint32_t(i);
    w[i].descriptorCount = 1;
  }
  w[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  w[0].pBufferInfo = &ubo;
  w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  w[1].pBufferInfo = &spl;
  w[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  w[2].pBufferInfo = &ord;
  w[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  w[3].pImageInfo = &img;
  w[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  w[4].pBufferInfo = &prj;
  vkUpdateDescriptorSets(dev_, 5, w, 0, nullptr);
}

void Renderer::buildPipelines(Target& t) {
  VkAttachmentDescription att{};
  att.format = t.format;
  att.samples = VK_SAMPLE_COUNT_1_BIT;
  att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sub{};
  sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  sub.colorAttachmentCount = 1;
  sub.pColorAttachments = &ref;
  // Foveation: the runtime's density map is a second, read-only attachment.
  VkAttachmentDescription atts[2] = {att, {}};
  atts[1].format = VK_FORMAT_R8G8_UNORM;
  atts[1].samples = VK_SAMPLE_COUNT_1_BIT;
  atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  atts[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  atts[1].initialLayout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;
  atts[1].finalLayout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;
  VkRenderPassFragmentDensityMapCreateInfoEXT fdm{VK_STRUCTURE_TYPE_RENDER_PASS_FRAGMENT_DENSITY_MAP_CREATE_INFO_EXT};
  fdm.fragmentDensityMapAttachment = {1, VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT};
  VkRenderPassCreateInfo rci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
  rci.attachmentCount = t.fdm ? 2 : 1;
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
  gp.pColorBlendState = &cb;
  gp.pDynamicState = &ds;
  gp.renderPass = t.pass;

  // Splats: instanced 4-vertex strips, no culling, no depth (they arrive sorted).
  st[0].module = splatVs_;
  st[1].module = splatFs_;
  ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
  rs.cullMode = VK_CULL_MODE_NONE;
  gp.layout = splatLayout_;
  check(vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &t.splatPipe), "splat pipeline");

  // Cubes (controllers): back faces culled. The projection flips y, which flips winding.
  st[0].module = primVs_;
  st[1].module = primFs_;
  ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  rs.cullMode = VK_CULL_MODE_BACK_BIT;
  rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
  gp.layout = primLayout_;
  check(vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &t.cubePipe), "cube pipeline");
  rs.cullMode = VK_CULL_MODE_NONE;
  check(vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &t.quadPipe), "quad pipeline");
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
    VkImageView views[2];
    check(vkCreateImageView(dev_, &vci, nullptr, &views[0]), "swapchain image view");
    t.views.push_back(views[0]);
    if (t.fdm) {
      vci.image = fdm[i];
      vci.format = VK_FORMAT_R8G8_UNORM;
      check(vkCreateImageView(dev_, &vci, nullptr, &views[1]), "density map view");
      t.fdmViews.push_back(views[1]);
    }
    VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fci.renderPass = t.pass;
    fci.attachmentCount = t.fdm ? 2 : 1;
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
  vkDestroyPipeline(dev_, t.splatPipe, nullptr);
  vkDestroyPipeline(dev_, t.cubePipe, nullptr);
  vkDestroyPipeline(dev_, t.quadPipe, nullptr);
  vkDestroyRenderPass(dev_, t.pass, nullptr);
  t = Target{};
}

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

void Renderer::setPanelPixels(const std::vector<uint8_t>& rgba) {
  // The staging buffer may be read by an in-flight upload; wait for both frames.
  VkFence fences[FRAMES];
  for (int i = 0; i < FRAMES; i++) fences[i] = frames_[i].fence;
  vkWaitForFences(dev_, FRAMES, fences, VK_TRUE, UINT64_MAX);
  memcpy(panelStaging_.map, rgba.data(), std::min<size_t>(rgba.size(), panelStaging_.size));
  panelDirty_ = true;
}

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

  vkResetCommandBuffer(f.cmd, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(f.cmd, &bi);
  if (panelDirty_) {
    barrier(f.cmd, panelImg_, panelInit_ ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {PANEL_W, PANEL_H, 1};
    vkCmdCopyBufferToImage(f.cmd, panelStaging_.buf, panelImg_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barrier(f.cmd, panelImg_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    panelDirty_ = false;
    panelInit_ = true;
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

void Renderer::drawEye(int eye, uint32_t imageIndex, const EyeView& v, const std::vector<Prim>& prims) {
  Frame& f = frames_[cur_];
  Target& t = targets_[eye];
  float rw = float(v.rect.extent.width), rh = float(v.rect.extent.height);
  VkClearValue clear{};
  clear.color = {{0.f, 0.f, 0.f, 1.f}};
  VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rbi.renderPass = t.pass;
  rbi.framebuffer = t.fbs[imageIndex];
  rbi.renderArea = {{0, 0}, {t.w, t.h}};
  rbi.clearValueCount = 1;
  rbi.pClearValues = &clear;
  VkCommandBuffer cmd = f.cmd;
  vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
  VkViewport vp{float(v.rect.offset.x), float(v.rect.offset.y), rw, rh, 0.f, 1.f};
  vkCmdSetViewport(cmd, 0, 1, &vp);
  vkCmdSetScissor(cmd, 0, 1, &v.rect);

  if (drawn_) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t.splatPipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, splatLayout_, 0, 1, &f.set, 0, nullptr);
    uint32_t pc[2] = {uint32_t(eye), capacity_};
    vkCmdPushConstants(cmd, splatLayout_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, pc);
    vkCmdDraw(cmd, 4, drawn_, 0, 0);
  }

  Mat4 vpm = v.proj * v.view;
  for (const Prim& p : prims) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.quad ? t.quadPipe : t.cubePipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, primLayout_, 0, 1, &f.set, 0, nullptr);
    PrimPush pp{};
    Mat4 mvp = vpm * p.model;
    memcpy(pp.mvp, mvp.m, 64);
    memcpy(pp.color, p.color, 16);
    pp.misc[0] = p.quad ? 1.f : 0.f;
    pp.misc[1] = t.linear ? 1.f : 0.f;
    vkCmdPushConstants(cmd, primLayout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pp, &pp);
    vkCmdDraw(cmd, p.quad ? 6 : 36, 1, 0, 0);
  }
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
  for (Frame& f : frames_) {
    freeBuffer(f.ubo);
    freeBuffer(f.order);
    freeBuffer(f.projected);
    vkDestroyFence(dev_, f.fence, nullptr);
  }
  freeBuffer(splats_);
  freeBuffer(panelStaging_);
  vkDestroySampler(dev_, sampler_, nullptr);
  vkDestroyImageView(dev_, panelView_, nullptr);
  vkDestroyImage(dev_, panelImg_, nullptr);
  vkFreeMemory(dev_, panelMem_, nullptr);
  for (auto m : {splatVs_, splatFs_, primVs_, primFs_, projectCs_}) vkDestroyShaderModule(dev_, m, nullptr);
  vkDestroyPipeline(dev_, projectPipe_, nullptr);
  vkDestroyPipelineLayout(dev_, compLayout_, nullptr);
  vkDestroyDescriptorPool(dev_, descPool_, nullptr);
  vkDestroyPipelineLayout(dev_, splatLayout_, nullptr);
  vkDestroyPipelineLayout(dev_, primLayout_, nullptr);
  vkDestroyDescriptorSetLayout(dev_, setLayout_, nullptr);
  vkDestroyCommandPool(dev_, pool_, nullptr);
  dev_ = VK_NULL_HANDLE;
}
