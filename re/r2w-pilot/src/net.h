// Thin cross-platform TCP layer: enough for the DevTools HTTP endpoint and the
// WebSocket upgrade. POSIX + WinSock, no third-party code.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// NOMINMAX: windows.h's min/max macros would rewrite std::min/std::max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

namespace r2w {

#ifdef _WIN32
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
#else
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
#endif

bool netInit(std::string& err);
void netShutdown();

SocketHandle tcpConnect(const std::string& host, int port, std::string& err);
bool sendAll(SocketHandle s, const void* data, size_t len, std::string& err);
// >0 bytes read, 0 = peer closed, -1 = error, -2 = timeout.
int recvSome(SocketHandle s, void* buf, size_t cap, std::string& err, int timeoutMs);
bool waitReadable(SocketHandle s, int timeoutMs);
void closeSocket(SocketHandle s);
void sleepMs(int ms);

std::string httpGet(int port, const std::string& path, std::string& err);

}  // namespace r2w
