#pragma once
#define XR_USE_GRAPHICS_API_VULKAN
#ifdef __ANDROID__
#define XR_USE_PLATFORM_ANDROID
#include <jni.h>
#endif
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "accessories.h"
#include "avatar_model.h"
#include "ball.h"
#include "panel.h"
#include "renderer.h"
#include "room.h"
#include "voice.h"
#include "sorter.h"
#include "splat_scene.h"

struct PlatformHooks {
  const void* instanceNext = nullptr;  // XrInstanceCreateInfoAndroidKHR on Android
  std::vector<const char*> extensions;
  std::vector<std::string> splatDirs;  // scanned for .ply / .spz / .splat
  std::string settingsPath;
  std::string openOnStart;             // file path or http URL
  std::string joinOnStart;             // room to join once the server is known
  std::string deviceName;              // default display name
  bool spawnMirror = false;            // testing: place the mirror at start
  bool spawnBall = false;              // testing: spawn the basketball once a scene loads
  std::vector<std::string> overrides;  // "key=value" settings applied after loading the file
  // Pumps platform events; returns false when the app should quit. `block`: nothing to render.
  std::function<bool(bool block)> poll;
  // Asks for access to shared storage if the platform needs it. Returns true if access is there.
  std::function<bool()> ensureStorage;
  // Same for the microphone (Android runtime permission). Unset: always allowed.
  std::function<bool()> ensureMic;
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
  std::string server;  // e.g. http://192.168.1.10:8089 (serve.py)
  std::vector<std::string> servers;  // every address it said it has
  // Together
  std::string name;    // shown to others; defaults to the device name
  int color = 0;       // index into the avatar colors
  std::string avatar;  // .glb / .vrm path, empty = simple avatar
  bool showBody = true;
  std::vector<WearItem> wear;  // accessories
  bool voice = false;  // microphone on in rooms
  float eyeHeight = 1.6f;  // standing eye height, meters (scales your avatar)
  std::map<std::string, float> floorAdjust;  // per scene name: floor correction, scene units (up)
  void load(const std::string& path);
  void set(const std::string& key, const std::string& value);
  void save(const std::string& path) const;
};

// Menu rows of the Together section (together.cpp); other row ids are in app.cpp.
enum TogetherRow {
  ROW_T_DISCOVER = -20, ROW_T_CREATE = -21, ROW_T_LEAVE = -22, ROW_T_AVATAR = -23, ROW_T_BODY = -24,
  ROW_T_HEIGHT = -25, ROW_T_COLOR = -26, ROW_T_VOICE = -27, ROW_T_NONE = -100, ROW_T_ROOM0 = -1000,
  ROW_A0 = -2000,  // and below: accessories (app_mirror.cpp)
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
    float prevSqueeze = 0;
    bool squeezeDown = false, squeezeUp = false;
    bool holdingBall = false, holdingMirror = false;
    std::deque<std::pair<double, Vec3>> history;  // recent grip positions (scene space), for throws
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
  void refreshLibrary(std::function<void()> then = {});  // `then`: once the server's list is in
  void openMenu();
  void buildRows();
  void redrawPanel();
  void activateRow(int row);
  void cycleRefresh(int dir);
  Mat4 sceneModel() const;
  std::string statusLine() const;
  void pickFloor();
  void nudgeFloor(float meters);
  bool raycastScene(Vec3 origin, Vec3 dir, Vec3& hit) const;

  // Together: shared rooms and avatars (together.cpp)
  struct PoseMsg {
    Vec3 head, left, right;  // scene space
    Quat headRot, leftRot, rightRot;
    float scale = 1, height = 1.6f, floor = 0;
    uint32_t flags = 0;  // 1 left valid, 2 right valid
  };
  struct Peer {
    std::string profile, name, avatarHash;
    uint32_t color = 0xffbbbbbb;
    PoseMsg target, shown;
    bool hasPose = false;
    std::unique_ptr<AvatarPose> pose;
    std::string poseFor;  // avatar hash `pose` was made for
    std::vector<WearItem> wear;
    int labelRow = -1;
    float labelW = 0;  // label width in pixels
  };
  struct CachedAvatar {
    std::unique_ptr<AvatarModel> model;
    int handle = 0;
  };
  struct RoomInfo {
    std::string name, people, scene;
    int count = 0;
  };
  void initTogether();
  void updateTogether(float dt);
  void addTogetherRows(const std::function<void(const std::string&, const std::string&, int, bool)>& add);
  bool activateTogetherRow(int action, int dir);
  void togetherDrawables(std::vector<Prim>& prims, std::vector<AvatarDraw>& draws, bool& hideControllers);
  void background(std::function<std::function<void()>()> work);
  void runMainQueue();
  void stopWorker();
  std::string profileText() const;
  void joinRoom(const std::string& room);
  void leaveRoom();
  void handleRoomEvent(const RoomClient::Event& e);
  void applyRoomScene(const std::string& scene, bool refreshed = false);
  void announceScene();
  void shareSceneFile();
  float sceneFloor() const;  // floor height in scene coordinates (estimate + correction)
  void applyRoomFloor();
  float commonFloorY(const Vec3& head, float personEye, float scale, float fallback) const;
  void refreshRooms();
  void refreshModelFiles();  // avatars and accessories, here and on the server
  void loadSelfAvatar(bool quiet = false);
  // Fetches, parses, uploads and caches a model in the background, then calls done(hash, note).
  void loadModel(const std::string& location, std::function<void(const std::string&, const std::string&)> done);
  static std::string displayName(const std::string& location);

  // The laptop server (serve.py) is optional: everything local works without it, and we keep
  // looking for it quietly.
  enum class Server { Unknown, Online, Offline };
  bool online() const { return serverState_ == Server::Online; }
  void checkServer(bool asked);
  void serverFound(const std::string& url, bool asked);
  void serverLost(const std::string& why);
  void scheduleRetry();
  void ensureAvatar(const std::string& hash);
  void redrawLabels();
  Mat4 placeFrame() const;
  BodyInput bodyFromPose(const PoseMsg& p) const;
  BodyInput selfBody() const;

  void updateVoice();
  // Mirror and accessories (app_mirror.cpp)
  void spawnMirror();
  void updateMirror();
  bool mirrorDrawable(MirrorDraw& out, std::vector<Prim>& prims) const;
  void wearDrawables(const std::vector<WearItem>& items, const AvatarPose* pose, const BodyInput& in, bool self,
                     std::vector<AvatarDraw>& draws);
  void loadWorn();
  void loadWornItem(const std::string& location, bool quiet);
  std::vector<std::string> accessoryList() const;
  void addAccessoryRows(const std::function<void(const std::string&, const std::string&, int, bool)>& add);
  bool activateAccessoryRow(int action, int dir, bool stick);
  bool mirrorActive_ = false;
  int mirrorHand_ = -1;
  Vec3 mirrorPos_, mirrorGrabOffset_;  // center, scene space; offset in the hand's yaw frame
  Quat mirrorRot_;
  float mirrorScale_ = 1, mirrorGrabYaw_ = 0;  // scene units per meter at spawn
  std::deque<std::vector<Mat4>> wearJoints_;   // this frame's accessory matrices
  std::vector<std::string> accessoryFiles_, accessoryRows_;

  // Basketball (app_ball.cpp)
  void spawnBall();
  void removeBall(bool tell);
  void updateBall(float dt);
  void ballDrawables(std::vector<AvatarDraw>& draws);
  void sendBallState();
  void receiveBall(uint32_t from, const std::vector<uint8_t>& data);
  BallSim ball_;
  bool ballActive_ = false, ballMine_ = false, ballHeldRemote_ = false;
  int ballHand_ = -1;
  Vec3 ballGrabOffset_;  // in the holding hand's frame
  Quat ballGrabRot_;
  Vec3 ballShown_;       // smoothed display position (scene)
  float ballSendTimer_ = 0;
  bool ballSettledSent_ = false;
  int ballHandle_ = 0;
  std::unique_ptr<AvatarModel> ballModel_;
  std::vector<Mat4> ballJoints_ = std::vector<Mat4>(1, Mat4::identity());
  RoomClient roomClient_;
  Voice voice_;
  std::map<uint32_t, Peer> peers_;
  std::map<std::string, CachedAvatar> avatarCache_;
  std::set<std::string> avatarFetching_, avatarFailed_;
  std::vector<std::string> avatarFiles_;
  std::string selfAvatarHash_;
  std::unique_ptr<AvatarPose> selfPose_;
  std::vector<RoomInfo> rooms_;
  bool sceneFromRoom_ = false;  // the scene being loaded came from the room (don't announce it back)
  LibraryEntry loadingEntry_, sceneEntry_;  // where the loading / current scene comes from
  std::set<std::string> sceneOnServer_;     // names known to be on the server (or uploaded)
  bool uploading_ = false;
  std::atomic<uint64_t> uploadSent_{0};
  uint64_t uploadTotal_ = 0;
  bool hasRoomFloor_ = false;
  float roomFloor_ = 0;          // shared floor, scene coordinates
  std::string roomFloorScene_;   // the scene name it belongs to
  float poseTimer_ = 0, roomsTimer_ = 0;
  Server serverState_ = Server::Unknown;
  bool checking_ = false;                  // a server check is running
  double retryAt_ = 0;                     // when to look for the server again (now() seconds)
  float retryDelay_ = 0;                   // grows with every failure
  std::string wantedRoom_;                 // the room we want to be in (rejoined after a dropout)
  Canvas labels_{int(Renderer::LABEL_W), int(Renderer::LABEL_H)};
  bool labelsDirty_ = true;
  std::thread worker_;
  std::mutex workMu_;
  std::condition_variable workCv_;
  std::deque<std::function<std::function<void()>()>> work_;
  std::vector<std::function<void()>> mainQueue_;
  bool workerQuit_ = false;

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
  bool floorPick_ = false;  // pointing at the scan's floor to set it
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
  float refreshHz_ = 0;  // from XR_FB_display_refresh_rate; 0 = unknown
  double now() const;
};
