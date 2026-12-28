#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Client for serve.py's room relay (see relay.py for the wire format).
class RoomClient {
 public:
  enum Kind { WELCOME = 10, JOIN = 11, LEAVE = 12, PROFILE = 13, POSE = 14, SCENE = 15, VOICE = 16, BALL = 17, ERROR_EV = 99 };
  struct Event {
    Kind kind;
    uint32_t id = 0;
    // ERROR_EV: id 1 = the connection failed (worth retrying), 0 = the server refused.
    std::string text;           // profile / scene key=value text, or the error message
    std::vector<uint8_t> pose;  // POSE, VOICE, BALL
    // WELCOME: our id in `id`, everyone already there, and the room's current scene.
    std::vector<std::pair<uint32_t, std::string>> peers;
  };

  ~RoomClient();
  // server: "http://host:port". Connects on a background thread; events report the outcome.
  void join(const std::string& server, const std::string& room, const std::string& profile);
  void leave();
  bool active() const { return running_; }
  const std::string& room() const { return room_; }

  void sendPose(const std::vector<uint8_t>& pose);  // latest wins
  void sendProfile(const std::string& profile);
  void sendScene(const std::string& scene);
  void sendVoice(const std::vector<uint8_t>& frame);
  void sendBall(const std::vector<uint8_t>& state);
  std::vector<Event> poll();

 private:
  void readLoop();
  void writeLoop();
  void queue(uint8_t kind, const std::string& payload);

  std::string server_, room_, hello_;
  std::atomic<bool> running_{false}, stop_{false};
  std::atomic<int> fd_{-1};
  std::thread reader_, writer_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::vector<uint8_t>> out_;
  std::vector<uint8_t> pose_;
  bool posePending_ = false;
  std::vector<Event> events_;
};

// "key=value" lines helpers for profiles and scenes.
std::string kvGet(const std::string& text, const std::string& key);
std::string kvSet(std::string text, const std::string& key, const std::string& value);

// Small HTTP helpers (blocking): GET into memory, PUT a body.
std::vector<uint8_t> httpGetBytes(const std::string& url, size_t maxBytes);
void httpPut(const std::string& url, const std::vector<uint8_t>& body);
// PUT a file, streamed; `sent` counts bytes as they go. Throws on failure (HTTP 409: already there).
void httpPutFile(const std::string& url, const std::string& path, std::atomic<uint64_t>& sent);

// Finds serve.py on the local network (UDP broadcast); returns "http://ip:port" or "".
std::string discoverServer(int timeoutMs);

uint64_t fnv1a64(const uint8_t* data, size_t n);
