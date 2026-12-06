// Headless check of the loader, sorter and renderer: draws one view with plain Vulkan (no
// OpenXR) and writes a PPM. Placement matches fly mode with the viewer standing at the origin.
// SPLATQUEST_CAM="x,y,z,yawDegrees" moves the camera (world space, after placement).
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <thread>

#include "log.h"
#include "renderer.h"
#include "sorter.h"
#include "splat_scene.h"

int renderTest(const std::string& file, const std::string& out, uint32_t w, uint32_t h) {
  try {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance inst;
    if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) throw std::runtime_error("vkCreateInstance");
    uint32_t n = 1;
    VkPhysicalDevice phys;
    vkEnumeratePhysicalDevices(inst, &n, &phys);
    if (!n) throw std::runtime_error("No Vulkan device");
    float prio = 1;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = 0;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    VkDevice dev;
    if (vkCreateDevice(phys, &dci, nullptr, &dev) != VK_SUCCESS) throw std::runtime_error("vkCreateDevice");

    Renderer r;
    r.init(inst, phys, dev, 0, 0);

    VkImageCreateInfo img{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    img.imageType = VK_IMAGE_TYPE_2D;
    img.format = VK_FORMAT_R8G8B8A8_UNORM;
    img.extent = {w, h, 1};
    img.mipLevels = img.arrayLayers = 1;
    img.samples = VK_SAMPLE_COUNT_1_BIT;
    img.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImage image;
    vkCreateImage(dev, &img, nullptr, &image);
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev, image, &req);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if (req.memoryTypeBits & (1u << i)) { ai.memoryTypeIndex = i; break; }
    VkDeviceMemory mem;
    vkAllocateMemory(dev, &ai, nullptr, &mem);
    vkBindImageMemory(dev, image, mem, 0);
    r.setTargets(0, {image}, VK_FORMAT_R8G8B8A8_UNORM, w, h, false);

    LoadProgress progress;
    auto t0 = std::chrono::steady_clock::now();
    std::shared_ptr<const SplatScene> scene(loadScene(file, openFile(file), progress));
    float loadS = std::chrono::duration<float>(std::chrono::steady_clock::now() - t0).count();
    LOGI("Loaded %zu splats in %.2f s (floor up %.2f, flipped %.2f)", scene->splats.size(), loadS,
         scene->stats.floorUp, scene->stats.floorFlipped);
    r.setScene(scene, 1);
    Sorter sorter;
    sorter.setScene(scene, 1);

    // Fly-mode placement, flipped (Y-down files), viewer at (0, 1.6, 0) looking down -Z.
    const SceneStats& s = scene->stats;
    Vec3 c = (s.lo + s.hi) * 0.5f;
    c = Vec3(c.x, -c.y, -c.z);
    float radius = length(s.hi - s.lo) / 2;
    Vec3 head(0, 1.6f, 0);
    Vec3 target = radius < 2.5f ? Vec3(0, 1.1f, -(radius + 0.7f)) : Vec3(0, 1.5f, 0);
    Mat4 model = Mat4::trs(target - c, Quat(), 1) * Mat4::trs({0, 0, 0}, Quat(1, 0, 0, 0), 1);

    float yaw = 0;
    if (const char* cam = getenv("SPLATQUEST_CAM")) sscanf(cam, "%f,%f,%f,%f", &head.x, &head.y, &head.z, &yaw);
    Quat rot = Quat::axisAngle({0, 1, 0}, yaw * 3.14159265f / 180.f);
    float half = 0.8f, vhalf = std::atan(std::tan(half) * float(h) / float(w));
    EyeView ev;
    ev.view = Mat4::trs(head, rot, 1).inverseTRS();
    ev.proj = Mat4::projection(-half, half, vhalf, -vhalf, 0.05f);
    ev.rect = {{0, 0}, {w, h}};

    Mat4 inv = model.inverseTRS();
    Sorter::View sv;
    sv.eye = inv.point(head);
    sv.forward = normalize(inv.dir(rot.rotate({0, 0, -1})));
    sv.pxPerUnit = float(w) / (2 * half);
    sv.budget = uint32_t(getenv("SPLATQUEST_BUDGET") ? atoi(getenv("SPLATQUEST_BUDGET")) : 1'000'000);
    sorter.request(sv);
    uint64_t probe = 0;
    while (!sorter.consume(probe, [](const uint32_t*, uint32_t, uint64_t) {}))
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    LOGI("Sort pass %.1f ms, %u splats kept", sorter.lastPassMs(), sorter.lastCount());

    r.beginFrame(sorter);
    EyeView both[2] = {ev, ev};
    r.project(both, model, 1.f, getenv("SPLATQUEST_MAXR") ? float(atof(getenv("SPLATQUEST_MAXR"))) : 512.f);
    r.drawEye(0, 0, ev, {});
    r.endFrame();
    auto px = r.readback(0, w, h);
    FILE* f = fopen(out.c_str(), "wb");
    if (!f) throw std::runtime_error("Can't write " + out);
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (size_t i = 0; i < size_t(w) * h; i++) fwrite(&px[i * 4], 1, 3, f);
    fclose(f);
    LOGI("Wrote %s (%u drawn)", out.c_str(), r.drawnSplats());
    r.destroy();
    vkDestroyImage(dev, image, nullptr);
    vkFreeMemory(dev, mem, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);
    return 0;
  } catch (const std::exception& e) {
    LOGE("%s", e.what());
    return 1;
  }
}
