#pragma once
#include <sys/types.h>

#include <atomic>
#include <cstddef>
#include <stdexcept>
#include <string>

// Sockets that never hang the app: every connect and read has a deadline and can be cancelled.

// The server can't be reached or stopped answering (as opposed to answering with an error).
struct NetError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

constexpr int CONNECT_TIMEOUT_MS = 2500, READ_TIMEOUT_MS = 8000;

// Set while the app shuts down: pending connects, reads and uploads give up quickly.
extern std::atomic<bool> netShutdown;

// Connected TCP socket (blocking, TCP_NODELAY). Throws NetError. `cancel` may be null.
int connectTcp(const std::string& host, const std::string& port, const std::atomic<bool>* cancel = nullptr);

// Like recv(), with a deadline: returns 0 at end of stream, throws NetError otherwise.
size_t netRecv(int fd, void* dst, size_t n, const std::atomic<bool>* cancel = nullptr);
void netSendAll(int fd, const void* data, size_t n);
