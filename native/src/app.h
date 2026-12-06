#pragma once
#define XR_USE_GRAPHICS_API_VULKAN
#ifdef __ANDROID__
#define XR_USE_PLATFORM_ANDROID
#include <jni.h>
#endif
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "panel.h"
#include "renderer.h"
#include "sorter.h"
#include "splat_scene.h"

struct PlatformHooks {
  const void* instanceNext = nullptr;  // XrInstanceCreateInfoAndroidKHR on Android
  std::vector<const char*> extensions;
  std::vector<std::string> splatDirs;  // scanned for .ply / .spz / .splat
  std::string settingsPath;
  std::string openOnStart;             // file path or http URL
  std::vector<std::string> overrides;  // "key=value" settings applied after loading the file
  // Pumps platform events; returns false when the app should quit. `block`: nothing to render.
  std::function<bool(bool block)> poll;
  // Asks for access to shared storage if the platform needs it. Returns true if access is there.
  std::function<bool()> ensureStorage;
};

struct Settings {
  bool walk = false;
  int walkGain = 1;
  uint32_t budget = 1'000'000;
  float resolution = 1.f;
  bool flip = true;
  float splatScale = 1.f;
  int foveation = 2;   // 0 off .. 3 high (XR_FB_foveation)
  int refresh = 72;    // Hz, where the runtime lets us choose
  float maxRadius = 512;  // on-screen splat radius cap, pixels (the upper bound when autoQuality is on)
  bool autoQuality = true;  // lower the cap while frames are being missed
  std::string server;  // e.g. http://192.168.1.10:8080 (serve.py)
  void load(const std::string& path);
  void set(const std::string& key, const std::string& value);
  void save(const std::string& path) const;
};

struct LibraryEntry {
  std::string name, location;  // location: path or URL
  uint64_t size = 0;
  bool remote = false;
};

struct Placement {
  Vec3 pos;
  Quat rot;
  float scale = 1;
};

class App {
 public:
  explicit App(PlatformHooks hooks);
  ~App();
  void run();

 private:
  struct Hand {
    XrPath path;
    XrSpace gripSpace = XR_NULL_HANDLE, aimSpace = XR_NULL_HANDLE;
    bool gripValid = false, aimValid = false;
    Vec3 gripPos, aimPos;
    Quat gripRot, aimRot;
    float trigger = 0, squeeze = 0;
    float stickX = 0, stickY = 0;
    bool stickClick = false, primary = false, secondary = false, menu = false;
    bool triggerDown = false, primaryDown = false, secondaryDown = false, menuDown = false, stickClickDown = false;
    bool grabbing = false;
    Vec3 grabPrev;
  };

  void initXr();
  void initActions();
  void initSwapchains();
  void destroySwapchains();
  void applyFoveation();
  void shutdown();
  bool pollEvents();
  void frame();
  void syncInput(XrTime t);
  void update(float dt, XrTime t);
  void updateMenu(float dt);
  void updateLocomotion(float dt);
  void placeScene();
  void resetView();
  void startLoad(const LibraryEntry& e);
  void checkLoad();
  void refreshLibrary();
  void openMenu();
  void buildRows();
  void redrawPanel();
  void activateRow(int row);
  void cycleRefresh(int dir);
  Mat4 sceneModel() const;
  std::string statusLine() const;

  PlatformHooks hooks_;
  Settings settings_;

  XrInstance instance_ = XR_NULL_HANDLE;
  XrSystemId system_ = XR_NULL_SYSTEM_ID;
  XrSession session_ = XR_NULL_HANDLE;
  XrSessionState state_ = XR_SESSION_STATE_UNKNOWN;
  bool running_ = false, quit_ = false;
  XrSpace appSpace_ = XR_NULL_HANDLE, viewSpace_ = XR_NULL_HANDLE;
  float floorOffset_ = 0;  // added to y when the runtime only gives us a LOCAL (eye-level) space
  XrActionSet actionSet_ = XR_NULL_HANDLE;
  XrAction aPose_, aAim_, aTrigger_, aSqueeze_, aStick_, aStickClick_, aPrimary_, aSecondary_, aMenu_;
  Hand hands_[2];
  bool hasLocalFloor_ = false, hasFormatList_ = false, hasFrameController_ = false;
  bool hasFoveation_ = false, hasRefresh_ = false, hasPerfSettings_ = false;
  bool swapchainsDirty_ = false;
  XrFoveationProfileFB foveationProfile_ = XR_NULL_HANDLE;
  std::vector<float> refreshRates_;

  XrSwapchain swapchains_[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
  uint32_t swW_ = 0, swH_ = 0;
  std::vector<XrViewConfigurationView> viewConfigs_;

  VkInstance vkInstance_ = VK_NULL_HANDLE;
  VkPhysicalDevice vkPhys_ = VK_NULL_HANDLE;
  VkDevice vkDevice_ = VK_NULL_HANDLE;
  uint32_t queueFamily_ = 0;

  Renderer renderer_;
  Sorter sorter_;
  Panel panel_;

  // Scene
  std::shared_ptr<const SplatScene> scene_;
  uint64_t sceneGen_ = 0;
  Placement place_, home_;
  bool havePlacement_ = false;
  Vec3 headPos_;
  Quat headRot_;
  bool headValid_ = false;
  Vec3 lastHead_;
  bool lastHeadValid_ = false;

  // Loading
  std::thread loader_;
  LoadProgress progress_;
  std::mutex loadMu_;
  std::unique_ptr<SplatScene> loaded_;
  std::string loadError_, loadingName_;
  bool loading_ = false;
  double loadStart_ = 0;
  float lastLoadSeconds_ = 0;

  // Menu
  bool menuOpen_ = true;
  Vec3 menuPos_;
  Quat menuRot_;
  float menuSize_ = 0.9f;
  std::vector<LibraryEntry> library_;
  std::vector<PanelRow> rows_;
  std::vector<int> rowAction_;  // >= 0: library index; < 0: setting id
  int selected_ = 0, scroll_ = 0;
  float navRepeat_ = 0;
  int pointerHand_ = 1;
  bool pointerHit_ = false;
  float panelTimer_ = 0;
  std::string message_;

  // Timing
  XrTime lastTime_ = 0;
  float fps_ = 0, fpsTime_ = 0;
  int fpsFrames_ = 0;
  float radiusCap_ = 512;   // current cap (adaptive)
  uint32_t budgetCap_ = 50'000'000;
  float qualityTimer_ = 0;
  float displayHz_ = 72;
  double now() const;
};
