// Headless check of the loader, sorter and renderer: draws one view with plain Vulkan (no
// OpenXR) and writes a PPM. Placement matches fly mode with the viewer standing at the origin.
// SPLATQUEST_CAM="x,y,z,yawDegrees" moves the camera (world space, after placement).
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <stdexcept>
#include <thread>

#include "accessories.h"
#include "avatar_model.h"
#include "ball.h"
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
    if (getenv("SPLATQUEST_BALLTEST")) {
      // Drop the ball from 1.2 m above the floor at the room's center, then throw it along +X and -Z.
      BallSim b;
      auto t0b = std::chrono::steady_clock::now();
      b.setScene(scene, true);
      LOGI("Ball grid built in %.0f ms", std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0b).count());
      float floorY = scene->stats.floorFlipped;
      Vec3 c = (scene->stats.lo + scene->stats.hi) * 0.5f;
      c = Vec3(c.x, -c.y, -c.z);
      for (Vec3 v0 : {Vec3(0, 0, 0), Vec3(6, 1, 0), Vec3(0, 1, -6)}) {
        b.pos = Vec3(c.x, floorY + 1.2f, c.z);
        b.vel = v0;
        b.asleep = false;
        b.wake();
        float minY = 1e9f, prevVy = 0;
        int bounces = 0;
        for (int i = 0; i < 72 * 6 && !b.asleep; i++) {
          b.step(1.f / 72, floorY);
          if (prevVy < -0.5f && b.vel.y > 0.2f) bounces++;
          prevVy = b.vel.y;
          minY = std::min(minY, b.pos.y);
          if (i % 36 == 0) LOGI("  t=%.1f pos %.2f %.2f %.2f vel %.2f %.2f %.2f", i / 72.f, b.pos.x, b.pos.y - floorY, b.pos.z, b.vel.x, b.vel.y, b.vel.z);
        }
        LOGI("Throw %.0f,%.0f,%.0f: bounces %d, lowest %.2f above floor, asleep %d at %.2f %.2f %.2f", v0.x, v0.y, v0.z, bounces,
             minY - floorY, b.asleep, b.pos.x, b.pos.y - floorY, b.pos.z);
      }
    }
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
    {
      // Floor pick check: look 45 degrees down from the camera.
      Vec3 hit;
      Vec3 dir = normalize(rot.rotate(Vec3(0, -1, -1)));
      if (raycastSplats(*scene, model, head, dir, hit)) LOGI("Floor ray hit at %.2f %.2f %.2f (world)", hit.x, hit.y, hit.z);
      else LOGI("Floor ray missed");
    }

    // SPLATQUEST_AVATAR=model.glb: draw it 1.6 m in front of the camera, facing it, with the
    // hands raised (checks loading, skinning and IK).
    std::unique_ptr<AvatarModel> avatar;
    std::unique_ptr<AvatarPose> pose;
    int handle = 0;
    if (const char* ap = getenv("SPLATQUEST_AVATAR")) {
      FILE* af = fopen(ap, "rb");
      if (!af) throw std::runtime_error(std::string("Can't open ") + ap);
      std::vector<uint8_t> bytes;
      uint8_t buf[65536];
      for (size_t n; (n = fread(buf, 1, sizeof buf, af)) > 0;) bytes.insert(bytes.end(), buf, buf + n);
      fclose(af);
      avatar = AvatarModel::load(bytes, ap);
      LOGI("Avatar %s: %zu vertices, %zu prims, %zu joints, %zu images, humanoid %d, eye %.2f of %.2f", ap,
           avatar->vertices.size(), avatar->prims.size(), avatar->palette.size(), avatar->images.size(), avatar->humanoid,
           avatar->eyeY - avatar->floorY, avatar->topY - avatar->floorY);
      handle = r.addAvatar(*avatar);
      pose = std::make_unique<AvatarPose>(avatar.get());
      Vec3 fwd = rot.rotate({0, 0, -1});
      BodyInput in;
      Quat facing = rot * Quat::axisAngle({0, 1, 0}, 3.14159265f);  // facing back at the camera
      if (getenv("SPLATQUEST_MIRROR")) facing = rot * Quat::axisAngle({0, 1, 0}, 0.35f);  // or at the mirror
      float dist = getenv("SPLATQUEST_AVATAR_DIST") ? float(atof(getenv("SPLATQUEST_AVATAR_DIST"))) : 1.6f;
      in.headPos = Vec3(head.x, 1.6f, head.z) + fwd * dist;
      if (getenv("SPLATQUEST_MIRROR")) in.headPos = in.headPos + rot.rotate({-0.55f, 0, 0});  // beside its reflection
      in.headRot = facing * Quat::axisAngle({1, 0, 0}, -0.15f);
      in.floorY = 0;
      in.eyeHeight = 1.55f;
      in.leftValid = in.rightValid = true;
      Vec3 right = facing.rotate({1, 0, 0}), afwd = facing.rotate({0, 0, -1});
      // Left hand waving up high, right hand held out in front.
      in.leftPos = in.headPos - right * 0.35f + Vec3(0, 0.15f, 0) + afwd * 0.15f;
      in.leftRot = facing * Quat::axisAngle({1, 0, 0}, 1.2f);
      in.rightPos = in.headPos + right * 0.25f + Vec3(0, -0.45f, 0) + afwd * 0.4f;
      in.rightRot = facing;
      pose->setHideHead(getenv("SPLATQUEST_MIRROR") != nullptr);
      for (int i = 0; i < 30; i++) pose->update(in, 1.f / 30);
    }

    // SPLATQUEST_WEAR="path-or-builtin|slot,scale,up,fwd,turn;...": what the avatar wears.
    // SPLATQUEST_MIRROR=dist: a mirror that far ahead; the avatar (head hidden, as for yourself) faces it.
    std::vector<AvatarDraw> draws;
    std::deque<std::vector<Mat4>> wearJoints;
    std::deque<std::unique_ptr<AvatarModel>> wearModels;
    bool mirrored = getenv("SPLATQUEST_MIRROR") != nullptr;
    if (pose) {
      draws.push_back({handle, &pose->joints(), {1, 1, 1, 1}, uint8_t(mirrored ? SEE_DIRECT : SEE_BOTH)});
      if (mirrored) draws.push_back({handle, &pose->fullJoints(), {1, 1, 1, 1}, SEE_MIRROR});
      std::string spec = getenv("SPLATQUEST_WEAR") ? getenv("SPLATQUEST_WEAR") : "";
      for (size_t p = 0; p < spec.size();) {
        size_t end = std::min(spec.find(';', p), spec.size()), bar = spec.find('|', p);
        std::string file = spec.substr(p, bar - p);
        WearItem item;
        if (!parseWearFit(spec.substr(bar + 1, end - bar - 1), item)) throw std::runtime_error("Bad SPLATQUEST_WEAR");
        p = end + 1;
        std::unique_ptr<AvatarModel> m = makeBuiltinAccessory(file);
        if (!m) {
          std::ifstream in(file, std::ios::binary);
          std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
          m = AvatarModel::load(b, file);
        }
        Mat4 base = wearMatrix(*m, item, pose->attach(item.slot));
        wearJoints.emplace_back();
        for (const Mat4& j : m->restJoints) wearJoints.back().push_back(base * j);
        AvatarDraw d{r.addAvatar(*m), &wearJoints.back()};
        if (mirrored && item.slot <= SLOT_NECK) d.visible = SEE_MIRROR;
        draws.push_back(d);
        wearModels.push_back(std::move(m));
      }
    }
    MirrorDraw mirror;
    std::vector<Prim> prims;
    if (mirrored) {
      mirror.center = Vec3(head.x, 1.03f, head.z) + rot.rotate({0, 0, -float(atof(getenv("SPLATQUEST_MIRROR")))});
      mirror.normal = rot.rotate({0, 0, 1});
      mirror.model = Mat4::trs3(mirror.center, rot, Vec3(1.1f, 1.9f, 1));
      // Green in front of the glass (seen twice), red behind it (only what sticks out past the edge).
      for (float side : {1.f, -1.f}) {
        Prim c;
        c.model = Mat4::trs(mirror.center + rot.rotate(Vec3(side > 0 ? 0.35f : 0.62f, side > 0 ? -0.5f : 0.4f, side * 0.4f)), rot, 0.2f);
        const float col[4] = {side > 0 ? 0.1f : 0.9f, side > 0 ? 0.9f : 0.1f, 0.1f, 1};
        std::copy(col, col + 4, c.color);
        prims.push_back(c);
      }
    }

    r.beginFrame(sorter);
    r.setAvatarDraws(draws);
    EyeView both[2] = {ev, ev};
    r.project(both, model, 1.f, getenv("SPLATQUEST_MAXR") ? float(atof(getenv("SPLATQUEST_MAXR"))) : 512.f);
    r.drawEye(0, 0, ev, prims, mirrored ? &mirror : nullptr);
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
