#include "net.h"

#include <algorithm>
#include <chrono>
#include <cstring>

#ifdef _WIN32
#pragma comment(lib, "ws2_32.lib")
#include <windows.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netdb.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace r2w {

bool netInit(std::string& err) {
#ifdef _WIN32
  WSADATA wsa{};
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    err = "WSAStartup failed";
    return false;
  }
#else
  (void)err;
#endif
  return true;
}

void netShutdown() {
#ifdef _WIN32
  WSACleanup();
#endif
}

SocketHandle tcpConnect(const std::string& host, int port, std::string& err) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  const std::string portText = std::to_string(port);
  if (getaddrinfo(host.c_str(), portText.c_str(), &hints, &res) != 0) {
    err = "cannot resolve " + host;
    return kInvalidSocket;
  }
  SocketHandle out = kInvalidSocket;
  for (addrinfo* p = res; p; p = p->ai_next) {
    SocketHandle s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (s == kInvalidSocket) continue;
#ifdef _WIN32
    const int rc = connect(s, p->ai_addr, static_cast<int>(p->ai_addrlen));
#else
    const int rc = connect(s, p->ai_addr, p->ai_addrlen);
#endif
    if (rc == 0) {
      out = s;
      break;
    }
    closeSocket(s);
  }
  freeaddrinfo(res);
  if (out == kInvalidSocket) err = "cannot connect to " + host + ":" + portText;
  return out;
}

bool sendAll(SocketHandle s, const void* data, size_t len, std::string& err) {
  const char* p = static_cast<const char*>(data);
  size_t sent = 0;
  while (sent < len) {
#ifdef _WIN32
    const int n = send(s, p + sent, static_cast<int>(len - sent), 0);
#else
    const ssize_t n = send(s, p + sent, len - sent, 0);
#endif
    if (n <= 0) {
      err = "socket send failed";
      return false;
    }
    sent += static_cast<size_t>(n);
  }
  return true;
}

bool waitReadable(SocketHandle s, int timeoutMs) {
  fd_set set;
  FD_ZERO(&set);
  FD_SET(s, &set);
  timeval tv{};
  tv.tv_sec = timeoutMs / 1000;
  tv.tv_usec = (timeoutMs % 1000) * 1000;
#ifdef _WIN32
  return select(0, &set, nullptr, nullptr, &tv) > 0;
#else
  return select(s + 1, &set, nullptr, nullptr, &tv) > 0;
#endif
}

int recvSome(SocketHandle s, void* buf, size_t cap, std::string& err, int timeoutMs) {
  if (!waitReadable(s, timeoutMs)) return -2;
#ifdef _WIN32
  const int n = recv(s, static_cast<char*>(buf), static_cast<int>(cap), 0);
#else
  const ssize_t n = recv(s, buf, cap, 0);
#endif
  if (n < 0) {
#ifndef _WIN32
    if (errno == EINTR) return -2;
#endif
    err = "socket recv failed";
    return -1;
  }
  return static_cast<int>(n);
}

void closeSocket(SocketHandle s) {
  if (s == kInvalidSocket) return;
#ifdef _WIN32
  closesocket(s);
#else
  close(s);
#endif
}

void sleepMs(int ms) {
#ifdef _WIN32
  Sleep(static_cast<DWORD>(ms));
#else
  usleep(static_cast<useconds_t>(ms) * 1000);
#endif
}

std::string httpGet(int port, const std::string& path, std::string& err) {
  SocketHandle s = tcpConnect("127.0.0.1", port, err);
  if (s == kInvalidSocket) return {};
  const std::string req = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
                          "\r\nConnection: close\r\n\r\n";
  if (!sendAll(s, req.data(), req.size(), err)) {
    closeSocket(s);
    return {};
  }
  // The DevTools endpoint is local and answers immediately, but a peer that
  // keeps the connection open must not stall the caller: bound the whole read.
  std::string raw;
  char buf[8192];
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
  for (;;) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      if (raw.empty()) err = "HTTP read timed out";
      break;
    }
    const int remaining = std::max<int>(
        1, static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()));
    const int n = recvSome(s, buf, sizeof(buf), err, remaining);
    if (n == -2) continue;  // bounded by the deadline above
    if (n <= 0) break;
    raw.append(buf, static_cast<size_t>(n));
    if (raw.size() > (8u << 20)) break;
  }
  closeSocket(s);
  const size_t split = raw.find("\r\n\r\n");
  if (split == std::string::npos) {
    err = "malformed HTTP response";
    return {};
  }
  const std::string head = raw.substr(0, split);
  if (head.find(" 200 ") == std::string::npos) {
    err = "HTTP " + head.substr(0, head.find("\r\n"));
    return {};
  }
  return raw.substr(split + 4);
}

}  // namespace r2w
