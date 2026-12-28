#include "app.h"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>

#include "log.h"
#include "net.h"

namespace {

#define XR_CHECK(x)                                                                   \
  do {                                                                                \
    XrResult r_ = (x);                                                                \
    if (XR_FAILED(r_)) throw std::runtime_error(std::string(#x) + " failed: " + std::to_string(int(r_))); \
  } while (0)

const char* kFrameControllerExt = "XR_VALVE_frame_controller_interaction";
constexpr float SNAP_TURN = 3.14159265f / 6;

enum SettingRow {
  ROW_MOVE = -1, ROW_GAIN = -2, ROW_BUDGET = -3, ROW_RES = -4, ROW_FLIP = -5, ROW_SIZE = -6,
  ROW_RESET = -7, ROW_RESCAN = -8, ROW_STORAGE = -9, ROW_QUIT = -10, ROW_FOV = -11, ROW_HZ = -12, ROW_AUTO = -13, ROW_FLOOR_PICK = -14, ROW_FLOOR = -15, ROW_BALL = -16, ROW_MIRROR = -17, ROW_NONE = -100,
};

const uint32_t kBudgets[] = {300'000, 500'000, 750'000, 1'000'000, 1'500'000, 2'000'000, 3'000'000};
const float kResolutions[] = {0.6f, 0.7f, 0.8f, 0.9f, 1.0f, 1.15f, 1.3f};
const int kFoveation[] = {0, 1, 2, 3};
const char* kFoveationNames[] = {"Off", "Low", "Medium", "High"};
const float kSizes[] = {0.8f, 0.9f, 1.0f, 1.1f, 1.25f};
const int kGains[] = {1, 2, 3, 5};

template <class T, size_t N>
T cycle(const T (&arr)[N], T cur, int dir) {
  size_t i = 0;
  for (size_t k = 0; k < N; k++)
    if (arr[k] == cur) i = k;
  return arr[(i + N + size_t(dir < 0 ? -1 : 1)) % N];
}

std::string fmtBytes(uint64_t b) {
  char buf[32];
  if (b >= (1ull << 30)) snprintf(buf, sizeof buf, "%.2f GB", double(b) / (1ull << 30));
  else snprintf(buf, sizeof buf, "%.0f MB", double(b) / (1ull << 20));
  return buf;
}

std::string fmtCount(uint64_t n) {
  char buf[32];
  if (n >= 1'000'000) snprintf(buf, sizeof buf, "%.2fM", double(n) / 1e6);
  else snprintf(buf, sizeof buf, "%.0fk", double(n) / 1e3);
  return buf;
}

bool isSplatFile(const std::string& n) {
  auto ends = [&](const char* s) {
    size_t l = strlen(s);
    if (n.size() < l) return false;
    for (size_t i = 0; i < l; i++)
      if (tolower(n[n.size() - l + i]) != s[i]) return false;
    return true;
  };
  return ends(".ply") || ends(".spz") || ends(".splat");
}

Vec3 toVec(const XrVector3f& v) { return {v.x, v.y, v.z}; }
Quat toQuat(const XrQuaternionf& q) { return {q.x, q.y, q.z, q.w}; }

// Keeps the `cap` splats with the largest weight (GPU buffer limit).
void trimScene(SplatScene& s, size_t cap) {
  if (s.splats.size() <= cap) return;
  std::vector<uint32_t> idx(s.splats.size());
  for (size_t i = 0; i < idx.size(); i++) idx[i] = uint32_t(i);
  std::nth_element(idx.begin(), idx.begin() + cap, idx.end(), [&](uint32_t a, uint32_t b) { return s.weight[a] > s.weight[b]; });
  idx.resize(cap);
  std::sort(idx.begin(), idx.end());
  for (size_t i = 0; i < cap; i++) {
    s.splats[i] = s.splats[idx[i]];
    s.weight[i] = s.weight[idx[i]];
  }
  s.splats.resize(cap);
  s.weight.resize(cap);
  s.splats.shrink_to_fit();
  s.weight.shrink_to_fit();
}

// Pulls "name" values out of serve.py's /splats/index.json.
std::vector<std::pair<std::string, uint64_t>> parseIndex(const std::string& json) {
  std::vector<std::pair<std::string, uint64_t>> out;
  size_t p = 0;
  while ((p = json.find("\"name\"", p)) != std::string::npos) {
    p = json.find('"', json.find(':', p) + 1);
    if (p == std::string::npos) break;
    std::string name;
    for (++p; p < json.size() && json[p] != '"'; p++) {
      if (json[p] == '\\' && p + 1 < json.size()) {
        char e = json[++p];
        if (e == 'u') { name += '?'; p += 4; }
        else name += e;
      } else {
        name += json[p];
      }
    }
    uint64_t size = 0;
    size_t sp = json.find("\"size\"", p);
    size_t next = json.find("\"name\"", p);
    if (sp != std::string::npos && (next == std::string::npos || sp < next))
      size = strtoull(json.c_str() + json.find(':', sp) + 1, nullptr, 10);
    out.push_back({name, size});
  }
  return out;
}

}  // namespace

// ------------------------------------------------------------------ settings

void Settings::load(const std::string& path) {
  std::ifstream f(path);
  std::string line;
  while (std::getline(f, line)) {
    size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    set(line.substr(0, eq), line.substr(eq + 1));
  }
}

void Settings::set(const std::string& k, const std::string& v) {
  if (k == "walk") walk = v == "1";
  else if (k == "walkGain") walkGain = std::max(1, atoi(v.c_str()));
  else if (k == "budget") budget = uint32_t(std::max(100000L, atol(v.c_str())));
  else if (k == "resolution") resolution = std::clamp(float(atof(v.c_str())), 0.4f, 1.3f);
  else if (k == "flip") flip = v == "1";
  else if (k == "splatScale") splatScale = std::clamp(float(atof(v.c_str())), 0.5f, 2.f);
  else if (k == "server") server = v;
  else if (k == "servers") {
    servers.clear();
    for (size_t p = 0; p < v.size() && servers.size() < 6;) {
      size_t end = std::min(v.find(',', p), v.size());
      if (end > p) servers.push_back(v.substr(p, end - p));
      p = end + 1;
    }
  }
  else if (k == "name") name = v.substr(0, 40);
  else if (k == "color") color = std::clamp(atoi(v.c_str()), 0, 7);
  else if (k == "avatar") avatar = v;
  else if (k == "wear") {
    // slot,scale,up,fwd,turn,location
    size_t p = 0;
    for (int i = 0; i < 5 && p != std::string::npos; i++) p = v.find(',', p + (i ? 1 : 0));
    WearItem w;
    if (p != std::string::npos && parseWearFit(v.substr(0, p), w) && wear.size() < MAX_WORN) {
      w.location = v.substr(p + 1);
      if (!w.location.empty()) wear.push_back(w);
    }
  }
  else if (k == "showBody") showBody = v == "1";
  else if (k == "voice") voice = v == "1";
  else if (k.rfind("floor:", 0) == 0) floorAdjust[k.substr(6)] = std::clamp(float(atof(v.c_str())), -5.f, 5.f);
  else if (k == "eyeHeight") eyeHeight = std::clamp(float(atof(v.c_str())), 0.8f, 2.2f);
  else if (k == "foveation") foveation = std::clamp(atoi(v.c_str()), 0, 3);
  else if (k == "autoQuality") autoQuality = v == "1";
  else if (k == "maxRadius") maxRadius = std::clamp(float(atof(v.c_str())), 32.f, 2048.f);
  else if (k == "refresh") refresh = std::clamp(atoi(v.c_str()), 60, 144);
}

void Settings::save(const std::string& path) const {
  std::ofstream f(path);
  f << "walk=" << (walk ? 1 : 0) << "\nwalkGain=" << walkGain << "\nbudget=" << budget
    << "\nresolution=" << resolution << "\nflip=" << (flip ? 1 : 0) << "\nsplatScale=" << splatScale
    << "\nserver=" << server << "\nfoveation=" << foveation << "\nrefresh=" << refresh
    << "\nautoQuality=" << (autoQuality ? 1 : 0) << "\nname=" << name << "\ncolor=" << color
    << "\navatar=" << avatar << "\nshowBody=" << (showBody ? 1 : 0) << "\nvoice=" << (voice ? 1 : 0) << "\neyeHeight=" << eyeHeight << "\n";
  if (!servers.empty()) {
    f << "servers=";
    for (size_t i = 0; i < servers.size(); i++) f << (i ? "," : "") << servers[i];
    f << "\n";
  }
  for (const WearItem& w : wear) f << "wear=" << wearFit(w) << "," << w.location << "\n";
  for (auto& [name, adj] : floorAdjust)
    if (name.find('=') == std::string::npos && name.find('\n') == std::string::npos) f << "floor:" << name << "=" << adj << "\n";
}

// ------------------------------------------------------------------ lifecycle

App::App(PlatformHooks hooks) : hooks_(std::move(hooks)) {
  settings_.load(hooks_.settingsPath);
  for (const std::string& o : hooks_.overrides) {
    size_t eq = o.find('=');
    if (eq != std::string::npos) settings_.set(o.substr(0, eq), o.substr(eq + 1));
  }
}

App::~App() { shutdown(); }

double App::now() const {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void App::run() {
  initXr();
  initActions();
  initSwapchains();
  refreshLibrary();
  initTogether();
  if (!hooks_.openOnStart.empty()) {
    LibraryEntry e;
    e.location = hooks_.openOnStart;
    e.name = e.location.substr(e.location.find_last_of('/') + 1);
    e.remote = e.location.rfind("http://", 0) == 0;
    startLoad(e);
    menuOpen_ = false;
  }
  buildRows();
  while (!quit_) {
    if (!hooks_.poll(!running_)) break;
    if (!pollEvents()) break;
    if (running_) frame();
  }
  if (session_ && running_) xrRequestExitSession(session_);
}

void App::initXr() {
  uint32_t n = 0;
  XR_CHECK(xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr));
  std::vector<XrExtensionProperties> exts(n, {XR_TYPE_EXTENSION_PROPERTIES});
  XR_CHECK(xrEnumerateInstanceExtensionProperties(nullptr, n, &n, exts.data()));
  auto has = [&](const char* name) {
    for (auto& e : exts)
      if (strcmp(e.extensionName, name) == 0) return true;
    return false;
  };
  std::vector<const char*> enable = hooks_.extensions;
  if (!has(XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME)) throw std::runtime_error("OpenXR runtime has no Vulkan support");
  enable.push_back(XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME);
  if ((hasLocalFloor_ = has(XR_EXT_LOCAL_FLOOR_EXTENSION_NAME))) enable.push_back(XR_EXT_LOCAL_FLOOR_EXTENSION_NAME);
  if ((hasFormatList_ = has(XR_KHR_VULKAN_SWAPCHAIN_FORMAT_LIST_EXTENSION_NAME)))
    enable.push_back(XR_KHR_VULKAN_SWAPCHAIN_FORMAT_LIST_EXTENSION_NAME);
  if ((hasFrameController_ = has(kFrameControllerExt))) enable.push_back(kFrameControllerExt);
  hasFoveation_ = has(XR_FB_FOVEATION_EXTENSION_NAME) && has(XR_FB_FOVEATION_CONFIGURATION_EXTENSION_NAME) &&
                  has(XR_FB_FOVEATION_VULKAN_EXTENSION_NAME) && has(XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME);
  if (hasFoveation_)
    for (const char* e : {XR_FB_FOVEATION_EXTENSION_NAME, XR_FB_FOVEATION_CONFIGURATION_EXTENSION_NAME,
                          XR_FB_FOVEATION_VULKAN_EXTENSION_NAME, XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME})
      enable.push_back(e);
  if ((hasRefresh_ = has(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME))) enable.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
  if ((hasPerfSettings_ = has(XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME))) enable.push_back(XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME);

  XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
  ci.next = hooks_.instanceNext;
  strcpy(ci.applicationInfo.applicationName, "SplatQuest");
  ci.applicationInfo.applicationVersion = 1;
  strcpy(ci.applicationInfo.engineName, "SplatQuest");
  ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
  ci.enabledExtensionCount = uint32_t(enable.size());
  ci.enabledExtensionNames = enable.data();
  XR_CHECK(xrCreateInstance(&ci, &instance_));
  XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
  xrGetInstanceProperties(instance_, &ip);
  LOGI("OpenXR runtime: %s (local_floor %d, format_list %d, frame_controller %d, foveation %d, refresh %d)",
       ip.runtimeName, hasLocalFloor_, hasFormatList_, hasFrameController_, hasFoveation_, hasRefresh_);

  XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
  sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
  XR_CHECK(xrGetSystem(instance_, &sgi, &system_));

  PFN_xrGetVulkanGraphicsRequirements2KHR getReqs;
  PFN_xrCreateVulkanInstanceKHR createVkInstance;
  PFN_xrGetVulkanGraphicsDevice2KHR getVkDevice;
  PFN_xrCreateVulkanDeviceKHR createVkDevice;
  xrGetInstanceProcAddr(instance_, "xrGetVulkanGraphicsRequirements2KHR", reinterpret_cast<PFN_xrVoidFunction*>(&getReqs));
  xrGetInstanceProcAddr(instance_, "xrCreateVulkanInstanceKHR", reinterpret_cast<PFN_xrVoidFunction*>(&createVkInstance));
  xrGetInstanceProcAddr(instance_, "xrGetVulkanGraphicsDevice2KHR", reinterpret_cast<PFN_xrVoidFunction*>(&getVkDevice));
  xrGetInstanceProcAddr(instance_, "xrCreateVulkanDeviceKHR", reinterpret_cast<PFN_xrVoidFunction*>(&createVkDevice));
  XrGraphicsRequirementsVulkan2KHR reqs{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
  XR_CHECK(getReqs(instance_, system_, &reqs));

  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "SplatQuest";
  app.apiVersion = VK_API_VERSION_1_1;
  VkInstanceCreateInfo vci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  vci.pApplicationInfo = &app;
  XrVulkanInstanceCreateInfoKHR xvci{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
  xvci.systemId = system_;
  xvci.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
  xvci.vulkanCreateInfo = &vci;
  VkResult vr;
  XR_CHECK(createVkInstance(instance_, &xvci, &vkInstance_, &vr));
  if (vr != VK_SUCCESS) throw std::runtime_error("vkCreateInstance failed");

  XrVulkanGraphicsDeviceGetInfoKHR dgi{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
  dgi.systemId = system_;
  dgi.vulkanInstance = vkInstance_;
  XR_CHECK(getVkDevice(instance_, &dgi, &vkPhys_));

  uint32_t qn = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(vkPhys_, &qn, nullptr);
  std::vector<VkQueueFamilyProperties> qf(qn);
  vkGetPhysicalDeviceQueueFamilyProperties(vkPhys_, &qn, qf.data());
  queueFamily_ = UINT32_MAX;
  for (uint32_t i = 0; i < qn; i++)
    if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { queueFamily_ = i; break; }
  if (queueFamily_ == UINT32_MAX) throw std::runtime_error("No graphics queue");
  float prio = 1;
  VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qci.queueFamilyIndex = queueFamily_;
  qci.queueCount = 1;
  qci.pQueuePriorities = &prio;
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;
  // Foveated rendering needs fragment density maps on the Vulkan side too.
  VkPhysicalDeviceFragmentDensityMapFeaturesEXT fdmFeat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT};
  const char* fdmExt = VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME;
  if (hasFoveation_) {
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.pNext = &fdmFeat;
    vkGetPhysicalDeviceFeatures2(vkPhys_, &f2);
    uint32_t en = 0;
    vkEnumerateDeviceExtensionProperties(vkPhys_, nullptr, &en, nullptr);
    std::vector<VkExtensionProperties> dexts(en);
    vkEnumerateDeviceExtensionProperties(vkPhys_, nullptr, &en, dexts.data());
    bool ext = std::any_of(dexts.begin(), dexts.end(), [&](auto& e) { return strcmp(e.extensionName, fdmExt) == 0; });
    if (ext && fdmFeat.fragmentDensityMap) {
      fdmFeat.fragmentDensityMapDynamic = VK_FALSE;
      fdmFeat.fragmentDensityMapNonSubsampledImages = VK_FALSE;
      dci.pNext = &fdmFeat;
      dci.enabledExtensionCount = 1;
      dci.ppEnabledExtensionNames = &fdmExt;
    } else {
      hasFoveation_ = false;
    }
  }
  XrVulkanDeviceCreateInfoKHR xdci{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
  xdci.systemId = system_;
  xdci.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
  xdci.vulkanPhysicalDevice = vkPhys_;
  xdci.vulkanCreateInfo = &dci;
  XR_CHECK(createVkDevice(instance_, &xdci, &vkDevice_, &vr));
  if (vr != VK_SUCCESS) throw std::runtime_error("vkCreateDevice failed");
  renderer_.init(vkInstance_, vkPhys_, vkDevice_, queueFamily_, 0);

  XrGraphicsBindingVulkan2KHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
  binding.instance = vkInstance_;
  binding.physicalDevice = vkPhys_;
  binding.device = vkDevice_;
  binding.queueFamilyIndex = queueFamily_;
  binding.queueIndex = 0;
  XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
  sci.next = &binding;
  sci.systemId = system_;
  XR_CHECK(xrCreateSession(instance_, &sci, &session_));

  uint32_t sn = 0;
  xrEnumerateReferenceSpaces(session_, 0, &sn, nullptr);
  std::vector<XrReferenceSpaceType> spaces(sn);
  xrEnumerateReferenceSpaces(session_, sn, &sn, spaces.data());
  auto hasSpace = [&](XrReferenceSpaceType t) { return std::find(spaces.begin(), spaces.end(), t) != spaces.end(); };
  XrReferenceSpaceCreateInfo rci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  rci.poseInReferenceSpace.orientation.w = 1;
  if (hasLocalFloor_ && hasSpace(XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR_EXT)) {
    rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR_EXT;
  } else if (hasSpace(XR_REFERENCE_SPACE_TYPE_STAGE)) {
    rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
  } else {
    rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    floorOffset_ = 1.6f;
  }
  LOGI("Reference space %d", int(rci.referenceSpaceType));
  XR_CHECK(xrCreateReferenceSpace(session_, &rci, &appSpace_));
  rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
  XR_CHECK(xrCreateReferenceSpace(session_, &rci, &viewSpace_));
}

void App::initActions() {
  XrActionSetCreateInfo asci{XR_TYPE_ACTION_SET_CREATE_INFO};
  strcpy(asci.actionSetName, "main");
  strcpy(asci.localizedActionSetName, "Main");
  XR_CHECK(xrCreateActionSet(instance_, &asci, &actionSet_));
  xrStringToPath(instance_, "/user/hand/left", &hands_[0].path);
  xrStringToPath(instance_, "/user/hand/right", &hands_[1].path);
  XrPath both[2] = {hands_[0].path, hands_[1].path};
  auto make = [&](XrAction& a, const char* name, XrActionType type) {
    XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
    ci.actionType = type;
    strcpy(ci.actionName, name);
    strcpy(ci.localizedActionName, name);
    ci.countSubactionPaths = 2;
    ci.subactionPaths = both;
    XR_CHECK(xrCreateAction(actionSet_, &ci, &a));
  };
  make(aPose_, "grip", XR_ACTION_TYPE_POSE_INPUT);
  make(aAim_, "aim", XR_ACTION_TYPE_POSE_INPUT);
  make(aTrigger_, "trigger", XR_ACTION_TYPE_FLOAT_INPUT);
  make(aSqueeze_, "squeeze", XR_ACTION_TYPE_FLOAT_INPUT);
  make(aStick_, "stick", XR_ACTION_TYPE_VECTOR2F_INPUT);
  make(aStickClick_, "stick_click", XR_ACTION_TYPE_BOOLEAN_INPUT);
  make(aPrimary_, "primary", XR_ACTION_TYPE_BOOLEAN_INPUT);
  make(aSecondary_, "secondary", XR_ACTION_TYPE_BOOLEAN_INPUT);
  make(aMenu_, "menu", XR_ACTION_TYPE_BOOLEAN_INPUT);

  using Binds = std::vector<std::pair<XrAction, std::string>>;
  auto suggest = [&](const char* profile, const Binds& binds) {
    std::vector<XrActionSuggestedBinding> sb;
    for (auto& b : binds) {
      XrPath p;
      xrStringToPath(instance_, b.second.c_str(), &p);
      sb.push_back({b.first, p});
    }
    XrPath prof;
    xrStringToPath(instance_, profile, &prof);
    XrInteractionProfileSuggestedBinding s{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    s.interactionProfile = prof;
    s.countSuggestedBindings = uint32_t(sb.size());
    s.suggestedBindings = sb.data();
    XrResult r = xrSuggestInteractionProfileBindings(instance_, &s);
    if (XR_FAILED(r)) LOGE("Bindings for %s rejected (%d)", profile, int(r));
  };
  // Poses, trigger, grip and stick on both hands.
  auto common = [&](const char* trigger, const char* squeeze, bool stick) {
    Binds b;
    for (std::string h : {"/user/hand/left", "/user/hand/right"}) {
      b.push_back({aPose_, h + "/input/grip/pose"});
      b.push_back({aAim_, h + "/input/aim/pose"});
      b.push_back({aTrigger_, h + trigger});
      if (squeeze) b.push_back({aSqueeze_, h + squeeze});
      if (stick) {
        b.push_back({aStick_, h + "/input/thumbstick"});
        b.push_back({aStickClick_, h + "/input/thumbstick/click"});
      }
    }
    return b;
  };

  {
    auto b = common("/input/trigger/value", "/input/squeeze/value", true);
    b.push_back({aPrimary_, "/user/hand/right/input/a/click"});
    b.push_back({aSecondary_, "/user/hand/right/input/b/click"});
    b.push_back({aPrimary_, "/user/hand/left/input/x/click"});
    b.push_back({aSecondary_, "/user/hand/left/input/y/click"});
    b.push_back({aMenu_, "/user/hand/left/input/menu/click"});
    suggest("/interaction_profiles/oculus/touch_controller", b);
  }
  if (hasFrameController_) {
    auto b = common("/input/trigger/value", "/input/squeeze/value", true);
    b.push_back({aPrimary_, "/user/hand/right/input/a/click"});
    b.push_back({aSecondary_, "/user/hand/right/input/b/click"});
    b.push_back({aMenu_, "/user/hand/right/input/menu/click"});
    b.push_back({aMenu_, "/user/hand/left/input/view/click"});
    suggest("/interaction_profiles/valve/frame_controller_valve", b);
  }
  {
    auto b = common("/input/trigger/value", "/input/squeeze/value", true);
    b.push_back({aPrimary_, "/user/hand/right/input/a/click"});
    b.push_back({aSecondary_, "/user/hand/right/input/b/click"});
    b.push_back({aPrimary_, "/user/hand/left/input/a/click"});
    b.push_back({aSecondary_, "/user/hand/left/input/b/click"});
    suggest("/interaction_profiles/valve/index_controller", b);
  }
  {
    auto b = common("/input/select/click", nullptr, false);
    b.push_back({aMenu_, "/user/hand/left/input/menu/click"});
    b.push_back({aMenu_, "/user/hand/right/input/menu/click"});
    suggest("/interaction_profiles/khr/simple_controller", b);
  }

  for (Hand& h : hands_) {
    XrActionSpaceCreateInfo sci{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    sci.subactionPath = h.path;
    sci.poseInActionSpace.orientation.w = 1;
    sci.action = aPose_;
    XR_CHECK(xrCreateActionSpace(session_, &sci, &h.gripSpace));
    sci.action = aAim_;
    XR_CHECK(xrCreateActionSpace(session_, &sci, &h.aimSpace));
  }
  XrSessionActionSetsAttachInfo ai{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
  ai.countActionSets = 1;
  ai.actionSets = &actionSet_;
  XR_CHECK(xrAttachSessionActionSets(session_, &ai));
}

void App::initSwapchains() {
  uint32_t n = 0;
  XR_CHECK(xrEnumerateViewConfigurationViews(instance_, system_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &n, nullptr));
  viewConfigs_.assign(n, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
  XR_CHECK(xrEnumerateViewConfigurationViews(instance_, system_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, n, &n, viewConfigs_.data()));
  if (n != 2) throw std::runtime_error("Expected two views");
  // The resolution setting scales the swapchain itself (not a sub-rectangle), so the foveated
  // region stays centred on the lens.
  const XrViewConfigurationView& vc = viewConfigs_[0];
  swW_ = std::min(vc.maxImageRectWidth, uint32_t(float(vc.recommendedImageRectWidth) * settings_.resolution)) & ~1u;
  swH_ = std::min(vc.maxImageRectHeight, uint32_t(float(vc.recommendedImageRectHeight) * settings_.resolution)) & ~1u;

  uint32_t fn = 0;
  XR_CHECK(xrEnumerateSwapchainFormats(session_, 0, &fn, nullptr));
  std::vector<int64_t> formats(fn);
  XR_CHECK(xrEnumerateSwapchainFormats(session_, fn, &fn, formats.data()));
  struct Choice { VkFormat storage, view; };
  // Splats were trained blending sRGB values, so we want to write raw sRGB bytes: an sRGB
  // swapchain (so the compositor decodes it) seen through a UNORM view.
  const Choice prefs[] = {{VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM},
                          {VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM}};
  VkFormat storage = VK_FORMAT_UNDEFINED, view = VK_FORMAT_UNDEFINED;
  for (const Choice& c : prefs)
    if (std::find(formats.begin(), formats.end(), int64_t(c.storage)) != formats.end()) {
      storage = c.storage;
      view = c.view;
      break;
    }
  bool linear = false;
  if (storage == VK_FORMAT_UNDEFINED) {
    storage = view = VkFormat(formats[0]);
    linear = true;
  }
  // XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT is core, so the UNORM view works without
  // XR_KHR_vulkan_swapchain_format_list; the list is only a hint for the runtime.
  LOGI("Swapchain %ux%u format %d view %d linear %d", swW_, swH_, int(storage), int(view), linear);

  for (int eye = 0; eye < 2; eye++) {
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    ci.format = storage;
    ci.sampleCount = 1;
    ci.width = swW_;
    ci.height = swH_;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    VkFormat list[2] = {storage, view};
    XrVulkanSwapchainFormatListCreateInfoKHR fl{XR_TYPE_VULKAN_SWAPCHAIN_FORMAT_LIST_CREATE_INFO_KHR};
    XrSwapchainCreateInfoFoveationFB fov{XR_TYPE_SWAPCHAIN_CREATE_INFO_FOVEATION_FB};
    const void** tail = &ci.next;
    if (view != storage) ci.usageFlags |= XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT;
    if (view != storage && hasFormatList_) {
      fl.viewFormatCount = 2;
      fl.viewFormats = list;
      *tail = &fl;
      tail = const_cast<const void**>(&fl.next);
    }
    if (hasFoveation_) {
      fov.flags = XR_SWAPCHAIN_CREATE_FOVEATION_FRAGMENT_DENSITY_MAP_BIT_FB;
      *tail = &fov;
    }
    XR_CHECK(xrCreateSwapchain(session_, &ci, &swapchains_[eye]));
    uint32_t in = 0;
    XR_CHECK(xrEnumerateSwapchainImages(swapchains_[eye], 0, &in, nullptr));
    std::vector<XrSwapchainImageVulkan2KHR> imgs(in, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
    std::vector<XrSwapchainImageFoveationVulkanFB> fdm(in, {XR_TYPE_SWAPCHAIN_IMAGE_FOVEATION_VULKAN_FB});
    if (hasFoveation_)
      for (uint32_t i = 0; i < in; i++) imgs[i].next = &fdm[i];
    XR_CHECK(xrEnumerateSwapchainImages(swapchains_[eye], in, &in, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data())));
    std::vector<VkImage> vk, maps;
    for (auto& i : imgs) vk.push_back(i.image);
    if (hasFoveation_)
      for (auto& f : fdm)
        if (f.image) maps.push_back(f.image);
    if (eye == 0 && !maps.empty()) LOGI("Foveation density map %ux%u", fdm[0].width, fdm[0].height);
    renderer_.setTargets(eye, vk, view, swW_, swH_, linear, maps);
  }
  applyFoveation();
}

void App::destroySwapchains() {
  for (int eye = 0; eye < 2; eye++) {
    renderer_.clearTarget(eye);
    if (swapchains_[eye]) xrDestroySwapchain(swapchains_[eye]);
    swapchains_[eye] = XR_NULL_HANDLE;
  }
}

void App::applyFoveation() {
  if (!hasFoveation_) return;
  PFN_xrCreateFoveationProfileFB create;
  PFN_xrDestroyFoveationProfileFB destroy;
  PFN_xrUpdateSwapchainFB update;
  xrGetInstanceProcAddr(instance_, "xrCreateFoveationProfileFB", reinterpret_cast<PFN_xrVoidFunction*>(&create));
  xrGetInstanceProcAddr(instance_, "xrDestroyFoveationProfileFB", reinterpret_cast<PFN_xrVoidFunction*>(&destroy));
  xrGetInstanceProcAddr(instance_, "xrUpdateSwapchainFB", reinterpret_cast<PFN_xrVoidFunction*>(&update));
  XrFoveationLevelProfileCreateInfoFB level{XR_TYPE_FOVEATION_LEVEL_PROFILE_CREATE_INFO_FB};
  level.level = XrFoveationLevelFB(settings_.foveation);
  level.verticalOffset = 0;
  level.dynamic = XR_FOVEATION_DYNAMIC_DISABLED_FB;
  XrFoveationProfileCreateInfoFB pci{XR_TYPE_FOVEATION_PROFILE_CREATE_INFO_FB};
  pci.next = &level;
  XrFoveationProfileFB profile;
  XrResult r = create(session_, &pci, &profile);
  if (XR_FAILED(r)) {
    LOGE("xrCreateFoveationProfileFB: %d", int(r));
    return;
  }
  for (XrSwapchain sc : swapchains_) {
    XrSwapchainStateFoveationFB st{XR_TYPE_SWAPCHAIN_STATE_FOVEATION_FB};
    st.profile = profile;
    r = update(sc, reinterpret_cast<XrSwapchainStateBaseHeaderFB*>(&st));
    LOGI("Foveation level %d: %d", settings_.foveation, int(r));
  }
  if (foveationProfile_) destroy(foveationProfile_);
  foveationProfile_ = profile;
}

void App::shutdown() {
  stopWorker();
  if (loader_.joinable()) {
    progress_.cancel = true;
    loader_.join();
  }
  renderer_.destroy();
  for (auto& s : swapchains_)
    if (s) xrDestroySwapchain(s);
  if (session_) xrDestroySession(session_);
  if (vkDevice_) vkDestroyDevice(vkDevice_, nullptr);
  if (vkInstance_) vkDestroyInstance(vkInstance_, nullptr);
  if (instance_) xrDestroyInstance(instance_);
  session_ = XR_NULL_HANDLE;
  vkDevice_ = VK_NULL_HANDLE;
  vkInstance_ = VK_NULL_HANDLE;
  instance_ = XR_NULL_HANDLE;
}

bool App::pollEvents() {
  XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
  while (xrPollEvent(instance_, &ev) == XR_SUCCESS) {
    if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
      auto* e = reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
      state_ = e->state;
      LOGI("Session state %d", int(state_));
      if (state_ == XR_SESSION_STATE_READY) {
        XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
        bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        XR_CHECK(xrBeginSession(session_, &bi));
        running_ = true;
        if (hasPerfSettings_) {
          // Splats are GPU-heavy: ask for sustained high clocks (the CPU sorter benefits too).
          PFN_xrPerfSettingsSetPerformanceLevelEXT setLevel;
          xrGetInstanceProcAddr(instance_, "xrPerfSettingsSetPerformanceLevelEXT", reinterpret_cast<PFN_xrVoidFunction*>(&setLevel));
          setLevel(session_, XR_PERF_SETTINGS_DOMAIN_GPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
          setLevel(session_, XR_PERF_SETTINGS_DOMAIN_CPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
        }
        if (hasRefresh_) {
          PFN_xrEnumerateDisplayRefreshRatesFB enumRates;
          PFN_xrRequestDisplayRefreshRateFB request;
          xrGetInstanceProcAddr(instance_, "xrEnumerateDisplayRefreshRatesFB", reinterpret_cast<PFN_xrVoidFunction*>(&enumRates));
          xrGetInstanceProcAddr(instance_, "xrRequestDisplayRefreshRateFB", reinterpret_cast<PFN_xrVoidFunction*>(&request));
          uint32_t rn = 0;
          enumRates(session_, 0, &rn, nullptr);
          refreshRates_.resize(rn);
          enumRates(session_, rn, &rn, refreshRates_.data());
          std::string rates;
          for (float r : refreshRates_) rates += std::to_string(int(r)) + " ";
          for (float r : refreshRates_)
            if (std::fabs(r - float(settings_.refresh)) < 1) {
              LOGI("Refresh rates %s-> request %d: %d", rates.c_str(), int(r), int(request(session_, r)));
            }
          buildRows();
        }
      } else if (state_ == XR_SESSION_STATE_FOCUSED && hasRefresh_) {
        // Quest applies a rate requested before focus only sometimes; ask again.
        PFN_xrRequestDisplayRefreshRateFB request;
        PFN_xrGetDisplayRefreshRateFB get;
        xrGetInstanceProcAddr(instance_, "xrRequestDisplayRefreshRateFB", reinterpret_cast<PFN_xrVoidFunction*>(&request));
        xrGetInstanceProcAddr(instance_, "xrGetDisplayRefreshRateFB", reinterpret_cast<PFN_xrVoidFunction*>(&get));
        XrResult rr = request(session_, float(settings_.refresh));
        float cur = 0;
        get(session_, &cur);
        if (cur > 0) refreshHz_ = cur;
        LOGI("Focused: requested %d Hz (%d), now %.0f Hz", settings_.refresh, int(rr), cur);
      } else if (state_ == XR_SESSION_STATE_STOPPING) {
        xrEndSession(session_);
        running_ = false;
      } else if (state_ == XR_SESSION_STATE_EXITING || state_ == XR_SESSION_STATE_LOSS_PENDING) {
        return false;
      }
    } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
      return false;
    }
    ev = {XR_TYPE_EVENT_DATA_BUFFER};
  }
  return true;
}

// ------------------------------------------------------------------ per frame

void App::frame() {
  if (swapchainsDirty_) {
    swapchainsDirty_ = false;
    destroySwapchains();
    initSwapchains();
  }
  XrFrameState fs{XR_TYPE_FRAME_STATE};
  XR_CHECK(xrWaitFrame(session_, nullptr, &fs));
  XR_CHECK(xrBeginFrame(session_, nullptr));
  XrTime t = fs.predictedDisplayTime;
  // Target rate for Auto quality: the display's refresh rate when the runtime tells us. The
  // predicted period alone can't be trusted: under reprojection (SteamVR) it doubles, which
  // would make a half-rate app look on target.
  if (refreshHz_ > 0) displayHz_ = refreshHz_;
  else if (fs.predictedDisplayPeriod > 0) displayHz_ = float(1e9 / double(fs.predictedDisplayPeriod));
  float dt = lastTime_ ? std::clamp(float(double(t - lastTime_) * 1e-9), 0.f, 0.1f) : 0.f;
  // Frames actually shown per second, over half-second windows.
  fpsFrames_++;
  fpsTime_ += dt;
  if (fpsTime_ >= 0.5f) {
    fps_ = float(fpsFrames_) / fpsTime_;
    fpsFrames_ = 0;
    fpsTime_ = 0;
  }
  lastTime_ = t;
  static double lastLog = 0;
  if (scene_ && now() - lastLog > 5) {
    lastLog = now();
    float loudest = 0;
    for (auto& [id, p] : peers_) loudest = std::max(loudest, voice_.level(id));
    LOGI("voice %d/%d mic %.2f peers %.2f | head %d room %d | perf: %.0f fps (display %.0f), %u drawn, sort %.0f ms, budget %u, res %.2f, radius cap %.0f",
         int(voice_.running()), int(voice_.talking()), voice_.micLevel(), loudest, int(headValid_), int(roomClient_.active()), fps_,
         displayHz_, renderer_.drawnSplats(), sorter_.lastPassMs(), settings_.autoQuality ? std::min(budgetCap_, settings_.budget) : settings_.budget, settings_.resolution,
         settings_.autoQuality ? radiusCap_ : settings_.maxRadius);
  }

  syncInput(t);
  update(dt, t);

  XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO};
  vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
  vli.displayTime = t;
  vli.space = appSpace_;
  XrViewState vs{XR_TYPE_VIEW_STATE};
  XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
  uint32_t vn = 0;
  XR_CHECK(xrLocateViews(session_, &vli, &vs, 2, &vn, views));
  bool viewsOk = (vs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) && (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);

  XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
  XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
  const XrCompositionLayerBaseHeader* layers[1] = {reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer)};
  bool render = fs.shouldRender && viewsOk;

  if (render) {
    Mat4 model = sceneModel();
    uint32_t rw = swW_, rh = swH_;

    // Ask the sorter for the next order from the midpoint between the eyes.
    if (scene_) {
      Mat4 inv = model.inverseTRS();
      Vec3 eyeMid = (toVec(views[0].pose.position) + toVec(views[1].pose.position)) * 0.5f + Vec3(0, floorOffset_, 0);
      Vec3 fwd = toQuat(views[0].pose.orientation).rotate({0, 0, -1});
      Sorter::View sv;
      sv.eye = inv.point(eyeMid);
      sv.forward = normalize(inv.dir(fwd));
      sv.pxPerUnit = float(rw) / (views[0].fov.angleRight - views[0].fov.angleLeft);
      sv.budget = settings_.autoQuality ? std::min(budgetCap_, settings_.budget) : settings_.budget;
      sorter_.request(sv);
    }

    std::vector<Prim> prims;
    std::vector<AvatarDraw> avatarDraws;
    bool hideControllers = false;
    wearJoints_.clear();
    togetherDrawables(prims, avatarDraws, hideControllers);
    ballDrawables(avatarDraws);
    MirrorDraw mirror;
    bool haveMirror = mirrorDrawable(mirror, prims);
    const float handColor[2][4] = {{0.42f, 0.66f, 1.f, 1.f}, {1.f, 0.54f, 0.4f, 1.f}};
    for (int i = 0; i < 2; i++) {
      const Hand& h = hands_[i];
      if (!h.gripValid || hideControllers) continue;
      Prim p;
      p.model = Mat4::trs(h.gripPos, h.gripRot, 1) * Mat4::trs({0, 0, 0.02f}, Quat(), 1);
      // non-uniform scale for the controller block
      Mat4 s = Mat4::identity();
      s.at(0, 0) = 0.035f; s.at(1, 1) = 0.035f; s.at(2, 2) = 0.11f;
      p.model = p.model * s;
      memcpy(p.color, handColor[i], sizeof p.color);
      p.visible = SEE_DIRECT;
      prims.push_back(p);
    }
    if (floorPick_ && !menuOpen_) {
      const Hand& h = hands_[pointerHand_];
      if (h.aimValid) {
        Prim l;
        Mat4 s = Mat4::identity();
        s.at(0, 0) = 0.004f; s.at(1, 1) = 0.004f; s.at(2, 2) = 6.f;
        l.model = Mat4::trs(h.aimPos, h.aimRot, 1) * Mat4::trs({0, 0, -3.f}, Quat(), 1) * s;
        float c[4] = {0.5f, 1.f, 0.55f, 1.f};
        l.visible = SEE_DIRECT;
        memcpy(l.color, c, sizeof c);
        prims.push_back(l);
      }
    }
    if (menuOpen_) {
      Prim q;
      q.quad = true;
      q.model = Mat4::trs(menuPos_, menuRot_, menuSize_);
      float white[4] = {1, 1, 1, 1};
      memcpy(q.color, white, sizeof white);
      prims.push_back(q);
      const Hand& h = hands_[pointerHand_];
      if (h.aimValid) {
        // Laser from the pointing hand, to the panel if it hits.
        Vec3 dir = h.aimRot.rotate({0, 0, -1});
        Vec3 n = menuRot_.rotate({0, 0, 1});
        float len = 2.f;
        float dn = dot(dir, n);
        if (dn < -1e-3f) {
          float tt = dot(menuPos_ - h.aimPos, n) / dn;
          if (tt > 0 && pointerHit_) len = tt;
        }
        Prim l;
        Mat4 s = Mat4::identity();
        s.at(0, 0) = 0.003f; s.at(1, 1) = 0.003f; s.at(2, 2) = len;
        l.model = Mat4::trs(h.aimPos, h.aimRot, 1) * Mat4::trs({0, 0, -len / 2}, Quat(), 1) * s;
        float c[4] = {0.42f, 0.66f, 1.f, 0.8f};
        l.visible = SEE_DIRECT;
        memcpy(l.color, c, sizeof c);
        prims.push_back(l);
      }
    }

    uint32_t idx[2];
    for (int eye = 0; eye < 2; eye++) {
      XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
      XR_CHECK(xrAcquireSwapchainImage(swapchains_[eye], &ai, &idx[eye]));
      XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
      wi.timeout = XR_INFINITE_DURATION;
      XR_CHECK(xrWaitSwapchainImage(swapchains_[eye], &wi));
    }
    EyeView ev[2];
    for (int eye = 0; eye < 2; eye++) {
      const XrView& v = views[eye];
      Vec3 p = toVec(v.pose.position) + Vec3(0, floorOffset_, 0);
      ev[eye].view = Mat4::trs(p, toQuat(v.pose.orientation), 1).inverseTRS();
      ev[eye].proj = Mat4::projection(v.fov.angleLeft, v.fov.angleRight, v.fov.angleUp, v.fov.angleDown, 0.05f);
      ev[eye].rect = {{0, 0}, {rw, rh}};
    }
    renderer_.beginFrame(sorter_);
    renderer_.setAvatarDraws(avatarDraws);
    renderer_.project(ev, model, settings_.splatScale, settings_.autoQuality ? radiusCap_ : settings_.maxRadius);
    for (int eye = 0; eye < 2; eye++) {
      const XrView& v = views[eye];
      renderer_.drawEye(eye, idx[eye], ev[eye], prims, haveMirror ? &mirror : nullptr);
      pv[eye].pose = v.pose;
      pv[eye].fov = v.fov;
      pv[eye].subImage.swapchain = swapchains_[eye];
      pv[eye].subImage.imageRect = {{0, 0}, {int32_t(rw), int32_t(rh)}};
    }
    renderer_.endFrame();
    for (int eye = 0; eye < 2; eye++) {
      XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
      XR_CHECK(xrReleaseSwapchainImage(swapchains_[eye], &ri));
    }
    layer.space = appSpace_;
    layer.viewCount = 2;
    layer.views = pv;
  }

  XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
  ei.displayTime = t;
  ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
  ei.layerCount = render ? 1 : 0;
  ei.layers = layers;
  XR_CHECK(xrEndFrame(session_, &ei));
}

void App::syncInput(XrTime t) {
  XrActiveActionSet active{actionSet_, XR_NULL_PATH};
  XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
  si.countActiveActionSets = 1;
  si.activeActionSets = &active;
  if (XR_FAILED(xrSyncActions(session_, &si))) return;
  auto getBool = [&](XrAction a, XrPath sub) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    gi.subactionPath = sub;
    XrActionStateBoolean s{XR_TYPE_ACTION_STATE_BOOLEAN};
    xrGetActionStateBoolean(session_, &gi, &s);
    return s.isActive && s.currentState;
  };
  auto getFloat = [&](XrAction a, XrPath sub) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    gi.subactionPath = sub;
    XrActionStateFloat s{XR_TYPE_ACTION_STATE_FLOAT};
    xrGetActionStateFloat(session_, &gi, &s);
    return s.isActive ? s.currentState : 0.f;
  };
  for (Hand& h : hands_) {
    bool trig = h.trigger > 0.6f;
    bool prim = h.primary, sec = h.secondary, menu = h.menu, sc = h.stickClick;
    h.trigger = getFloat(aTrigger_, h.path);
    h.squeeze = getFloat(aSqueeze_, h.path);
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = aStick_;
    gi.subactionPath = h.path;
    XrActionStateVector2f st{XR_TYPE_ACTION_STATE_VECTOR2F};
    xrGetActionStateVector2f(session_, &gi, &st);
    h.stickX = st.isActive ? st.currentState.x : 0;
    h.stickY = st.isActive ? st.currentState.y : 0;
    h.stickClick = getBool(aStickClick_, h.path);
    h.primary = getBool(aPrimary_, h.path);
    h.secondary = getBool(aSecondary_, h.path);
    h.menu = getBool(aMenu_, h.path);
    h.triggerDown = h.trigger > 0.6f && !trig;
    h.squeezeDown = h.squeeze > 0.5f && h.prevSqueeze <= 0.5f;
    h.squeezeUp = h.squeeze < 0.35f && h.prevSqueeze >= 0.35f;
    h.prevSqueeze = h.squeeze;
    h.primaryDown = h.primary && !prim;
    h.secondaryDown = h.secondary && !sec;
    h.menuDown = h.menu && !menu;
    h.stickClickDown = h.stickClick && !sc;

    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    const XrSpaceLocationFlags ok = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    h.gripValid = XR_SUCCEEDED(xrLocateSpace(h.gripSpace, appSpace_, t, &loc)) && (loc.locationFlags & ok) == ok;
    if (h.gripValid) {
      h.gripPos = toVec(loc.pose.position) + Vec3(0, floorOffset_, 0);
      h.gripRot = toQuat(loc.pose.orientation);
    }
    h.aimValid = XR_SUCCEEDED(xrLocateSpace(h.aimSpace, appSpace_, t, &loc)) && (loc.locationFlags & ok) == ok;
    if (h.aimValid) {
      h.aimPos = toVec(loc.pose.position) + Vec3(0, floorOffset_, 0);
      h.aimRot = toQuat(loc.pose.orientation);
    }
  }
  XrSpaceLocation hl{XR_TYPE_SPACE_LOCATION};
  headValid_ = XR_SUCCEEDED(xrLocateSpace(viewSpace_, appSpace_, t, &hl)) &&
               (hl.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT);
  if (headValid_) {
    headPos_ = toVec(hl.pose.position) + Vec3(0, floorOffset_, 0);
    headRot_ = toQuat(hl.pose.orientation);
  }
}

void App::update(float dt, XrTime) {
  checkLoad();
  updateTogether(dt);
  updateBall(dt);
  if (hooks_.spawnMirror && headValid_ && !loading_) {
    hooks_.spawnMirror = false;
    spawnMirror();
  }
  updateMirror();
  // Auto quality: the cost is dominated by splats that cover a lot of the screen, so while
  // frames are being missed, cap their on-screen radius; give it back when there's headroom.
  qualityTimer_ += dt;
  if (settings_.autoQuality && scene_ && qualityTimer_ > 0.4f) {
    qualityTimer_ = 0;
    // Then trim the splat budget once the cap is at its floor; restore in reverse order.
    if (fps_ < displayHz_ * 0.93f) {
      if (radiusCap_ > 96.f) radiusCap_ = std::max(96.f, radiusCap_ * 0.85f);
      else budgetCap_ = std::max(250'000u, uint32_t(float(budgetCap_) * 0.85f));
    } else if (fps_ > displayHz_ * 0.98f) {
      if (budgetCap_ < settings_.budget) budgetCap_ = std::min(settings_.budget, uint32_t(float(budgetCap_) * 1.06f));
      else radiusCap_ = std::min(settings_.maxRadius, radiusCap_ * 1.08f);
    }
  }
  bool menuPressed = hands_[0].menuDown || hands_[1].menuDown || hands_[0].secondaryDown || hands_[1].secondaryDown;
  if (menuPressed) {
    if (floorPick_) {
      floorPick_ = false;
      message_ = "Floor unchanged.";
      openMenu();
    } else if (menuOpen_) {
      menuOpen_ = false;
    } else {
      openMenu();
    }
  }
  if (floorPick_ && !menuOpen_) {
    // Point at the scan's floor and pull a trigger; B / Y / Menu cancels.
    for (int i = 0; i < 2; i++)
      if (hands_[i].triggerDown) {
        pointerHand_ = i;
        pickFloor();
      }
  } else if (menuOpen_) {
    updateMenu(dt);
  } else {
    updateLocomotion(dt);
  }
  // Keep the status line fresh while something is changing.
  panelTimer_ -= dt;
  if (menuOpen_ && panelTimer_ <= 0) {
    redrawPanel();
    panelTimer_ = loading_ || uploading_ ? 0.5f : 2.f;
  }
}

Mat4 App::sceneModel() const {
  Mat4 m = Mat4::trs(place_.pos, place_.rot, place_.scale);
  if (settings_.flip) m = m * Mat4::trs({0, 0, 0}, Quat(1, 0, 0, 0), 1);  // 180 degrees about X
  return m;
}

// ------------------------------------------------------------------ movement

void App::placeScene() {
  if (!scene_) return;
  const SceneStats& s = scene_->stats;
  Vec3 c = (s.lo + s.hi) * 0.5f;
  float floorY = settings_.flip ? s.floorFlipped : s.floorUp;
  auto adj = settings_.floorAdjust.find(scene_->name);
  if (adj != settings_.floorAdjust.end()) floorY += adj->second;
  if (settings_.flip) c = Vec3(c.x, -c.y, -c.z);
  float radius = length(s.hi - s.lo) / 2;
  Vec3 head = headValid_ ? headPos_ : Vec3(0, 1.6f, 0);
  float yaw = headValid_ ? yawOf(headRot_) : 0;
  Quat r = Quat::axisAngle({0, 1, 0}, yaw);
  place_.rot = r;
  place_.scale = 1;
  if (settings_.walk) {
    place_.pos = Vec3(head.x, 0, head.z) - r.rotate(Vec3(c.x, floorY, c.z));
  } else {
    Vec3 target = radius < 2.5f ? Vec3(head.x, 1.1f, head.z) + r.rotate({0, 0, -(radius + 0.7f)})
                                : Vec3(head.x, head.y - 0.1f, head.z);
    place_.pos = target - r.rotate(c);
  }
  home_ = place_;
  havePlacement_ = true;
  lastHeadValid_ = false;
}

// The scan's floor sits `adjust` scene units above where the estimate put it. Moving the scan
// down by d meters is the same as the floor being d / scale higher in the scan.
void App::nudgeFloor(float meters) {
  if (!scene_) return;
  float& adj = settings_.floorAdjust[scene_->name];
  adj = std::clamp(adj + meters / place_.scale, -5.f, 5.f);
  place_.pos.y -= meters;
  home_.pos.y -= meters;
  settings_.save(hooks_.settingsPath);
  roomFloor_ = sceneFloor();
  hasRoomFloor_ = true;
  roomFloorScene_ = scene_->name;
  announceScene();  // everyone in the room shares the floor
}

float App::sceneFloor() const {
  if (!scene_) return 0;
  float f = settings_.flip ? scene_->stats.floorFlipped : scene_->stats.floorUp;
  auto adj = settings_.floorAdjust.find(scene_->name);
  return f + (adj == settings_.floorAdjust.end() ? 0.f : adj->second);
}

// The room's shared floor arrived (or our scene finished loading): adopt it as this scene's
// floor correction, and in walk mode put it on our real floor.
void App::applyRoomFloor() {
  if (!scene_ || roomFloorScene_ != scene_->name) return;
  float estimate = settings_.flip ? scene_->stats.floorFlipped : scene_->stats.floorUp;
  settings_.floorAdjust[scene_->name] = std::clamp(roomFloor_ - estimate, -5.f, 5.f);
  settings_.save(hooks_.settingsPath);
  LOGI("Room floor %.3f for %s (correction %+.3f)", roomFloor_, scene_->name.c_str(), roomFloor_ - estimate);
  if (settings_.walk) {
    float y = Mat4::trs(place_.pos, place_.rot, place_.scale).point(Vec3(0, roomFloor_, 0)).y;
    place_.pos.y -= y;
    home_.pos.y -= y;
  }
}

// Where someone's feet go: the scene's floor (shared in the room), as long as that's a
// plausible distance below their head; otherwise (flying, or no scene) their own floor.
float App::commonFloorY(const Vec3& head, float personEye, float scale, float fallback) const {
  if (!scene_) return fallback;
  float y = Mat4::trs(place_.pos, place_.rot, place_.scale).point(Vec3(head.x, sceneFloor(), head.z)).y;
  float drop = head.y - y;
  if (drop < 0.35f * personEye * scale || drop > 1.6f * personEye * scale) return fallback;
  return y;
}

void App::pickFloor() {
  const Hand& h = hands_[pointerHand_];
  Vec3 hit;
  if (!h.aimValid || !raycastScene(h.aimPos, h.aimRot.rotate({0, 0, -1}), hit)) {
    message_ = "Didn't hit the scan; try again (B cancels).";
    return;
  }
  // Put the picked point on the real floor (y = 0).
  nudgeFloor(hit.y);
  floorPick_ = false;
  char m[96];
  snprintf(m, sizeof m, "Floor set (moved the scan %+.0f cm).", -hit.y * 100);
  message_ = m;
  openMenu();
}

bool App::raycastScene(Vec3 origin, Vec3 dir, Vec3& hit) const {
  return scene_ && raycastSplats(*scene_, sceneModel(), origin, dir, hit);
}

void App::resetView() {
  if (havePlacement_) place_ = home_;
  lastHeadValid_ = false;
}

void App::updateLocomotion(float dt) {
  Hand& L = hands_[0];
  Hand& R = hands_[1];
  for (Hand& h : hands_)
    if (h.primaryDown) resetView();
  if (L.stickClickDown || R.stickClickDown) {
    settings_.walk = !settings_.walk;
    settings_.save(hooks_.settingsPath);
    placeScene();
    message_ = settings_.walk ? "Walk mode" : "Fly mode";
  }

  // Walk gain: physical steps move you further through the scene.
  if (headValid_) {
    if (settings_.walk && settings_.walkGain > 1 && lastHeadValid_) {
      Vec3 d = headPos_ - lastHead_;
      d.y = 0;
      place_.pos -= d * float(settings_.walkGain - 1);
    }
    lastHead_ = headPos_;
    lastHeadValid_ = true;
  }

  auto turn = [&](float a) {
    Vec3 pivot = headValid_ ? Vec3(headPos_.x, 0, headPos_.z) : Vec3();
    Quat q = Quat::axisAngle({0, 1, 0}, a);
    place_.pos = pivot + q.rotate(place_.pos - pivot);
    place_.rot = (q * place_.rot).normalized();
  };

  // Grips: one drags the scene, two scale (fly) and turn it.
  // A grip holding the basketball or the mirror doesn't drag the scene.
  auto drags = [](const Hand& h) { return h.squeeze > 0.5f && h.gripValid && !h.holdingBall && !h.holdingMirror; };
  bool gl = drags(L), gr = drags(R);
  if (gl && gr) {
    if (L.grabbing && R.grabbing) {
      Vec3 m0 = (L.grabPrev + R.grabPrev) * 0.5f, m1 = (L.gripPos + R.gripPos) * 0.5f;
      Vec3 d0 = R.grabPrev - L.grabPrev, d1 = R.gripPos - L.gripPos;
      float a0 = std::atan2(-d0.z, d0.x), a1 = std::atan2(-d1.z, d1.x);
      float k = settings_.walk ? 1.f : std::clamp(length(d1) / std::max(1e-3f, length(d0)), 0.5f, 2.f);
      Quat q = Quat::axisAngle({0, 1, 0}, a1 - a0);
      if (settings_.walk) {
        m0.y = m1.y = 0;
      }
      place_.pos = m1 + q.rotate(place_.pos - m0) * k;
      place_.rot = (q * place_.rot).normalized();
      place_.scale = std::clamp(place_.scale * k, 0.01f, 100.f);
    }
  } else if (gl || gr) {
    Hand& h = gl ? L : R;
    if (h.grabbing) {
      Vec3 d = h.gripPos - h.grabPrev;
      if (settings_.walk) d.y = 0;
      place_.pos += d;
    }
  }
  for (Hand* h : {&L, &R}) {
    h->grabbing = drags(*h);
    h->grabPrev = h->gripPos;
  }
  if (gl || gr) return;

  if (settings_.walk) {
    static bool snapped = false;
    if (std::fabs(R.stickX) > 0.7f) {
      if (!snapped) turn(-(R.stickX > 0 ? 1.f : -1.f) * SNAP_TURN);
      snapped = true;
    } else if (std::fabs(R.stickX) < 0.3f) {
      snapped = false;
    }
    // Left stick: gentle glide on the floor plane, for spots you can't walk to.
    Vec3 fwd = headRot_.rotate({0, 0, -1}), right = headRot_.rotate({1, 0, 0});
    fwd.y = right.y = 0;
    Vec3 v = normalize(fwd) * L.stickY + normalize(right) * L.stickX;
    place_.pos -= v * (1.2f * dt);
  } else {
    float speed = (L.trigger > 0.5f || R.trigger > 0.5f ? 4.f : 1.5f) * std::max(1.f, place_.scale);
    Vec3 fwd = headRot_.rotate({0, 0, -1}), right = headRot_.rotate({1, 0, 0});
    Vec3 v = fwd * L.stickY + right * L.stickX + Vec3(0, R.stickY, 0);
    place_.pos -= v * (speed * dt);
    if (std::fabs(R.stickX) > 0.15f) turn(-R.stickX * 1.8f * dt);
  }
}

// ------------------------------------------------------------------ loading

void App::startLoad(const LibraryEntry& e) {
  if (loader_.joinable()) {
    progress_.cancel = true;
    loader_.join();
  }
  progress_.cancel = false;
  progress_.bytesRead = 0;
  progress_.bytesTotal = e.size;
  loading_ = true;
  loadingName_ = e.name;
  loadingEntry_ = e;
  loadError_.clear();
  loadStart_ = now();
  size_t cap = renderer_.maxSplats();
  loader_ = std::thread([this, e, cap] {
    try {
      auto src = e.remote ? openHttp(e.location, &progress_.cancel) : openFile(e.location);
      auto s = loadScene(e.name, std::move(src), progress_);
      trimScene(*s, cap);
      std::lock_guard<std::mutex> l(loadMu_);
      loaded_ = std::move(s);
    } catch (const std::exception& ex) {
      std::lock_guard<std::mutex> l(loadMu_);
      loadError_ = ex.what();
    }
  });
  panelTimer_ = 0;
}

void App::checkLoad() {
  if (!loading_) return;
  std::unique_ptr<SplatScene> s;
  std::string err;
  {
    std::lock_guard<std::mutex> l(loadMu_);
    s = std::move(loaded_);
    err = loadError_;
    if (!s && err.empty()) return;
    loadError_.clear();
  }
  loader_.join();
  loading_ = false;
  lastLoadSeconds_ = float(now() - loadStart_);
  if (!s) {
    message_ = "Couldn't open " + loadingName_ + ": " + err;
    LOGE("%s", message_.c_str());
    if (loadingEntry_.remote) checkServer(false);  // still there?
    openMenu();  // rather than an empty view with no explanation
  } else {
    LOGI("Loaded %s: %zu splats in %.1f s", s->name.c_str(), s->splats.size(), lastLoadSeconds_);
    scene_ = std::shared_ptr<const SplatScene>(std::move(s));
    sceneGen_++;
    renderer_.setScene(scene_, sceneGen_);
    sorter_.setScene(scene_, sceneGen_);
    placeScene();
    message_.clear();
    menuOpen_ = false;
    sceneEntry_ = loadingEntry_;
    if (ballActive_) {
      ball_.setScene(scene_, settings_.flip);
      if (ballMine_) spawnBall();  // new scan: bring the ball back in front of you
    } else if (hooks_.spawnBall) {
      hooks_.spawnBall = false;
      spawnBall();
    }
    if (mirrorActive_) spawnMirror();
    if (hasRoomFloor_ && roomFloorScene_ == scene_->name) applyRoomFloor();
    if (!sceneFromRoom_) announceScene();
  }
  sceneFromRoom_ = false;
  panelTimer_ = 0;
}

void App::refreshLibrary(std::function<void()> then) {
  // Keep showing the server's files until the new list arrives.
  std::vector<LibraryEntry> remote;
  if (online())
    for (const LibraryEntry& e : library_)
      if (e.remote) remote.push_back(e);
  library_.clear();
  for (const std::string& dir : hooks_.splatDirs) {
    DIR* d = opendir(dir.c_str());
    if (!d) continue;
    while (dirent* de = readdir(d)) {
      std::string n = de->d_name;
      if (n[0] == '.' || !isSplatFile(n)) continue;
      std::string path = dir + "/" + n;
      struct stat st;
      if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
      bool dup = false;
      for (auto& e : library_) dup |= e.location == path;
      if (!dup) library_.push_back({n, path, uint64_t(st.st_size), false});
    }
    closedir(d);
  }
  std::sort(library_.begin(), library_.end(), [](const LibraryEntry& a, const LibraryEntry& b) { return a.name < b.name; });
  library_.insert(library_.begin(), remote.begin(), remote.end());  // the server's first
  if (!online()) return;
  std::string server = settings_.server;
  background([this, server, then]() -> std::function<void()> {
    auto files = parseIndex(httpGetText(server + "/splats/index.json"));
    return [this, server, files, then] {
      if (!online() || settings_.server != server) return;
      library_.erase(std::remove_if(library_.begin(), library_.end(), [](const LibraryEntry& e) { return e.remote; }), library_.end());
      std::vector<LibraryEntry> remote;
      for (auto& [name, size] : files) remote.push_back({name, server + "/splats/" + name, size, true});
      library_.insert(library_.begin(), remote.begin(), remote.end());
      buildRows();
      panelTimer_ = 0;
      if (then) then();
    };
  });
}

// ------------------------------------------------------------------ menu

void App::openMenu() {
  menuOpen_ = true;
  Vec3 head = headValid_ ? headPos_ : Vec3(0, 1.6f, 0);
  float yaw = headValid_ ? yawOf(headRot_) : 0;
  menuRot_ = Quat::axisAngle({0, 1, 0}, yaw);
  menuPos_ = head + menuRot_.rotate({0, -0.15f, -1.1f});
  buildRows();
  panelTimer_ = 0;
}

void App::buildRows() {
  rows_.clear();
  rowAction_.clear();
  auto add = [&](const std::string& label, const std::string& value, int action, bool heading = false) {
    rows_.push_back({label, value, heading});
    rowAction_.push_back(action);
  };
  add("Files", "", ROW_NONE, true);
  if (library_.empty()) {
    std::string dirs;
    for (auto& d : hooks_.splatDirs) dirs += (dirs.empty() ? "" : ", ") + d;
    add("No splat files in " + dirs, "", ROW_NONE, true);
  }
  for (size_t i = 0; i < library_.size(); i++)
    add((library_[i].remote ? "[PC] " : "") + library_[i].name, library_[i].size ? fmtBytes(library_[i].size) : "", int(i));
  addTogetherRows([&](const std::string& l, const std::string& v, int a, bool h) { add(l, v, a, h); });
  add("Mirror (grip to move it)", mirrorActive_ ? "Remove" : "Place", ROW_MIRROR);
  addAccessoryRows([&](const std::string& l, const std::string& v, int a, bool h) { add(l, v, a, h); });
  add("Settings", "", ROW_NONE, true);
  add("Movement", settings_.walk ? "Walk (room scale)" : "Fly", ROW_MOVE);
  if (settings_.walk) add("Walk speed", std::to_string(settings_.walkGain) + "x", ROW_GAIN);
  add("Auto quality (keeps frame rate)", settings_.autoQuality ? "On" : "Off", ROW_AUTO);
  add("Splat budget", fmtCount(settings_.budget), ROW_BUDGET);
  add("Resolution", std::to_string(swW_) + " x " + std::to_string(swH_) + " (" +
      std::to_string(int(std::lround(settings_.resolution * 100))) + "%)", ROW_RES);
  if (hasFoveation_) add("Foveated rendering", kFoveationNames[settings_.foveation], ROW_FOV);
  if (refreshRates_.size() > 1) add("Refresh rate", std::to_string(settings_.refresh) + " Hz", ROW_HZ);
  add("Scene is upside down (Y-down)", settings_.flip ? "On" : "Off", ROW_FLIP);
  if (scene_) {
    add("Set floor: point at it, pull trigger", "", ROW_FLOOR_PICK);
    auto adj = settings_.floorAdjust.find(scene_->name);
    char fl[32];
    snprintf(fl, sizeof fl, "%+.0f cm (stick left/right)", (adj == settings_.floorAdjust.end() ? 0.f : adj->second) * 100);
    add("Floor height", fl, ROW_FLOOR);
    add("Basketball (grip to grab, let go to throw)", ballActive_ ? "Remove" : "Spawn", ROW_BALL);
  }
  add("Splat size", std::to_string(int(std::lround(settings_.splatScale * 100))) + "%", ROW_SIZE);
  add("Reset view", "", ROW_RESET);
  add("Rescan files", "", ROW_RESCAN);
  if (hooks_.ensureStorage) add("Allow access to all files", "", ROW_STORAGE);
  add("Quit", "", ROW_QUIT);
  if (selected_ >= int(rows_.size()) || selected_ < 0 || rows_[selected_].heading) {
    selected_ = 0;
    while (selected_ < int(rows_.size()) - 1 && rows_[selected_].heading) selected_++;
  }
}

std::string App::statusLine() const {
  char buf[256];
  if (loading_) {
    uint64_t r = progress_.bytesRead, t = progress_.bytesTotal;
    if (t) snprintf(buf, sizeof buf, "Loading %s  %d%%  (%s of %s)", loadingName_.c_str(), int(100.0 * double(r) / double(t)),
                    fmtBytes(r).c_str(), fmtBytes(t).c_str());
    else snprintf(buf, sizeof buf, "Loading %s  %s", loadingName_.c_str(), fmtBytes(r).c_str());
    return buf;
  }
  if (uploading_ && uploadTotal_) {
    snprintf(buf, sizeof buf, "Sharing %s with the room: %d%%", scene_ ? scene_->name.c_str() : "",
             int(100.0 * double(uploadSent_) / double(uploadTotal_)));
    return buf;
  }
  if (!message_.empty()) return message_;
  if (!scene_) return "Pick a splat file. Trigger selects, B/Y or Menu closes.";
  snprintf(buf, sizeof buf, "%s: %s splats, %s drawn, %.0f fps, sort %.0f ms, loaded in %.0f s", scene_->name.c_str(),
           fmtCount(scene_->splats.size()).c_str(), fmtCount(renderer_.drawnSplats()).c_str(), fps_,
           sorter_.lastPassMs(), lastLoadSeconds_);
  return buf;
}

void App::redrawPanel() {
  const char* footer = settings_.walk
      ? "Walk: move physically. R stick: snap turn. Grip: drag. A/X: reset. Stick click: fly mode."
      : "Fly: L stick move, R stick turn / up-down, trigger = fast. Grips: drag / scale. A/X: reset.";
  renderer_.setPanelPixels(panel_.draw("SplatQuest", statusLine(), rows_, selected_, scroll_, footer));
}

void App::cycleRefresh(int dir) {
  if (refreshRates_.empty()) return;
  size_t i = 0;
  for (size_t k = 0; k < refreshRates_.size(); k++)
    if (std::fabs(refreshRates_[k] - float(settings_.refresh)) < 1) i = k;
  i = (i + refreshRates_.size() + (dir < 0 ? -1 : 1)) % refreshRates_.size();
  settings_.refresh = int(std::lround(refreshRates_[i]));
  PFN_xrRequestDisplayRefreshRateFB request;
  xrGetInstanceProcAddr(instance_, "xrRequestDisplayRefreshRateFB", reinterpret_cast<PFN_xrVoidFunction*>(&request));
  request(session_, refreshRates_[i]);
  refreshHz_ = refreshRates_[i];
}

void App::activateRow(int row) {
  if (row < 0 || row >= int(rows_.size()) || rows_[row].heading) return;
  int a = rowAction_[row];
  int dir = 1;
  if (a >= 0) {
    startLoad(library_[size_t(a)]);
    return;
  }
  if (activateAccessoryRow(a, dir, false) || activateTogetherRow(a, dir)) return;
  switch (a) {
    case ROW_MOVE: settings_.walk = !settings_.walk; placeScene(); break;
    case ROW_GAIN: settings_.walkGain = cycle(kGains, settings_.walkGain, dir); break;
    case ROW_BUDGET: settings_.budget = cycle(kBudgets, settings_.budget, dir); break;
    case ROW_RES: settings_.resolution = cycle(kResolutions, settings_.resolution, dir); swapchainsDirty_ = true; break;
    case ROW_FOV: settings_.foveation = cycle(kFoveation, settings_.foveation, dir); applyFoveation(); break;
    case ROW_HZ: cycleRefresh(dir); break;
    case ROW_AUTO: settings_.autoQuality = !settings_.autoQuality; radiusCap_ = settings_.maxRadius; break;
    case ROW_FLIP:
      settings_.flip = !settings_.flip;
      placeScene();
      announceScene();
      if (ballActive_) ball_.setScene(scene_, settings_.flip);
      break;
    case ROW_BALL:
      if (ballActive_) {
        removeBall(true);
      } else {
        spawnBall();
        menuOpen_ = false;
      }
      break;
    case ROW_MIRROR:
      if (mirrorActive_) {
        mirrorActive_ = false;
      } else {
        spawnMirror();
        menuOpen_ = false;
      }
      break;
    case ROW_SIZE: settings_.splatScale = cycle(kSizes, settings_.splatScale, dir); break;
    case ROW_RESET: resetView(); menuOpen_ = false; break;
    case ROW_FLOOR_PICK:
      floorPick_ = true;
      menuOpen_ = false;
      message_ = "Point at the scan's floor and pull the trigger (B cancels).";
      break;
    case ROW_FLOOR: nudgeFloor(0.01f); break;
    case ROW_RESCAN: message_.clear(); refreshLibrary(); refreshModelFiles(); refreshRooms(); break;
    case ROW_STORAGE: if (hooks_.ensureStorage && hooks_.ensureStorage()) refreshLibrary(); break;
    case ROW_QUIT: quit_ = true; xrRequestExitSession(session_); break;
    default: break;
  }
  settings_.save(hooks_.settingsPath);
  buildRows();
}

void App::updateMenu(float dt) {
  // Pointer: whichever hand pulled its trigger last.
  for (int i = 0; i < 2; i++)
    if (hands_[i].triggerDown) pointerHand_ = i;
  const Hand& h = hands_[pointerHand_];
  pointerHit_ = false;
  int hover = -1;
  if (h.aimValid) {
    Vec3 dir = h.aimRot.rotate({0, 0, -1});
    Vec3 n = menuRot_.rotate({0, 0, 1});
    float dn = dot(dir, n);
    if (dn < -1e-3f) {
      float tt = dot(menuPos_ - h.aimPos, n) / dn;
      if (tt > 0) {
        Vec3 local = menuRot_.conj().rotate(h.aimPos + dir * tt - menuPos_) * (1.f / menuSize_);
        float u = local.x + 0.5f, v = 0.5f - local.y;
        pointerHit_ = u >= 0 && u <= 1 && v >= 0 && v <= 1;
        hover = Panel::rowAt(u, v, scroll_, int(rows_.size()));
      }
    }
  }
  bool changed = false;
  if (hover >= 0 && !rows_[hover].heading && hover != selected_) {
    selected_ = hover;
    changed = true;
  }

  // Stick: up/down moves the selection, left/right changes a setting.
  float sy = std::fabs(hands_[0].stickY) > std::fabs(hands_[1].stickY) ? hands_[0].stickY : hands_[1].stickY;
  float sx = std::fabs(hands_[0].stickX) > std::fabs(hands_[1].stickX) ? hands_[0].stickX : hands_[1].stickX;
  navRepeat_ -= dt;
  if (std::fabs(sy) < 0.4f && std::fabs(sx) < 0.4f) navRepeat_ = 0;
  if (navRepeat_ <= 0 && std::fabs(sy) > 0.7f) {
    int step = sy > 0 ? -1 : 1;
    int i = selected_;
    do i += step;
    while (i >= 0 && i < int(rows_.size()) && rows_[i].heading);
    if (i >= 0 && i < int(rows_.size())) selected_ = i;
    navRepeat_ = 0.22f;
    changed = true;
  } else if (navRepeat_ <= 0 && std::fabs(sx) > 0.7f && selected_ < int(rowAction_.size()) && rowAction_[selected_] < 0) {
    int a = rowAction_[selected_];
    if (a == ROW_FLOOR) {
      nudgeFloor(sx > 0 ? 0.01f : -0.01f);
      buildRows();
      changed = true;
    } else if (a <= ROW_A0) {
      activateAccessoryRow(a, sx > 0 ? 1 : -1, true);
      changed = true;
    } else if (a == ROW_T_COLOR || a == ROW_T_AVATAR) {
      activateTogetherRow(a, sx > 0 ? 1 : -1);
      changed = true;
    } else if (a == ROW_BUDGET || a == ROW_RES || a == ROW_SIZE || a == ROW_GAIN || a == ROW_FOV || a == ROW_HZ) {
      int dir = sx > 0 ? 1 : -1;
      if (a == ROW_BUDGET) settings_.budget = cycle(kBudgets, settings_.budget, dir);
      if (a == ROW_RES) {
        settings_.resolution = cycle(kResolutions, settings_.resolution, dir);
        swapchainsDirty_ = true;
      }
      if (a == ROW_FOV) {
        settings_.foveation = cycle(kFoveation, settings_.foveation, dir);
        applyFoveation();
      }
      if (a == ROW_HZ) cycleRefresh(dir);
      if (a == ROW_SIZE) settings_.splatScale = cycle(kSizes, settings_.splatScale, dir);
      if (a == ROW_GAIN) settings_.walkGain = cycle(kGains, settings_.walkGain, dir);
      settings_.save(hooks_.settingsPath);
      buildRows();
      changed = true;
    }
    navRepeat_ = 0.3f;
  }
  if (selected_ < scroll_ + 1) scroll_ = std::max(0, selected_ - 1);
  if (selected_ >= scroll_ + Panel::VISIBLE_ROWS) scroll_ = selected_ - Panel::VISIBLE_ROWS + 1;

  bool activate = (hands_[pointerHand_].triggerDown && (pointerHit_ ? hover >= 0 : true)) ||
                  hands_[0].primaryDown || hands_[1].primaryDown;
  if (activate) {
    activateRow(pointerHit_ && hover >= 0 ? hover : selected_);
    changed = true;
  }
  if (changed) panelTimer_ = 0;
}
