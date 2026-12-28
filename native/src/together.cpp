// Shared rooms and avatars for App: talks to serve.py's relay (room.h), shares the scene,
// sends our head and hands at 20 Hz in scene coordinates, and animates everyone's avatar.
#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>

#include "app.h"
#include "log.h"
#include "net.h"

namespace {

constexpr float POSE_HZ = 20;
constexpr uint32_t POSE_VERSION = 1;
constexpr size_t POSE_BYTES = 4 + 21 * 4 + 3 * 4 + 4;
constexpr size_t MAX_AVATAR_BYTES = 64u << 20;
constexpr int LABEL_ROWS = 8, LABEL_ROW_H = 64;

// Avatar colors (same as the web app's).
const uint32_t kColors[] = {0x6aa8ff, 0xff8a65, 0x81c784, 0xffd54f, 0xba68c8, 0x4dd0e1, 0xf06292, 0xe0e0e0};
const char* kColorNames[] = {"Blue", "Coral", "Green", "Yellow", "Purple", "Teal", "Pink", "White"};
const char* kWords[] = {"amber", "birch", "cedar", "coral", "delta", "ember", "fern", "frost", "harbor",
                        "indigo", "jade", "lumen", "maple", "mesa", "nova", "onyx", "pine", "quartz", "river",
                        "sable", "slate", "tide", "umber", "vale", "willow", "zephyr"};

uint32_t parseColor(const std::string& hex) {
  if (hex.size() != 7 || hex[0] != '#') return 0xbbbbbb;
  return uint32_t(strtoul(hex.c_str() + 1, nullptr, 16));
}

std::string hexColor(uint32_t c) {
  char b[8];
  snprintf(b, sizeof b, "#%06x", c & 0xffffff);
  return b;
}

void putF(std::vector<uint8_t>& out, float f) {
  uint8_t b[4];
  memcpy(b, &f, 4);
  out.insert(out.end(), b, b + 4);
}

void putPose(std::vector<uint8_t>& out, Vec3 p, Quat q) {
  for (float f : {p.x, p.y, p.z, q.x, q.y, q.z, q.w}) putF(out, f);
}

float getF(const uint8_t* p) {
  float f;
  memcpy(&f, p, 4);
  return f;
}

std::string baseName(const std::string& path) { return path.substr(path.find_last_of('/') + 1); }

bool isAvatarFile(const std::string& n) {
  auto ends = [&](const char* s) {
    size_t l = strlen(s);
    if (n.size() < l) return false;
    for (size_t i = 0; i < l; i++)
      if (tolower(n[n.size() - l + i]) != s[i]) return false;
    return true;
  };
  return ends(".glb") || ends(".vrm");
}

std::vector<uint8_t> readFile(const std::string& path, size_t maxBytes) {
  std::ifstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("Can't open " + path);
  std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  if (data.size() > maxBytes) throw std::runtime_error(baseName(path) + " is too large");
  return data;
}

std::string urlEncode(const std::string& name) {
  std::string enc;
  for (unsigned char c : name) {
    if (isalnum(c) || strchr("-._~", c)) {
      enc += char(c);
    } else {
      char b[4];
      snprintf(b, sizeof b, "%%%02X", c);
      enc += b;
    }
  }
  return enc;
}

std::string hashHex(uint64_t h) {
  char b[17];
  snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(h));
  return b;
}

Vec3 lerp(Vec3 a, Vec3 b, float t) { return a + (b - a) * t; }

}  // namespace

// ------------------------------------------------------------------ background work

// One worker thread runs blocking jobs (network, file reads, model parsing); each returns a
// continuation that runs on the main thread (GPU uploads, state changes).
void App::background(std::function<std::function<void()>()> work) {
  {
    std::lock_guard<std::mutex> l(workMu_);
    work_.push_back(std::move(work));
  }
  workCv_.notify_one();
}

void App::runMainQueue() {
  std::vector<std::function<void()>> q;
  {
    std::lock_guard<std::mutex> l(workMu_);
    q.swap(mainQueue_);
  }
  for (auto& f : q)
    if (f) f();
}

void App::stopWorker() {
  {
    std::lock_guard<std::mutex> l(workMu_);
    workerQuit_ = true;
  }
  netShutdown = true;  // don't wait for a slow server
  workCv_.notify_all();
  if (worker_.joinable()) worker_.join();
  roomClient_.leave();
}

void App::initTogether() {
  if (settings_.name.empty()) {
    settings_.name = hooks_.deviceName.empty() ? "Guest" : hooks_.deviceName;
    settings_.color = int(uint32_t(now() * 1000) % 8);
    settings_.save(hooks_.settingsPath);
  }
  netShutdown = false;
  worker_ = std::thread([this] {
    for (;;) {
      std::function<std::function<void()>()> job;
      {
        std::unique_lock<std::mutex> l(workMu_);
        workCv_.wait(l, [&] { return workerQuit_ || !work_.empty(); });
        if (workerQuit_) return;
        job = std::move(work_.front());
        work_.pop_front();
      }
      std::function<void()> then;
      try {
        then = job();
      } catch (const NetError& e) {
        std::string msg = e.what();
        then = [this, msg] { serverLost(msg); };
      } catch (const std::exception& e) {
        std::string msg = e.what();
        then = [this, msg] { message_ = msg; };
      }
      std::lock_guard<std::mutex> l(workMu_);
      mainQueue_.push_back(std::move(then));
    }
  });
  refreshModelFiles();
  if (!settings_.avatar.empty()) loadSelfAvatar(true);
  loadWorn();
  wantedRoom_ = hooks_.joinOnStart;
  checkServer(false);
}

// ------------------------------------------------------------------ server

// Is the server we know still there, or is there another one on this network?
void App::checkServer(bool asked) {
  if (checking_) return;
  checking_ = true;
  std::string known = settings_.server;
  std::vector<std::string> others = settings_.servers;
  background([this, known, others, asked]() -> std::function<void()> {
    std::string found;
    auto attempt = [&](const std::string& url) {
      if (!found.empty() || url.empty()) return;
      try {
        httpGetBytes(url + "/rooms.txt", 1 << 20);
        found = url;
      } catch (const std::exception& e) {
        LOGI("Server %s: %s", url.c_str(), e.what());
      }
    };
    if (!asked) attempt(known);
    if (found.empty()) found = discoverServer(1500);
    if (asked) attempt(known);
    // Its other addresses: a VPN such as Tailscale reaches it from networks that a search doesn't.
    for (const std::string& url : others)
      if (url != known) attempt(url);
    std::vector<std::string> addresses;
    if (!found.empty()) {
      try {
        std::vector<uint8_t> body = httpGetBytes(found + "/server.txt", 4096);
        std::string text(body.begin(), body.end());
        for (size_t p = 0; p < text.size() && addresses.size() < 6;) {
          size_t eol = std::min(text.find('\n', p), text.size());
          std::string url = text.substr(p, eol - p);
          p = eol + 1;
          if (url.rfind("http://", 0) == 0 && url.size() < 80 && url.find_first_of(", \r\t") == std::string::npos) addresses.push_back(url);
        }
      } catch (const std::exception&) {
        // an older serve.py
      }
    }
    return [this, found, asked, addresses] {
      checking_ = false;
      if (!addresses.empty() && addresses != settings_.servers) {
        settings_.servers = addresses;
        settings_.save(hooks_.settingsPath);
      }
      if (!found.empty()) {
        serverFound(found, asked);
      } else {
        bool first = serverState_ == Server::Unknown;
        serverLost("no answer");
        if (asked || (first && !wantedRoom_.empty()))
          message_ = "No SplatQuest server found. Run serve.py on a PC on this Wi-Fi; everything on this headset works without it.";
        else if (first && !settings_.server.empty())
          message_ = "Your PC server isn't answering, so only what's on this headset is listed. I'll keep looking for it.";
      }
      buildRows();
      panelTimer_ = 0;
    };
  });
}

void App::serverFound(const std::string& url, bool asked) {
  bool fresh = !online() || settings_.server != url;
  if (settings_.server != url) {
    // Same library at a new address (the PC got another IP): keep our avatar and accessories.
    auto move = [&](std::string& loc) {
      if (!settings_.server.empty() && loc.rfind(settings_.server + "/", 0) == 0) loc = url + loc.substr(settings_.server.size());
    };
    move(settings_.avatar);
    for (WearItem& w : settings_.wear) move(w.location);
    settings_.server = url;
    settings_.save(hooks_.settingsPath);
  }
  serverState_ = Server::Online;
  if (fresh || asked) {
    LOGI("Server online: %s", url.c_str());
    message_ = "Connected to server " + url;
    avatarFailed_.clear();
    sceneOnServer_.clear();
    refreshLibrary();
    refreshRooms();
    refreshModelFiles();
    if (!settings_.avatar.empty()) loadSelfAvatar(true);  // also uploads it there
    loadWorn();
  }
  if (!wantedRoom_.empty() && !roomClient_.active()) joinRoom(wantedRoom_);
  else retryDelay_ = 0;
}

// Anything that couldn't reach the server ends up here. Local things carry on.
void App::serverLost(const std::string& why) {
  if (roomClient_.active()) return;  // the room's own connection is fine (or will say so itself)
  if (online()) {
    LOGI("Server offline: %s", why.c_str());
    message_ = "Lost the PC server. Everything on this headset still works; I'll reconnect when it's back.";
  }
  // Several requests may fail at once; that's one outage.
  if (serverState_ != Server::Offline || now() >= retryAt_) scheduleRetry();
  serverState_ = Server::Offline;
  library_.erase(std::remove_if(library_.begin(), library_.end(), [](const LibraryEntry& e) { return e.remote; }), library_.end());
  rooms_.clear();
  buildRows();
  panelTimer_ = 0;
}

void App::scheduleRetry() {
  retryDelay_ = std::clamp(retryDelay_ * 2, 2.f, wantedRoom_.empty() ? 60.f : 10.f);  // sooner if a room is waiting
  retryAt_ = now() + retryDelay_;
}

void App::refreshRooms() {
  if (!online()) return;
  std::string server = settings_.server;
  background([this, server]() -> std::function<void()> {
    std::vector<uint8_t> body = httpGetBytes(server + "/rooms.txt", 1 << 20);
    std::vector<RoomInfo> rooms;
    std::string text(body.begin(), body.end());
    size_t p = 0;
    while (p < text.size()) {
      size_t eol = text.find('\n', p);
      if (eol == std::string::npos) eol = text.size();
      std::string line = text.substr(p, eol - p);
      p = eol + 1;
      std::vector<std::string> f;
      size_t q = 0;
      for (size_t t; (t = line.find('\t', q)) != std::string::npos; q = t + 1) f.push_back(line.substr(q, t - q));
      f.push_back(line.substr(q));
      if (f.size() >= 3 && !f[0].empty()) rooms.push_back({f[0], f[2], f.size() > 3 ? f[3] : "", atoi(f[1].c_str())});
    }
    return [this, rooms] {
      if (!online()) return;
      rooms_ = rooms;
      buildRows();
      panelTimer_ = 0;
    };
  });
}

void App::refreshModelFiles() {
  // Accessories live in "accessories" folders; loose .glb files count as avatars.
  auto scan = [&](std::vector<std::string>& out, const std::vector<std::string>& subs) {
    out.clear();
    for (const std::string& root : hooks_.splatDirs)
      for (const std::string& sub : subs) {
        DIR* d = opendir((root + sub).c_str());
        if (!d) continue;
        while (dirent* de = readdir(d)) {
          std::string n = de->d_name;
          if (n[0] == '.' || !isAvatarFile(n)) continue;
          std::string path = root + sub + "/" + n;
          if (std::find(out.begin(), out.end(), path) == out.end()) out.push_back(path);
        }
        closedir(d);
      }
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) { return baseName(a) < baseName(b); });
  };
  scan(avatarFiles_, {"", "/avatars", "/Avatars"});
  scan(accessoryFiles_, {"/accessories", "/Accessories"});
  // Plus the server's libraries (serve.py: <dir>/avatars and <dir>/accessories).
  if (!online()) return;
  std::string server = settings_.server;
  for (bool accessories : {false, true})
    background([this, server, accessories]() -> std::function<void()> {
      std::string dir = server + (accessories ? "/accessories/" : "/avatars/");
      std::vector<uint8_t> body;
      try {
        body = httpGetBytes(dir + "index.txt", 1 << 20);
      } catch (const NetError&) {
        throw;
      } catch (const std::exception& e) {
        LOGI("%s: %s", dir.c_str(), e.what());  // an older serve.py has no accessories
        return {};
      }
      std::vector<std::string> urls;
      std::string text(body.begin(), body.end());
      for (size_t p = 0; p < text.size();) {
        size_t eol = std::min(text.find('\n', p), text.size());
        std::string name = text.substr(p, std::min(text.find('\t', p), eol) - p);
        p = eol + 1;
        if (!name.empty()) urls.push_back(dir + "lib/" + urlEncode(name));
      }
      return [this, urls, accessories] {
        std::vector<std::string>& files = accessories ? accessoryFiles_ : avatarFiles_;
        for (const std::string& u : urls)
          if (std::find(files.begin(), files.end(), u) == files.end()) files.push_back(u);
        buildRows();
        panelTimer_ = 0;
      };
    });
}

std::string App::displayName(const std::string& location) {
  if (location.rfind("builtin-", 0) == 0) {
    std::string n = location.substr(8);
    std::replace(n.begin(), n.end(), '-', ' ');
    n[0] = char(toupper(static_cast<unsigned char>(n[0])));
    return n;
  }
  std::string n = baseName(location);
  if (location.rfind("http://", 0) == 0)
    for (size_t i = 0; i + 2 < n.size(); i++)
      if (n[i] == '%') n.replace(i, 3, 1, char(strtol(n.substr(i + 1, 2).c_str(), nullptr, 16)));
  return n;
}

void App::loadModel(const std::string& location, std::function<void(const std::string&, const std::string&)> done) {
  std::string server = online() ? settings_.server : "";
  std::string cacheDir = hooks_.settingsPath.substr(0, hooks_.settingsPath.find_last_of('/') + 1) + "models";
  background([this, location, server, cacheDir, done]() -> std::function<void()> {
    std::vector<uint8_t> bytes;
    if (location.rfind("http://", 0) == 0) {
      // Server models are kept here too, so what you wear survives the server being away.
      size_t slash = location.find('/', 7);
      std::string key = slash == std::string::npos ? "model" : location.substr(slash + 1);
      std::replace(key.begin(), key.end(), '/', '_');
      std::string cached = cacheDir + "/" + key;
      struct stat st;
      bool have = stat(cached.c_str(), &st) == 0;
      if (server.empty()) {
        if (!have) return {};  // loaded once the server shows up
        bytes = readFile(cached, MAX_AVATAR_BYTES);
      } else {
        try {
          bytes = httpGetBytes(location, MAX_AVATAR_BYTES);
          mkdir(cacheDir.c_str(), 0755);
          std::ofstream f(cached + ".part", std::ios::binary);
          f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
          f.close();
          if (f) rename((cached + ".part").c_str(), cached.c_str());
        } catch (const std::exception&) {
          if (!have) throw;
          bytes = readFile(cached, MAX_AVATAR_BYTES);
        }
      }
    } else {
      bytes = readFile(location, MAX_AVATAR_BYTES);
    }
    std::string hash = hashHex(fnv1a64(bytes.data(), bytes.size()));
    std::shared_ptr<AvatarModel> model(AvatarModel::load(bytes, baseName(location)).release());
    std::string note;
    if (!server.empty()) {
      // People in the room fetch it by hash.
      try {
        httpPut(server + "/avatars/" + hash, bytes);
      } catch (const std::exception& e) {
        note = std::string("; couldn't share it: ") + e.what();
      }
    }
    return [this, hash, model, note, done] {
      if (!avatarCache_.count(hash)) {
        CachedAvatar c;
        c.model.reset(new AvatarModel(std::move(*model)));
        c.handle = renderer_.addAvatar(*c.model);
        avatarCache_[hash] = std::move(c);
      }
      done(hash, note);
    };
  });
}

// Reads, parses and (if there's a server) uploads our avatar; then it becomes ours.
void App::loadSelfAvatar(bool quiet) {
  std::string path = settings_.avatar;
  if (path.empty()) {
    selfAvatarHash_.clear();
    selfPose_.reset();
    if (roomClient_.active()) roomClient_.sendProfile(profileText());
    return;
  }
  loadModel(path, [this, path, quiet](const std::string& hash, const std::string& note) {
    if (settings_.avatar != path) return;  // changed again meanwhile
    const AvatarModel& m = *avatarCache_[hash].model;
    if (hash != selfAvatarHash_ || !selfPose_) {
      selfAvatarHash_ = hash;
      selfPose_ = std::make_unique<AvatarPose>(&m);
      selfPose_->setHideHead(true);
    }
    LOGI("My avatar: %s (%s), humanoid %d", m.name.c_str(), hash.c_str(), m.humanoid);
    if (!quiet) message_ = "Avatar " + displayName(path) + (m.humanoid ? " (full body)" : " (not a humanoid rig: moves as one piece)") + note;
    if (roomClient_.active()) roomClient_.sendProfile(profileText());
    buildRows();
    panelTimer_ = 0;
  });
}

void App::ensureAvatar(const std::string& hash) {
  if (hash.empty() || avatarCache_.count(hash) || avatarFetching_.count(hash) || avatarFailed_.count(hash)) return;
  if (hash.rfind("builtin-", 0) == 0) {
    CachedAvatar c;
    c.model = makeBuiltinAccessory(hash);
    if (!c.model) {
      avatarFailed_.insert(hash);  // from a newer version
      return;
    }
    c.handle = renderer_.addAvatar(*c.model);
    avatarCache_[hash] = std::move(c);
    return;
  }
  if (!online()) return;
  avatarFetching_.insert(hash);
  std::string server = settings_.server;
  background([this, hash, server]() -> std::function<void()> {
    std::shared_ptr<AvatarModel> model;
    std::string err;
    bool lost = false;
    try {
      std::vector<uint8_t> bytes = httpGetBytes(server + "/avatars/" + hash, MAX_AVATAR_BYTES);
      model.reset(AvatarModel::load(bytes, hash).release());
    } catch (const NetError& e) {
      err = e.what();
      lost = true;
    } catch (const std::exception& e) {
      err = e.what();
    }
    return [this, hash, model, err, lost] {
      avatarFetching_.erase(hash);
      if (lost) {
        serverLost(err);  // not the model's fault: asked for again after reconnecting
        return;
      }
      if (!model) {
        avatarFailed_.insert(hash);
        LOGE("Avatar %s: %s", hash.c_str(), err.c_str());
        return;
      }
      CachedAvatar c;
      c.model.reset(new AvatarModel(std::move(*model)));
      c.handle = renderer_.addAvatar(*c.model);
      LOGI("Avatar %s ready (humanoid %d)", hash.c_str(), c.model->humanoid);
      avatarCache_[hash] = std::move(c);
    };
  });
}

// ------------------------------------------------------------------ rooms

std::string App::profileText() const {
  std::string p;
  p = kvSet(p, "name", settings_.name);
  p = kvSet(p, "color", hexColor(kColors[settings_.color & 7]));
  char h[16];
  snprintf(h, sizeof h, "%.2f", settings_.eyeHeight);
  p = kvSet(p, "height", h);
  if (!selfAvatarHash_.empty()) {
    p = kvSet(p, "avatar", selfAvatarHash_);
    p = kvSet(p, "avatarName", baseName(settings_.avatar));
  }
  std::string wear = encodeWear(settings_.wear);
  if (!wear.empty()) p = kvSet(p, "wear", wear);
  return p;
}

void App::joinRoom(const std::string& room) {
  wantedRoom_ = room;
  if (!online()) {
    message_ = "Looking for the server to join " + room + "...";
    checkServer(false);
    buildRows();
    return;
  }
  peers_.clear();
  labelsDirty_ = true;
  roomClient_.join(settings_.server, room, profileText());
  message_ = "Joining " + room + "...";
  buildRows();
}

void App::leaveRoom() {
  wantedRoom_.clear();
  roomClient_.leave();
  voice_.stop();
  peers_.clear();
  labelsDirty_ = true;
  message_ = "Left the room.";
  refreshRooms();
  buildRows();
}

// Speakers whenever we're in a room; the microphone when the setting is on (and allowed).
void App::updateVoice() {
  if (!roomClient_.active()) {
    voice_.stop();
    return;
  }
  bool talk = settings_.voice;
  if (talk && hooks_.ensureMic && !hooks_.ensureMic()) {
    message_ = "Allow the microphone, then turn voice chat on again.";
    talk = false;
  }
  std::string err;
  if (!voice_.start(talk, &err)) message_ = err;
}

void App::announceScene() {
  if (!roomClient_.active() || !scene_) return;
  std::string s;
  s = kvSet(s, "name", scene_->name);
  s = kvSet(s, "size", std::to_string(scene_->bytes));
  s = kvSet(s, "flip", settings_.flip ? "1" : "0");
  char fl[32];
  snprintf(fl, sizeof fl, "%.4f", sceneFloor());
  s = kvSet(s, "floor", fl);
  roomClient_.sendScene(s);
  shareSceneFile();
}

// Our scan isn't on the server: upload it so everyone in the room can open it, then announce
// it again so they retry.
void App::shareSceneFile() {
  if (!scene_ || !online() || uploading_ || sceneEntry_.remote || sceneEntry_.location.empty()) return;
  if (sceneOnServer_.count(scene_->name)) return;
  for (const LibraryEntry& e : library_)
    if (e.remote && e.name == scene_->name) {
      sceneOnServer_.insert(e.name);
      return;
    }
  std::string server = settings_.server, name = scene_->name, path = sceneEntry_.location;
  std::string enc = urlEncode(name);
  uploading_ = true;
  uploadSent_ = 0;
  uploadTotal_ = scene_->bytes;
  background([this, server, enc, path, name]() -> std::function<void()> {
    std::string err;
    try {
      httpPutFile(server + "/splats/" + enc, path, uploadSent_);
    } catch (const std::exception& e) {
      err = e.what();
    }
    return [this, err, name] {
      uploading_ = false;
      if (err.empty() || err.find("409") != std::string::npos) {
        sceneOnServer_.insert(name);
        refreshLibrary();
        if (err.empty()) message_ = "Shared " + name + " with the room.";
        if (roomClient_.active() && scene_ && scene_->name == name) announceScene();
      } else {
        message_ = "Couldn't share " + name + ": " + err;
      }
      buildRows();
      panelTimer_ = 0;
    };
  });
}

// Someone opened a scene: open the same file (by name, ideally same size) from this
// headset or from the server.
void App::applyRoomScene(const std::string& scene, bool refreshed) {
  std::string name = kvGet(scene, "name");
  if (name.empty()) return;
  uint64_t size = strtoull(kvGet(scene, "size").c_str(), nullptr, 10);
  std::string flip = kvGet(scene, "flip");
  std::string floor = kvGet(scene, "floor");
  if (!floor.empty()) {
    hasRoomFloor_ = true;
    roomFloor_ = float(atof(floor.c_str()));
    roomFloorScene_ = name;
  }
  if (!flip.empty() && (flip == "1") != settings_.flip) {
    settings_.flip = flip == "1";
    if (scene_) placeScene();
  }
  if (scene_ && scene_->name == name && (!size || scene_->bytes == size)) {
    if (!floor.empty()) applyRoomFloor();
    return;
  }
  if (loading_ && loadingName_ == name) return;
  auto find = [&]() {
    const LibraryEntry* best = nullptr;
    for (const LibraryEntry& e : library_)
      if (e.name == name && (!best || (size && e.size == size && best->size != size) || (best->remote && !e.remote))) best = &e;
    return best;
  };
  const LibraryEntry* best = find();
  if (!best) {
    // It may have just been uploaded to the server: look again once.
    if (!refreshed) refreshLibrary([this, scene] { if (roomClient_.active()) applyRoomScene(scene, true); });
    message_ = "Waiting for " + name + " to reach the server...";
    return;
  }
  sceneFromRoom_ = true;
  startLoad(*best);
}

void App::handleRoomEvent(const RoomClient::Event& e) {
  auto setProfile = [&](Peer& p, const std::string& profile) {
    p.profile = profile;
    std::string name = kvGet(profile, "name");
    if (name != p.name) labelsDirty_ = true;
    p.name = name.empty() ? "Guest" : name;
    uint32_t c = parseColor(kvGet(profile, "color"));
    if (c != p.color) labelsDirty_ = true;
    p.color = c;
    p.avatarHash = kvGet(profile, "avatar");
    ensureAvatar(p.avatarHash);
    p.wear = decodeWear(kvGet(profile, "wear"));
    for (const WearItem& w : p.wear) ensureAvatar(w.hash);
    if (!p.wear.empty()) LOGI("%s wears: %s", p.name.c_str(), encodeWear(p.wear).c_str());
  };
  switch (e.kind) {
    case RoomClient::WELCOME:
      retryDelay_ = 0;
      peers_.clear();
      for (auto& [id, prof] : e.peers) setProfile(peers_[id], prof);
      message_ = "In room " + roomClient_.room() + (e.peers.empty() ? " (just you so far)" : "");
      if (!e.text.empty()) applyRoomScene(e.text);
      else announceScene();
      labelsDirty_ = true;
      updateVoice();
      if (ballActive_ && ballMine_) sendBallState();  // bring our ball into the room
      break;
    case RoomClient::JOIN:
      setProfile(peers_[e.id], e.text);
      message_ = peers_[e.id].name + " joined";
      break;
    case RoomClient::LEAVE:
      if (peers_.count(e.id)) message_ = peers_[e.id].name + " left";
      peers_.erase(e.id);
      voice_.dropPeer(e.id);
      labelsDirty_ = true;
      break;
    case RoomClient::PROFILE:
      setProfile(peers_[e.id], e.text);
      break;
    case RoomClient::POSE: {
      if (e.pose.size() < POSE_BYTES) break;
      const uint8_t* p = e.pose.data();
      uint32_t ver;
      memcpy(&ver, p, 4);
      if (ver != POSE_VERSION) break;
      float f[24];
      for (int i = 0; i < 24; i++) f[i] = getF(p + 4 + i * 4);
      PoseMsg m;
      m.head = Vec3(f[0], f[1], f[2]);
      m.headRot = Quat(f[3], f[4], f[5], f[6]).normalized();
      m.left = Vec3(f[7], f[8], f[9]);
      m.leftRot = Quat(f[10], f[11], f[12], f[13]).normalized();
      m.right = Vec3(f[14], f[15], f[16]);
      m.rightRot = Quat(f[17], f[18], f[19], f[20]).normalized();
      m.scale = f[21] > 0 ? f[21] : 1;
      m.height = std::clamp(f[22], 0.5f, 2.5f);
      m.floor = f[23];
      memcpy(&m.flags, p + 4 + 24 * 4, 4);
      Peer& peer = peers_[e.id];
      peer.target = m;
      if (!peer.hasPose) peer.shown = m;
      peer.hasPose = true;
      break;
    }
    case RoomClient::SCENE:
      applyRoomScene(e.text);
      break;
    case RoomClient::VOICE:
      voice_.receive(e.id, e.pose.data(), e.pose.size());
      break;
    case RoomClient::BALL:
      receiveBall(e.id, e.pose);
      break;
    case RoomClient::ERROR_EV:
      if (e.id == 1 && !wantedRoom_.empty()) {
        // Dropped out: the scan and everything else stays; get back in when the server answers.
        message_ = "Lost the connection to " + wantedRoom_ + ". Reconnecting...";
        LOGI("Room %s: %s", wantedRoom_.c_str(), e.text.c_str());
        serverState_ = Server::Offline;
        scheduleRetry();
      } else {
        message_ = e.text;
        wantedRoom_.clear();
      }
      voice_.stop();
      peers_.clear();
      labelsDirty_ = true;
      buildRows();
      break;
  }
  if (e.kind != RoomClient::POSE && e.kind != RoomClient::VOICE && e.kind != RoomClient::BALL) {
    buildRows();
    panelTimer_ = 0;
  }
}

Mat4 App::placeFrame() const { return Mat4::trs(place_.pos, place_.rot, place_.scale); }

BodyInput App::bodyFromPose(const PoseMsg& p) const {
  Mat4 f = placeFrame();
  BodyInput in;
  in.headPos = f.point(p.head);
  in.headRot = (place_.rot * p.headRot).normalized();
  in.leftValid = p.flags & 1;
  in.rightValid = p.flags & 2;
  in.leftPos = f.point(p.left);
  in.leftRot = (place_.rot * p.leftRot).normalized();
  in.rightPos = f.point(p.right);
  in.rightRot = (place_.rot * p.rightRot).normalized();
  in.worldScale = place_.scale / p.scale;
  in.eyeHeight = p.height;
  in.floorY = commonFloorY(in.headPos, in.eyeHeight, in.worldScale, f.point(Vec3(p.head.x, p.floor, p.head.z)).y);
  return in;
}

BodyInput App::selfBody() const {
  BodyInput in;
  in.headPos = headPos_;
  in.headRot = headRot_;
  in.leftValid = hands_[0].gripValid;
  in.rightValid = hands_[1].gripValid;
  in.leftPos = hands_[0].gripPos;
  in.leftRot = hands_[0].gripRot;
  in.rightPos = hands_[1].gripPos;
  in.rightRot = hands_[1].gripRot;
  in.eyeHeight = settings_.eyeHeight;
  in.floorY = commonFloorY(headPos_, in.eyeHeight, 1, 0);
  return in;
}

void App::updateTogether(float dt) {
  runMainQueue();
  for (const RoomClient::Event& e : roomClient_.poll()) handleRoomEvent(e);

  // Look for the server again now and then, while someone would notice it coming back.
  if (serverState_ == Server::Offline && !checking_ && (menuOpen_ || !wantedRoom_.empty()) && now() >= retryAt_) checkServer(false);

  // Rooms list stays fresh while the menu is open.
  roomsTimer_ -= dt;
  if (menuOpen_ && !roomClient_.active() && roomsTimer_ <= 0) {
    roomsTimer_ = 4;
    refreshRooms();
  }

  // Our pose, in scene coordinates so everyone lines up whatever they did to their view.
  poseTimer_ -= dt;
  if (roomClient_.active() && headValid_ && poseTimer_ <= 0) {
    poseTimer_ = 1 / POSE_HZ;
    Mat4 inv = placeFrame().inverseTRS();
    Quat rinv = place_.rot.conj();
    std::vector<uint8_t> out;
    out.reserve(POSE_BYTES);
    uint8_t v[4];
    memcpy(v, &POSE_VERSION, 4);
    out.insert(out.end(), v, v + 4);
    putPose(out, inv.point(headPos_), rinv * headRot_);
    putPose(out, inv.point(hands_[0].gripPos), rinv * hands_[0].gripRot);
    putPose(out, inv.point(hands_[1].gripPos), rinv * hands_[1].gripRot);
    putF(out, place_.scale);
    putF(out, settings_.eyeHeight);
    putF(out, inv.point(Vec3(headPos_.x, 0, headPos_.z)).y);
    uint32_t flags = (hands_[0].gripValid ? 1u : 0u) | (hands_[1].gripValid ? 2u : 0u);
    memcpy(v, &flags, 4);
    out.insert(out.end(), v, v + 4);
    roomClient_.sendPose(out);
    static int sent = 0;
    if (sent++ % 200 == 0) LOGI("Room: sent %d poses, %zu peers", sent, peers_.size());
  }

  if (roomClient_.active() && voice_.talking())
    for (const auto& f : voice_.takeOutgoing()) roomClient_.sendVoice(f);

  // Smooth remote poses (they arrive at 20 Hz) and pose their avatars.
  float k = 1 - std::exp(-14 * dt);
  for (auto& [id, p] : peers_) {
    if (!p.hasPose) continue;
    PoseMsg& s = p.shown;
    const PoseMsg& t = p.target;
    s.head = lerp(s.head, t.head, k);
    s.left = lerp(s.left, t.left, k);
    s.right = lerp(s.right, t.right, k);
    s.headRot = Quat::slerp(s.headRot, t.headRot, k);
    s.leftRot = Quat::slerp(s.leftRot, t.leftRot, k);
    s.rightRot = Quat::slerp(s.rightRot, t.rightRot, k);
    s.scale = t.scale;
    s.height = t.height;
    s.floor = t.floor;
    s.flags = t.flags;
    auto it = avatarCache_.find(p.avatarHash);
    if (it != avatarCache_.end() && p.poseFor != p.avatarHash) {
      p.pose = std::make_unique<AvatarPose>(it->second.model.get());
      p.poseFor = p.avatarHash;
    }
    if (it == avatarCache_.end()) p.pose.reset(), p.poseFor.clear();
    if (p.pose) p.pose->update(bodyFromPose(s), dt);
    // Their voice comes from their head: quieter with distance, panned by direction.
    if (voice_.running() && headValid_) {
      Vec3 d = bodyFromPose(s).headPos - headPos_;
      Vec3 local = headRot_.conj().rotate(d);
      float dist = length(d);
      voice_.setSpatial(id, std::clamp(1.5f / std::max(1.5f, dist), 0.12f, 1.f), local.x / std::max(dist, 0.4f));
    }
  }

  // Our own body (mirrors show it even when "Show my body" is off).
  if (selfPose_ && (settings_.showBody || mirrorActive_ || !settings_.wear.empty()) && headValid_) selfPose_->update(selfBody(), dt);

  if (labelsDirty_) redrawLabels();
}

void App::redrawLabels() {
  labelsDirty_ = false;
  labels_.clear();
  int row = 0;
  for (auto& [id, p] : peers_) {
    if (row >= LABEL_ROWS) {
      p.labelRow = -1;
      continue;
    }
    p.labelRow = row;
    int y = row * LABEL_ROW_H;
    int tw = labels_.text(p.name, 0, 0, 1.2f, 0, false, 900);
    int w = tw + 70;
    labels_.fill(0, y + 4, w, y + LABEL_ROW_H - 4, 0xd0181410);
    uint32_t c = p.color;
    labels_.fill(14, y + 22, 34, y + 42, 0xff000000 | (c >> 16 & 0xff) | (c & 0xff00) | (c & 0xff) << 16);
    labels_.text(p.name, 50, y + 46, 1.2f, 0xffffff, true, 900);
    p.labelW = float(w);
    row++;
  }
  renderer_.setLabelPixels(labels_.pixels());
}

void App::togetherDrawables(std::vector<Prim>& prims, std::vector<AvatarDraw>& draws, bool& hideControllers) {
  hideControllers = false;
  auto cube = [&](Vec3 pos, Quat rot, Vec3 size, uint32_t color, uint8_t visible = SEE_BOTH) {
    Prim p;
    p.visible = visible;
    Mat4 s = Mat4::identity();
    s.at(0, 0) = size.x;
    s.at(1, 1) = size.y;
    s.at(2, 2) = size.z;
    p.model = Mat4::trs(pos, rot, 1) * s;
    p.color[0] = float(color >> 16 & 0xff) / 255;
    p.color[1] = float(color >> 8 & 0xff) / 255;
    p.color[2] = float(color & 0xff) / 255;
    p.color[3] = 1;
    prims.push_back(p);
  };
  // Simple avatar: head, torso and hands in their color.
  auto simpleAvatar = [&](const BodyInput& in, uint32_t color, uint8_t visible) {
    float s = in.worldScale;
    Quat yaw = Quat::axisAngle({0, 1, 0}, yawOf(in.headRot));
    cube(in.headPos, in.headRot, Vec3(0.18f, 0.22f, 0.2f) * s, color, visible);
    cube(in.headPos + in.headRot.rotate(Vec3(0, 0.01f, -0.1f) * s), in.headRot, Vec3(0.15f, 0.06f, 0.02f) * s, 0x202020, visible);
    float torsoTop = in.headPos.y - 0.22f * s, torsoH = std::max(0.2f * s, (torsoTop - in.floorY) * 0.55f);
    cube(Vec3(in.headPos.x, torsoTop - torsoH / 2, in.headPos.z), yaw, Vec3(0.34f * s, torsoH, 0.18f * s), color, visible);
    if (in.leftValid) cube(in.leftPos, in.leftRot, Vec3(0.06f, 0.06f, 0.11f) * s, color, visible);
    if (in.rightValid) cube(in.rightPos, in.rightRot, Vec3(0.06f, 0.06f, 0.11f) * s, color, visible);
  };

  // Ourselves: headless body in our own view, the whole avatar in mirrors.
  if (headValid_) {
    BodyInput in = selfBody();
    auto it = avatarCache_.find(selfAvatarHash_);
    const AvatarPose* pose = selfPose_ && it != avatarCache_.end() ? selfPose_.get() : nullptr;
    if (pose) {
      if (settings_.showBody) {
        draws.push_back({it->second.handle, &pose->joints(), {1, 1, 1, 1}, SEE_DIRECT});
        hideControllers = true;
      }
      if (mirrorActive_) draws.push_back({it->second.handle, &pose->fullJoints(), {1, 1, 1, 1}, SEE_MIRROR});
    } else if (mirrorActive_) {
      simpleAvatar(in, kColors[settings_.color & 7], SEE_MIRROR);
    }
    wearDrawables(settings_.wear, pose, in, true, draws);
  }

  for (auto& [id, p] : peers_) {
    if (!p.hasPose) continue;
    BodyInput in = bodyFromPose(p.shown);
    Vec3 labelPos;
    if (p.pose && avatarCache_.count(p.avatarHash)) {
      draws.push_back({avatarCache_[p.avatarHash].handle, &p.pose->joints(), {1, 1, 1, 1}});
      labelPos = p.pose->headTop();
    } else {
      simpleAvatar(in, p.color, SEE_BOTH);
      labelPos = in.headPos + Vec3(0, 0.25f * in.worldScale, 0);
    }
    wearDrawables(p.wear, p.pose && avatarCache_.count(p.avatarHash) ? p.pose.get() : nullptr, in, false, draws);
    if (p.labelRow >= 0 && headValid_) {
      Prim l;
      l.quad = true;
      l.texture = 1;
      Vec3 d = headPos_ - labelPos;
      float h = 0.07f * std::max(1.f, length(d) / 2.5f);  // stays readable further away
      float w = h * p.labelW / float(LABEL_ROW_H);
      Mat4 s = Mat4::identity();
      s.at(0, 0) = w;
      s.at(1, 1) = h;
      l.model = Mat4::trs(labelPos + Vec3(0, h / 2, 0), Quat::axisAngle({0, 1, 0}, std::atan2(d.x, d.z)), 1) * s;
      float white[4] = {1, 1, 1, 1};
      memcpy(l.color, white, sizeof white);
      float v0 = float(p.labelRow * LABEL_ROW_H) / float(Renderer::LABEL_H);
      float v1 = float((p.labelRow + 1) * LABEL_ROW_H) / float(Renderer::LABEL_H);
      float u1 = p.labelW / float(Renderer::LABEL_W);
      float uv[4] = {0, v0, u1, v1};
      memcpy(l.uv, uv, sizeof uv);
      prims.push_back(l);
      // Talking: a small green light left of the name tag.
      if (voice_.level(id) > 0.08f) {
        Quat face = Quat::axisAngle({0, 1, 0}, std::atan2(d.x, d.z));
        cube(labelPos + Vec3(0, h / 2, 0) + face.rotate(Vec3(-w / 2 - h * 0.4f, 0, 0)), face, Vec3(h, h, h) * 0.45f, 0x4cff7a);
      }
    }
  }
}

// ------------------------------------------------------------------ menu

void App::addTogetherRows(const std::function<void(const std::string&, const std::string&, int, bool)>& add) {
  add("Together", "", ROW_T_NONE, true);
  if (roomClient_.active()) {
    std::string people = settings_.name + " (you)";
    for (auto& [id, p] : peers_) people += ", " + p.name;
    add("Room " + roomClient_.room(), std::to_string(peers_.size() + 1) + " here", ROW_T_NONE, false);
    add(people, "", ROW_T_NONE, true);
    add("Voice chat (microphone)", !settings_.voice ? "Off" : voice_.talking() ? "On" : "On (no mic)", ROW_T_VOICE, false);
    add("Leave room", "", ROW_T_LEAVE, false);
  } else if (!wantedRoom_.empty()) {
    add("Reconnecting to " + wantedRoom_ + "...", "", ROW_T_NONE, false);
    add("Stop trying", "", ROW_T_LEAVE, false);
  } else if (online()) {
    for (size_t i = 0; i < rooms_.size(); i++)
      add("Join " + rooms_[i].name + (rooms_[i].people.empty() ? "" : ": " + rooms_[i].people),
          std::to_string(rooms_[i].count) + (rooms_[i].count == 1 ? " person" : " people"), ROW_T_ROOM0 - int(i), false);
    add("Create a room", "", ROW_T_CREATE, false);
  }
  add("Name", settings_.name, ROW_T_NONE, false);
  add("Color", kColorNames[settings_.color & 7], ROW_T_COLOR, false);
  std::string av = settings_.avatar.empty() ? "Simple" : displayName(settings_.avatar);
  if (settings_.avatar.rfind("http://", 0) == 0) av = "[PC] " + av;
  add("Avatar", av, ROW_T_AVATAR, false);
  if (!settings_.avatar.empty()) add("Show my body", settings_.showBody ? "On" : "Off", ROW_T_BODY, false);
  char h[48];
  snprintf(h, sizeof h, "%.2f m (stand up, press)", settings_.eyeHeight);
  add("Eye height", h, ROW_T_HEIGHT, false);
  add("PC server (press to search)", online() ? settings_.server : checking_ ? "searching..." : "not found", ROW_T_DISCOVER, false);
}

bool App::activateTogetherRow(int a, int dir) {
  if (a <= ROW_T_ROOM0 && a > ROW_T_ROOM0 - 1000) {
    size_t i = size_t(ROW_T_ROOM0 - a);
    if (i < rooms_.size()) joinRoom(rooms_[i].name);
    return true;
  }
  switch (a) {
    case ROW_T_DISCOVER:
      checkServer(true);
      break;
    case ROW_T_CREATE: {
      uint32_t r = uint32_t(now() * 1e6);
      std::string code = std::string(kWords[r % 26]) + "-" + kWords[(r / 26) % 26] + "-" + std::to_string(100 + (r / 676) % 900);
      joinRoom(code);
      break;
    }
    case ROW_T_LEAVE: leaveRoom(); break;
    case ROW_T_COLOR:
      settings_.color = (settings_.color + 8 + dir) % 8;
      labelsDirty_ = true;
      if (roomClient_.active()) roomClient_.sendProfile(profileText());
      break;
    case ROW_T_AVATAR: {
      if (avatarFiles_.empty()) refreshModelFiles();
      std::vector<std::string> opts = {""};
      opts.insert(opts.end(), avatarFiles_.begin(), avatarFiles_.end());
      size_t i = 0;
      for (size_t k = 0; k < opts.size(); k++)
        if (opts[k] == settings_.avatar) i = k;
      settings_.avatar = opts[(i + opts.size() + (dir < 0 ? -1 : 1)) % opts.size()];
      loadSelfAvatar();
      break;
    }
    case ROW_T_BODY: settings_.showBody = !settings_.showBody; break;
    case ROW_T_VOICE:
      settings_.voice = !settings_.voice;
      updateVoice();
      break;
    case ROW_T_HEIGHT:
      if (headValid_ && headPos_.y > 0.8f) {
        settings_.eyeHeight = headPos_.y;
        if (roomClient_.active()) roomClient_.sendProfile(profileText());
      }
      break;
    default: return false;
  }
  settings_.save(hooks_.settingsPath);
  buildRows();
  return true;
}
