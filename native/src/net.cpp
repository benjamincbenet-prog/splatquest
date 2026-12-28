#include "net.h"

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>

std::atomic<bool> netShutdown{false};

namespace {

// Waits in short slices so cancelling takes effect quickly. False: timed out or cancelled.
bool waitFor(int fd, short events, int timeoutMs, const std::atomic<bool>* cancel) {
  auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  for (;;) {
    if (netShutdown || (cancel && *cancel)) return false;
    auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
    if (left <= 0) return false;
    pollfd p{fd, events, 0};
    int r = poll(&p, 1, int(std::min<long long>(left, 100)));
    if (r > 0) return true;
    if (r < 0 && errno != EINTR) return false;
  }
}

}  // namespace

int connectTcp(const std::string& host, const std::string& port, const std::atomic<bool>* cancel) {
  addrinfo hints{}, *res = nullptr;
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) throw NetError("Can't resolve " + host);
  int fd = -1;
  for (addrinfo* a = res; a; a = a->ai_next) {
    fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
    if (fd < 0) continue;
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    bool ok = connect(fd, a->ai_addr, a->ai_addrlen) == 0;
    if (!ok && errno == EINPROGRESS && waitFor(fd, POLLOUT, CONNECT_TIMEOUT_MS, cancel)) {
      int err = 0;
      socklen_t len = sizeof err;
      ok = getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0;
    }
    if (ok) {
      fcntl(fd, F_SETFL, flags);
      break;
    }
    close(fd);
    fd = -1;
  }
  freeaddrinfo(res);
  if (fd < 0) throw NetError("Can't connect to " + host + ":" + port);
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  timeval tv{READ_TIMEOUT_MS / 1000, 0};
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
  int idle = 6, intvl = 3, cnt = 3;
  setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
  setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof intvl);
  setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof cnt);
  // Notice a PC that went to sleep or dropped off Wi-Fi: data unacknowledged this long ends the connection.
  unsigned int userTimeout = READ_TIMEOUT_MS;
  setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &userTimeout, sizeof userTimeout);
  return fd;
}

size_t netRecv(int fd, void* dst, size_t n, const std::atomic<bool>* cancel) {
  if (!waitFor(fd, POLLIN, READ_TIMEOUT_MS, cancel)) throw NetError("The server stopped answering");
  ssize_t r = recv(fd, dst, n, 0);
  if (r < 0) throw NetError("Connection lost");
  return size_t(r);
}

void netSendAll(int fd, const void* data, size_t n) {
  auto* p = static_cast<const uint8_t*>(data);
  while (n) {
    if (netShutdown) throw NetError("Closing");
    ssize_t r = send(fd, p, std::min<size_t>(n, 1 << 18), MSG_NOSIGNAL);
    if (r <= 0) throw NetError("Connection lost");
    p += r;
    n -= size_t(r);
  }
}
