// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "core.hpp"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

namespace botty {
// Keeps the console rTorrent service alive without going through the HTTP or
// rTorrent RPC locks. A dead listener is relaunched through the local ELF loader.
class RtorrentWatchdog {
  static constexpr int kRtPort = 51414;
  static constexpr int kLoaderPort = 9021;
  static constexpr const char* kPayload = "file:/data/pldmgr/payloads/local/rtorrent/rtorrent.elf";
  std::atomic<bool> stop_{false};
  std::thread thread_;
  static int connectLocal(int port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    timeval timeout{2, 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0) {
      ::close(fd);
      return -1;
    }
    return fd;
  }
  static bool listenerUp() {
    const int fd = connectLocal(kRtPort);
    if (fd < 0) return false;
    ::close(fd);
    return true;
  }
  static bool launch() {
    const int fd = connectLocal(kLoaderPort);
    if (fd < 0) return false;
    const auto length = std::string(kPayload).size();
    const char* data = kPayload;
    size_t sent = 0;
    while (sent < length) {
      const auto written = ::send(fd, data + sent, length - sent, 0);
      if (written < 0 && errno == EINTR) continue;
      if (written <= 0) { ::close(fd); return false; }
      sent += size_t(written);
    }
    ::close(fd);
    return true;
  }
  void run() {
    auto lastLaunch = std::chrono::steady_clock::now();
    while (!stop_) {
      for (int i = 0; i < 10 && !stop_; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(500));
      if (stop_) break;
      if (listenerUp()) continue;
      const auto now = std::chrono::steady_clock::now();
      if (now - lastLaunch < std::chrono::seconds(15)) continue;
      if (launch()) {
        lastLaunch = now;
        std::cerr << "rTorrent watchdog relaunched the payload\n";
      }
    }
  }
public:
  RtorrentWatchdog() : thread_([this] { run(); }) {}
  ~RtorrentWatchdog() { stop_ = true; if (thread_.joinable()) thread_.join(); }
  RtorrentWatchdog(const RtorrentWatchdog&) = delete;
  RtorrentWatchdog& operator=(const RtorrentWatchdog&) = delete;
};
}
