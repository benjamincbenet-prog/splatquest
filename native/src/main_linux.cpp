// Linux entry point (Steam Frame: arm64, Steam Linux Runtime 3.0 "sniper").
//
//   splatquest [file.ply | http://pc:8080/splats/file.ply] [--server http://pc:8080] [--room code] [--ball]
//   splatquest --render-test file.ply out.ppm [width height]   (no headset; checks the renderer)
#include <limits.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "app.h"
#include "log.h"

int renderTest(const std::string& file, const std::string& out, uint32_t w, uint32_t h);

#include "room.h"

// --room-test http://server room: joins, sends poses for 5 s, prints what arrives.
static int roomTest(const std::string& server, const std::string& room) {
  RoomClient rc;
  rc.join(server, room, "name=RoomTest\ncolor=#ffffff\n");
  for (int i = 0; i < 100; i++) {
    std::vector<uint8_t> pose(104, 0);
    uint32_t v = 1;
    memcpy(pose.data(), &v, 4);
    float y = 1.6f;
    memcpy(pose.data() + 8, &y, 4);
    rc.sendPose(pose);
    for (auto& e : rc.poll())
      if (e.kind != RoomClient::POSE && e.kind != RoomClient::VOICE) LOGI("event %d from %u: %s", int(e.kind), e.id, e.text.c_str());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return 0;
}

namespace {
std::atomic<bool> g_quit{false};
void onSignal(int) { g_quit = true; }

std::string exeDir() {
  char buf[PATH_MAX];
  ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
  if (n <= 0) return ".";
  buf[n] = 0;
  std::string p = buf;
  return p.substr(0, p.find_last_of('/'));
}
}  // namespace

int main(int argc, char** argv) {
  std::string file, server, room;
  bool spawnBall = false;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--render-test" && i + 2 < argc) {
      uint32_t w = i + 4 < argc ? uint32_t(atoi(argv[i + 3])) : 1280, h = i + 4 < argc ? uint32_t(atoi(argv[i + 4])) : 960;
      return renderTest(argv[i + 1], argv[i + 2], w, h);
    }
    if (a == "--room-test" && i + 2 < argc) return roomTest(argv[i + 1], argv[i + 2]);
    if (a == "--server" && i + 1 < argc) server = argv[++i];
    else if (a == "--room" && i + 1 < argc) room = argv[++i];
    else if (a == "--ball") spawnBall = true;
    else if (a[0] != '-') file = a;
  }

  const char* home = getenv("HOME");
  std::string h = home ? home : ".";
  std::string config = (getenv("XDG_CONFIG_HOME") ? std::string(getenv("XDG_CONFIG_HOME")) : h + "/.config") + "/splatquest";
  mkdir(config.c_str(), 0755);

  PlatformHooks hooks;
  hooks.splatDirs = {h + "/Splats", exeDir() + "/splats", h + "/Downloads"};
  hooks.settingsPath = config + "/settings.ini";
  hooks.openOnStart = file;
  hooks.joinOnStart = room;
  hooks.deviceName = "Frame";
  hooks.spawnBall = spawnBall;
  hooks.poll = [](bool block) {
    if (block) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    return !g_quit.load();
  };
  if (!server.empty()) {
    Settings s;
    s.load(hooks.settingsPath);
    s.server = server;
    s.save(hooks.settingsPath);
  }
  signal(SIGINT, onSignal);
  signal(SIGTERM, onSignal);
  try {
    App app(std::move(hooks));
    app.run();
  } catch (const std::exception& e) {
    LOGE("%s", e.what());
    return 1;
  }
  return 0;
}
