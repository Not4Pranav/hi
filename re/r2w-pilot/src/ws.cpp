#include "ws.h"

#include <cstdint>
#include <limits>
#include <random>

namespace r2w {
namespace {

// A peer cannot make the client allocate an unbounded frame from a forged
// length field. 64 MiB is far above any CDP message.
constexpr uint64_t kMaxFrameBytes = 64ull << 20;

std::string base64(const unsigned char* data, size_t n) {
  static const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((n + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 2 < n; i += 3) {
    const unsigned v = (data[i] << 16) | (data[i + 1] << 8) | data[i + 2];
    out.push_back(table[(v >> 18) & 63]);
    out.push_back(table[(v >> 12) & 63]);
    out.push_back(table[(v >> 6) & 63]);
    out.push_back(table[v & 63]);
  }
  if (i < n) {
    unsigned v = data[i] << 16;
    if (i + 1 < n) v |= data[i + 1] << 8;
    out.push_back(table[(v >> 18) & 63]);
    out.push_back(table[(v >> 12) & 63]);
    out.push_back(i + 1 < n ? table[(v >> 6) & 63] : '=');
    out.push_back('=');
  }
  return out;
}

void putBe16(std::string& s, uint16_t v) {
  s.push_back(static_cast<char>((v >> 8) & 0xFF));
  s.push_back(static_cast<char>(v & 0xFF));
}

void putBe64(std::string& s, uint64_t v) {
  for (int i = 7; i >= 0; i--) s.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

}  // namespace

WebSocket::~WebSocket() { close(); }

bool WebSocket::connect(const std::string& host, int port, const std::string& path, std::string& err) {
  sock_ = tcpConnect(host, port, err);
  if (sock_ == kInvalidSocket) return false;

  std::random_device rd;
  unsigned char keyRaw[16];
  for (int i = 0; i < 16; i += 4) {
    const unsigned v = rd();
    keyRaw[i] = static_cast<unsigned char>(v & 0xFF);
    keyRaw[i + 1] = static_cast<unsigned char>((v >> 8) & 0xFF);
    keyRaw[i + 2] = static_cast<unsigned char>((v >> 16) & 0xFF);
    keyRaw[i + 3] = static_cast<unsigned char>((v >> 24) & 0xFF);
  }
  const std::string key = base64(keyRaw, sizeof(keyRaw));
  const std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + host + ":" + std::to_string(port) +
                          "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key +
                          "\r\nSec-WebSocket-Version: 13\r\n\r\n";
  if (!sendAll(sock_, req.data(), req.size(), err)) {
    close();
    return false;
  }

  std::string head;
  char tmp[1024];
  while (head.find("\r\n\r\n") == std::string::npos) {
    const int n = recvSome(sock_, tmp, sizeof(tmp), err, 10000);
    if (n <= 0) {
      err = "websocket handshake failed";
      close();
      return false;
    }
    head.append(tmp, static_cast<size_t>(n));
  }
  const size_t split = head.find("\r\n\r\n");
  if (head.find(" 101 ") == std::string::npos) {
    err = "websocket upgrade rejected: " + head.substr(0, head.find("\r\n"));
    close();
    return false;
  }
  buf_ = head.substr(split + 4);
  return true;
}

void WebSocket::close() {
  if (sock_ != kInvalidSocket) {
    closeSocket(sock_);
    sock_ = kInvalidSocket;
  }
  buf_.clear();
}

bool WebSocket::sendFrame(unsigned char opcode, const std::string& payload, std::string& err) {
  std::string frame;
  frame.push_back(static_cast<char>(0x80 | (opcode & 0x0F)));
  const size_t n = payload.size();
  if (n < 126) {
    frame.push_back(static_cast<char>(0x80 | n));
  } else if (n < 65536) {
    frame.push_back(static_cast<char>(0x80 | 126));
    putBe16(frame, static_cast<uint16_t>(n));
  } else {
    frame.push_back(static_cast<char>(0x80 | 127));
    putBe64(frame, static_cast<uint64_t>(n));
  }
  std::random_device rd;
  unsigned char mask[4];
  for (int i = 0; i < 4; i++) mask[i] = static_cast<unsigned char>(rd() & 0xFF);
  frame.append(reinterpret_cast<char*>(mask), 4);
  const size_t header = frame.size();
  frame.resize(header + n);
  for (size_t i = 0; i < n; i++) frame[header + i] = static_cast<char>(payload[i] ^ mask[i % 4]);
  return sendAll(sock_, frame.data(), frame.size(), err);
}

bool WebSocket::ensure(size_t bytes, std::string& err, int timeoutMs) {
  char tmp[16384];
  while (buf_.size() < bytes) {
    const int n = recvSome(sock_, tmp, sizeof(tmp), err, timeoutMs);
    if (n == -2) {
      err = "websocket read timeout";
      return false;
    }
    if (n <= 0) {
      err = "websocket closed";
      return false;
    }
    buf_.append(tmp, static_cast<size_t>(n));
  }
  return true;
}

bool WebSocket::readFrame(unsigned char& opcode, bool& fin, std::string& payload, std::string& err,
                          int timeoutMs) {
  if (!ensure(2, err, timeoutMs)) return false;
  const unsigned char b0 = static_cast<unsigned char>(buf_[0]);
  const unsigned char b1 = static_cast<unsigned char>(buf_[1]);
  fin = (b0 & 0x80) != 0;
  opcode = b0 & 0x0F;
  const bool masked = (b1 & 0x80) != 0;
  uint64_t len = b1 & 0x7F;
  size_t header = 2;
  if (len == 126) {
    if (!ensure(header + 2, err, timeoutMs)) return false;
    len = (static_cast<uint64_t>(static_cast<unsigned char>(buf_[2])) << 8) |
          static_cast<unsigned char>(buf_[3]);
    header += 2;
  } else if (len == 127) {
    if (!ensure(header + 8, err, timeoutMs)) return false;
    len = 0;
    for (int i = 0; i < 8; i++) {
      len = (len << 8) | static_cast<unsigned char>(buf_[header + static_cast<size_t>(i)]);
    }
    header += 8;
  }
  unsigned char mask[4] = {0, 0, 0, 0};
  if (len > kMaxFrameBytes) {
    err = "websocket frame too large";
    return false;
  }
  if (masked) {
    if (!ensure(header + 4, err, timeoutMs)) return false;
    for (int i = 0; i < 4; i++) mask[i] = static_cast<unsigned char>(buf_[header + static_cast<size_t>(i)]);
    header += 4;
  }
  if (len > static_cast<uint64_t>(std::numeric_limits<size_t>::max() - header)) {
    err = "websocket frame too large";
    return false;
  }
  if (!ensure(header + static_cast<size_t>(len), err, timeoutMs)) return false;
  payload.assign(buf_, header, static_cast<size_t>(len));
  buf_.erase(0, header + static_cast<size_t>(len));
  if (masked) {
    for (size_t i = 0; i < payload.size(); i++) payload[i] = static_cast<char>(payload[i] ^ mask[i % 4]);
  }
  return true;
}

bool WebSocket::sendText(const std::string& payload, std::string& err) {
  return sendFrame(0x1, payload, err);
}

bool WebSocket::recvText(std::string& out, std::string& err, int timeoutMs) {
  std::string message;
  for (;;) {
    unsigned char op = 0;
    bool fin = false;
    std::string payload;
    if (!readFrame(op, fin, payload, err, timeoutMs)) return false;
    if (op == 0x8) {
      err = "websocket closed by peer";
      return false;
    }
    if (op == 0x9) {
      if (!sendFrame(0xA, payload, err)) return false;
      continue;
    }
    if (op == 0xA) continue;
    if (op != 0x0 && op != 0x1 && op != 0x2) continue;
    message += payload;
    if (fin) {
      out = message;
      return true;
    }
  }
}

}  // namespace r2w
