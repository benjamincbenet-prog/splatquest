// Linux entry point (Steam Frame: arm64, Steam Linux Runtime 3.0 "sniper").
//
//   splatquest [file.ply | http://pc:8080/splats/file.ply] [--server http://pc:8080] [--room code] [--ball] [--mirror]
//   splatquest --render-test file.ply out.ppm [width height]   (no headset; checks the renderer)
#include <arpa/inet.h>
#include <limits.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <functional>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "app.h"
#include "log.h"

int renderTest(const std::string& file, const std::string& out, uint32_t w, uint32_t h);

#include "net.h"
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

// --net-test: an unreachable, a silent and a refusing server must all fail quickly.
static int netTest() {
  int failed = 0;
  auto timed = [&](const char* what, float maxS, const std::function<void()>& f) {
    auto t0 = std::chrono::steady_clock::now();
    std::string result = "no error";
    bool net = false;
    try {
      f();
    } catch (const NetError& e) {
      result = e.what();
      net = true;
    } catch (const std::exception& e) {
      result = e.what();
    }
    float s = std::chrono::duration<float>(std::chrono::steady_clock::now() - t0).count();
    bool ok = net && s < maxS;
    failed += !ok;
    LOGI("%s %s: %.2f s, %s", ok ? "PASS" : "FAIL", what, s, result.c_str());
  };
  // Accepts connections (in the backlog) but never answers.
  int silent = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t len = sizeof a;
  if (bind(silent, reinterpret_cast<sockaddr*>(&a), sizeof a) || listen(silent, 8) ||
      getsockname(silent, reinterpret_cast<sockaddr*>(&a), &len))
    return 1;
  // Its backlog is full, so new connection attempts are dropped, like a PC that's switched off.
  int full = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in b = a;
  b.sin_port = 0;
  if (bind(full, reinterpret_cast<sockaddr*>(&b), sizeof b) || listen(full, 0) ||
      getsockname(full, reinterpret_cast<sockaddr*>(&b), &len))
    return 1;
  std::vector<int> fill;
  for (int i = 0; i < 4; i++) {
    fill.push_back(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0));
    connect(fill.back(), reinterpret_cast<sockaddr*>(&b), sizeof b);
  }
  const std::string silentUrl = "http://127.0.0.1:" + std::to_string(ntohs(a.sin_port)), nowhere = "http://127.0.0.1:" + std::to_string(ntohs(b.sin_port));
  timed("unreachable GET", 3.5f, [&] { httpGetBytes(nowhere + "/rooms.txt", 1000); });
  timed("refused GET", 1, [&] { httpGetBytes("http://127.0.0.1:1/rooms.txt", 1000); });
  timed("silent GET", 9, [&] { httpGetBytes(silentUrl + "/rooms.txt", 1000); });
  timed("silent scan", 9, [&] { openHttp(silentUrl + "/x.ply"); });
  for (const std::string& url : {nowhere, silentUrl})
    timed(("leave while joining " + url).c_str(), 0.6f, [&] {
      RoomClient rc;
      rc.join(url, "x", "name=x\n");
      std::this_thread::sleep_for(std::chrono::milliseconds(300));
      rc.leave();
      throw NetError("left");
    });
  for (int fd : fill) close(fd);
  close(full);
  close(silent);
  return failed;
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
  bool spawnBall = false, spawnMirror = false;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--render-test" && i + 2 < argc) {
      uint32_t w = i + 4 < argc ? uint32_t(atoi(argv[i + 3])) : 1280, h = i + 4 < argc ? uint32_t(atoi(argv[i + 4])) : 960;
      return renderTest(argv[i + 1], argv[i + 2], w, h);
    }
    if (a == "--net-test") return netTest();
    if (a == "--room-test" && i + 2 < argc) return roomTest(argv[i + 1], argv[i + 2]);
    if (a == "--server" && i + 1 < argc) server = argv[++i];
    else if (a == "--room" && i + 1 < argc) room = argv[++i];
    else if (a == "--ball") spawnBall = true;
    else if (a == "--mirror") spawnMirror = true;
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
  hooks.spawnMirror = spawnMirror;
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
