// Minimal RFC 6455 client: text frames, masking, ping/pong, fragmentation.
#pragma once

#include <string>
#include <vector>

#include "net.h"

namespace r2w {

class WebSocket {
 public:
  WebSocket() = default;
  ~WebSocket();
  WebSocket(const WebSocket&) = delete;
  WebSocket& operator=(const WebSocket&) = delete;

  bool connect(const std::string& host, int port, const std::string& path, std::string& err);
  bool sendText(const std::string& payload, std::string& err);
  bool recvText(std::string& out, std::string& err, int timeoutMs);
  void close();

 private:
  bool sendFrame(unsigned char opcode, const std::string& payload, std::string& err);
  bool readFrame(unsigned char& opcode, bool& fin, std::string& payload, std::string& err, int timeoutMs);
  bool ensure(size_t bytes, std::string& err, int timeoutMs);

  SocketHandle sock_ = kInvalidSocket;
  std::string buf_;
};

}  // namespace r2w
