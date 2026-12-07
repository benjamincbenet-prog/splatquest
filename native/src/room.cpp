#include "room.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>

#include "log.h"

namespace {

// Client -> server message types. (Named apart from RoomClient::Kind, the server -> client
// types, which would otherwise shadow them inside RoomClient's methods.)
constexpr uint8_t SEND_HELLO = 1, SEND_POSE = 2, SEND_PROFILE = 3, SEND_SCENE = 4, SEND_VOICE = 5, SEND_BALL = 6;
constexpr int DISCOVERY_PORT = 8089;

struct HostPort {
  std::string host, port, path;
};

HostPort split(const std::string& url) {
  const std::string pre = "http://";
  if (url.compare(0, pre.size(), pre) != 0) throw std::runtime_error("Server must be an http:// URL");
  std::string rest = url.substr(pre.size());
  HostPort hp;
  size_t slash = rest.find('/');
  hp.path = slash == std::string::npos ? "/" : rest.substr(slash);
  std::string hostport = rest.substr(0, slash);
  size_t colon = hostport.rfind(':');
  hp.host = colon == std::string::npos ? hostport : hostport.substr(0, colon);
  hp.port = colon == std::string::npos ? "80" : hostport.substr(colon + 1);
  return hp;
}

int connectTo(const HostPort& hp) {
  addrinfo hints{}, *res = nullptr;
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(hp.host.c_str(), hp.port.c_str(), &hints, &res) != 0 || !res)
    throw std::runtime_error("Can't resolve " + hp.host);
  int fd = -1;
  for (addrinfo* a = res; a; a = a->ai_next) {
    fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
    if (fd < 0) continue;
    if (connect(fd, a->ai_addr, a->ai_addrlen) == 0) break;
    close(fd);
    fd = -1;
  }
  freeaddrinfo(res);
  if (fd < 0) throw std::runtime_error("Can't connect to " + hp.host + ":" + hp.port);
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  return fd;
}

void sendAll(int fd, const void* data, size_t n) {
  auto* p = static_cast<const uint8_t*>(data);
  while (n) {
    ssize_t r = send(fd, p, n, MSG_NOSIGNAL);
    if (r <= 0) throw std::runtime_error("Connection lost");
    p += r;
    n -= size_t(r);
  }
}

bool recvAll(int fd, void* data, size_t n) {
  auto* p = static_cast<uint8_t*>(data);
  while (n) {
    ssize_t r = recv(fd, p, n, 0);
    if (r <= 0) return false;
    p += r;
    n -= size_t(r);
  }
  return true;
}

// Reads the HTTP response head; returns the status code and Content-Length (or -1).
int readHead(int fd, long long* length) {
  std::string head;
  char c;
  while (head.size() < 65536 && head.find("\r\n\r\n") == std::string::npos) {
    if (recv(fd, &c, 1, 0) != 1) throw std::runtime_error("HTTP connection closed");
    head += c;
  }
  int status = 0;
  sscanf(head.c_str(), "HTTP/%*s %d", &status);
  *length = -1;
  for (size_t p = 0; (p = head.find('\n', p)) != std::string::npos; p++)
    if (strncasecmp(head.c_str() + p + 1, "content-length:", 15) == 0) *length = atoll(head.c_str() + p + 16);
  return status;
}

uint32_t rd32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

}  // namespace

uint64_t fnv1a64(const uint8_t* data, size_t n) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < n; i++) h = (h ^ data[i]) * 0x100000001b3ull;
  return h;
}

std::string kvGet(const std::string& text, const std::string& key) {
  size_t p = 0;
  while (p < text.size()) {
    size_t eol = text.find('\n', p);
    if (eol == std::string::npos) eol = text.size();
    if (text.compare(p, key.size(), key) == 0 && p + key.size() < text.size() && text[p + key.size()] == '=')
      return text.substr(p + key.size() + 1, eol - p - key.size() - 1);
    p = eol + 1;
  }
  return "";
}

std::string kvSet(std::string text, const std::string& key, const std::string& value) {
  std::string out;
  size_t p = 0;
  while (p < text.size()) {
    size_t eol = text.find('\n', p);
    if (eol == std::string::npos) eol = text.size();
    std::string line = text.substr(p, eol - p);
    if (!(line.compare(0, key.size(), key) == 0 && line.size() > key.size() && line[key.size()] == '=') && !line.empty())
      out += line + "\n";
    p = eol + 1;
  }
  std::string clean;
  for (char c : value) clean += c == '\n' ? ' ' : c;
  return out + key + "=" + clean + "\n";
}

std::vector<uint8_t> httpGetBytes(const std::string& url, size_t maxBytes) {
  HostPort hp = split(url);
  int fd = connectTo(hp);
  std::vector<uint8_t> body;
  try {
    std::string req = "GET " + hp.path + " HTTP/1.0\r\nHost: " + hp.host + "\r\n\r\n";
    sendAll(fd, req.data(), req.size());
    long long len;
    int status = readHead(fd, &len);
    if (status != 200) throw std::runtime_error("HTTP " + std::to_string(status));
    uint8_t buf[65536];
    for (ssize_t r; (r = recv(fd, buf, sizeof buf, 0)) > 0;) {
      body.insert(body.end(), buf, buf + r);
      if (body.size() > maxBytes) throw std::runtime_error("Download too large");
    }
  } catch (...) {
    close(fd);
    throw;
  }
  close(fd);
  return body;
}

void httpPut(const std::string& url, const std::vector<uint8_t>& body) {
  HostPort hp = split(url);
  int fd = connectTo(hp);
  try {
    std::string req = "PUT " + hp.path + " HTTP/1.0\r\nHost: " + hp.host + "\r\nContent-Length: " +
                      std::to_string(body.size()) + "\r\n\r\n";
    sendAll(fd, req.data(), req.size());
    sendAll(fd, body.data(), body.size());
    long long len;
    int status = readHead(fd, &len);
    if (status != 200) throw std::runtime_error("Upload failed: HTTP " + std::to_string(status));
  } catch (...) {
    close(fd);
    throw;
  }
  close(fd);
}

void httpPutFile(const std::string& url, const std::string& path, std::atomic<uint64_t>& sent) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) throw std::runtime_error("Can't open " + path);
  fseeko(f, 0, SEEK_END);
  long long size = ftello(f);
  fseeko(f, 0, SEEK_SET);
  HostPort hp = split(url);
  int fd = -1;
  try {
    fd = connectTo(hp);
    std::string req = "PUT " + hp.path + " HTTP/1.0\r\nHost: " + hp.host + "\r\nContent-Length: " +
                      std::to_string(size) + "\r\n\r\n";
    sendAll(fd, req.data(), req.size());
    std::vector<uint8_t> buf(1 << 20);
    for (size_t n; (n = fread(buf.data(), 1, buf.size(), f)) > 0;) {
      sendAll(fd, buf.data(), n);
      sent += n;
    }
    long long len;
    int status = readHead(fd, &len);
    if (status != 200) throw std::runtime_error("Upload failed: HTTP " + std::to_string(status));
  } catch (...) {
    fclose(f);
    if (fd >= 0) close(fd);
    throw;
  }
  fclose(f);
  close(fd);
}

std::string discoverServer(int timeoutMs) {
  // adb reverse (USB) first: a server on localhost answers immediately.
  try {
    httpGetBytes("http://127.0.0.1:8080/rooms.txt", 1 << 16);
    return "http://127.0.0.1:8080";
  } catch (const std::exception&) {
  }
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return "";
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(DISCOVERY_PORT);
  to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
  const char ask[] = "SPLATQUEST?";
  sendto(fd, ask, sizeof ask - 1, 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
  pollfd pfd{fd, POLLIN, 0};
  std::string found;
  if (poll(&pfd, 1, timeoutMs) > 0) {
    char buf[128];
    sockaddr_in from{};
    socklen_t fl = sizeof from;
    ssize_t n = recvfrom(fd, buf, sizeof buf - 1, 0, reinterpret_cast<sockaddr*>(&from), &fl);
    if (n > 11 && memcmp(buf, "SPLATQUEST ", 11) == 0) {
      buf[n] = 0;
      char ip[64];
      inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
      found = std::string("http://") + ip + ":" + std::string(buf + 11);
    }
  }
  close(fd);
  return found;
}

// ------------------------------------------------------------------ RoomClient

RoomClient::~RoomClient() { leave(); }

void RoomClient::join(const std::string& server, const std::string& room, const std::string& profile) {
  leave();
  server_ = server;
  room_ = room;
  hello_ = room + "\n" + profile;
  running_ = true;
  out_.clear();
  posePending_ = false;
  reader_ = std::thread([this] { readLoop(); });
}

void RoomClient::leave() {
  if (!running_ && !reader_.joinable()) return;
  running_ = false;
  int fd = fd_.exchange(-1);
  if (fd >= 0) {
    shutdown(fd, SHUT_RDWR);
    close(fd);
  }
  cv_.notify_all();
  if (reader_.joinable()) reader_.join();
  if (writer_.joinable()) writer_.join();
  room_.clear();
}

void RoomClient::queue(uint8_t kind, const std::string& payload) {
  std::vector<uint8_t> f(5 + payload.size());
  uint32_t len = uint32_t(payload.size() + 1);
  memcpy(f.data(), &len, 4);
  f[4] = kind;
  memcpy(f.data() + 5, payload.data(), payload.size());
  {
    std::lock_guard<std::mutex> l(mu_);
    out_.push_back(std::move(f));
  }
  cv_.notify_one();
}

void RoomClient::sendPose(const std::vector<uint8_t>& pose) {
  {
    std::lock_guard<std::mutex> l(mu_);
    pose_ = pose;
    posePending_ = true;
  }
  cv_.notify_one();
}

void RoomClient::sendProfile(const std::string& profile) { queue(SEND_PROFILE, profile); }
void RoomClient::sendScene(const std::string& scene) { queue(SEND_SCENE, scene); }

void RoomClient::sendBall(const std::vector<uint8_t>& state) { queue(SEND_BALL, std::string(state.begin(), state.end())); }

void RoomClient::sendVoice(const std::vector<uint8_t>& frame) {
  {
    std::lock_guard<std::mutex> l(mu_);
    if (out_.size() > 50) return;  // the link is backed up: drop audio rather than lag
  }
  queue(SEND_VOICE, std::string(frame.begin(), frame.end()));
}

std::vector<RoomClient::Event> RoomClient::poll() {
  std::lock_guard<std::mutex> l(mu_);
  std::vector<Event> out;
  out.swap(events_);
  return out;
}

void RoomClient::writeLoop() {
  while (running_) {
    std::vector<uint8_t> frame;
    {
      std::unique_lock<std::mutex> l(mu_);
      cv_.wait(l, [&] { return !running_ || !out_.empty() || posePending_; });
      if (!running_) return;
      if (!out_.empty()) {
        frame = std::move(out_.front());
        out_.pop_front();
      } else {
        uint32_t len = uint32_t(pose_.size() + 1);
        frame.resize(5 + pose_.size());
        memcpy(frame.data(), &len, 4);
        frame[4] = SEND_POSE;
        memcpy(frame.data() + 5, pose_.data(), pose_.size());
        posePending_ = false;
      }
    }
    int fd = fd_;
    if (fd < 0) {
      LOGE("Room writer: no socket");
      return;
    }
    try {
      sendAll(fd, frame.data(), frame.size());
    } catch (const std::exception& e) {
      LOGE("Room writer stopped: %s (errno %d)", e.what(), errno);
      return;  // the reader notices and reports
    }
  }
  LOGI("Room writer done");
}

void RoomClient::readLoop() {
  auto push = [&](Event e) {
    std::lock_guard<std::mutex> l(mu_);
    events_.push_back(std::move(e));
  };
  int fd = -1;
  try {
    HostPort hp = split(server_);
    fd = connectTo(hp);
    fd_ = fd;
    std::string req = "GET /relay HTTP/1.0\r\nHost: " + hp.host + "\r\n\r\n";
    sendAll(fd, req.data(), req.size());
    long long len;
    if (readHead(fd, &len) != 200) throw std::runtime_error("The server has no room relay (update serve.py)");
    queue(SEND_HELLO, hello_);
    writer_ = std::thread([this] { writeLoop(); });
    std::vector<uint8_t> buf;
    while (running_) {
      uint8_t head[5];
      if (!recvAll(fd, head, 5)) break;
      uint32_t n = rd32(head);
      if (n < 1 || n > (1u << 20)) break;
      buf.resize(n - 1);
      if (n > 1 && !recvAll(fd, buf.data(), n - 1)) break;
      Event e;
      e.kind = Kind(head[4]);
      const uint8_t* p = buf.data();
      size_t left = buf.size();
      if (left < 4) continue;
      e.id = rd32(p);
      if (e.kind == WELCOME) {
        size_t off = 8;
        uint32_t count = left >= 8 ? rd32(p + 4) : 0;
        for (uint32_t i = 0; i < count && off + 8 <= left; i++) {
          uint32_t id = rd32(p + off), l = rd32(p + off + 4);
          off += 8;
          if (off + l > left) break;
          e.peers.push_back({id, std::string(reinterpret_cast<const char*>(p + off), l)});
          off += l;
        }
        if (off + 4 <= left) {
          uint32_t l = rd32(p + off);
          if (off + 4 + l <= left) e.text.assign(reinterpret_cast<const char*>(p + off + 4), l);
        }
      } else if (e.kind == POSE || e.kind == VOICE || e.kind == BALL) {
        e.pose.assign(p + 4, p + left);
      } else {
        e.text.assign(reinterpret_cast<const char*>(p + 4), left - 4);
      }
      push(std::move(e));
    }
    if (running_) push({ERROR_EV, 0, "Disconnected from the room server", {}, {}});
  } catch (const std::exception& ex) {
    if (running_) push({ERROR_EV, 0, ex.what(), {}, {}});
  }
  running_ = false;
  cv_.notify_all();
  int old = fd_.exchange(-1);
  if (old >= 0) close(old);
}
