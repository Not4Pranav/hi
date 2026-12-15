#include "json.h"

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <stdexcept>

namespace r2w {

const Json* Json::get(const std::string& key) const {
  if (type != OBJ) return nullptr;
  for (const auto& kv : object) {
    if (kv.first == key) return &kv.second;
  }
  return nullptr;
}

namespace {

constexpr int kMaxDepth = 256;

struct Parser {
  const std::string& s;
  size_t i = 0;

  explicit Parser(const std::string& text) : s(text) {}

  [[noreturn]] void fail(const char* what) const {
    throw std::runtime_error(std::string("json: ") + what + " at offset " + std::to_string(i));
  }

  void ws() {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) i++;
  }

  char peek() {
    ws();
    if (i >= s.size()) fail("unexpected end");
    return s[i];
  }

  void expect(char c) {
    if (peek() != c) fail("unexpected character");
    i++;
  }

  static void appendUtf8(std::string& out, unsigned cp) {
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }

  unsigned hex4() {
    unsigned v = 0;
    for (int k = 0; k < 4; k++) {
      if (i >= s.size()) fail("short \\u escape");
      const char c = s[i++];
      v <<= 4;
      if (c >= '0' && c <= '9') v |= static_cast<unsigned>(c - '0');
      else if (c >= 'a' && c <= 'f') v |= static_cast<unsigned>(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') v |= static_cast<unsigned>(c - 'A' + 10);
      else fail("bad hex digit");
    }
    return v;
  }

  std::string str() {
    expect('"');
    std::string out;
    while (true) {
      if (i >= s.size()) fail("unterminated string");
      const char c = s[i++];
      if (c == '"') break;
      if (c != '\\') {
        if (static_cast<unsigned char>(c) < 0x20) fail("control character in string");
        out.push_back(c);
        continue;
      }
      if (i >= s.size()) fail("unterminated escape");
      const char e = s[i++];
      switch (e) {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'u': {
          unsigned cp = hex4();
          if (cp >= 0xD800 && cp <= 0xDBFF) {
            if (i + 1 >= s.size() || s[i] != '\\' || s[i + 1] != 'u')
              fail("unpaired high surrogate");
            i += 2;
            const unsigned lo = hex4();
            if (lo < 0xDC00 || lo > 0xDFFF) fail("bad low surrogate");
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            fail("unpaired low surrogate");
          }
          appendUtf8(out, cp);
          break;
        }
        default: fail("bad escape");
      }
    }
    return out;
  }

  static bool digit(char c) { return c >= '0' && c <= '9'; }

  Json number() {
    const size_t start = i;
    if (i < s.size() && s[i] == '-') i++;
    if (i >= s.size()) fail("bad number");
    if (s[i] == '0') {
      i++;
      if (i < s.size() && digit(s[i])) fail("bad number");
    } else if (s[i] >= '1' && s[i] <= '9') {
      i++;
      while (i < s.size() && digit(s[i])) i++;
    } else {
      fail("bad value");
    }
    if (i < s.size() && s[i] == '.') {
      i++;
      if (i >= s.size() || !digit(s[i])) fail("bad number");
      while (i < s.size() && digit(s[i])) i++;
    }
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
      i++;
      if (i < s.size() && (s[i] == '+' || s[i] == '-')) i++;
      if (i >= s.size() || !digit(s[i])) fail("bad number");
      while (i < s.size() && digit(s[i])) i++;
    }
    const std::string token = s.substr(start, i - start);
    char* end = nullptr;
    errno = 0;
    const double v = std::strtod(token.c_str(), &end);
    if (end != token.c_str() + token.size() || !std::isfinite(v)) fail("number out of range");
    Json j;
    j.type = Json::NUM;
    j.number = v;
    return j;
  }

  Json value(int depth = 0) {
    if (depth > kMaxDepth) fail("nesting too deep");
    ws();
    if (i >= s.size()) fail("unexpected end");
    Json j;
    const char c = s[i];
    if (c == '{') {
      j.type = Json::OBJ;
      i++;
      if (peek() == '}') {
        i++;
        return j;
      }
      while (true) {
        const std::string key = str();
        expect(':');
        j.object.emplace_back(key, value(depth + 1));
        if (peek() == ',') {
          i++;
          continue;
        }
        expect('}');
        break;
      }
      return j;
    }
    if (c == '[') {
      j.type = Json::ARR;
      i++;
      if (peek() == ']') {
        i++;
        return j;
      }
      while (true) {
        j.array.push_back(value(depth + 1));
        if (peek() == ',') {
          i++;
          continue;
        }
        expect(']');
        break;
      }
      return j;
    }
    if (c == '"') {
      j.type = Json::STR;
      j.string = str();
      return j;
    }
    if (c == 't' && s.compare(i, 4, "true") == 0) {
      j.type = Json::BOOL;
      j.boolean = true;
      i += 4;
      return j;
    }
    if (c == 'f' && s.compare(i, 5, "false") == 0) {
      j.type = Json::BOOL;
      j.boolean = false;
      i += 5;
      return j;
    }
    if (c == 'n' && s.compare(i, 4, "null") == 0) {
      j.type = Json::NUL;
      i += 4;
      return j;
    }
    if (c == '-' || digit(c)) return number();
    fail("bad value");
  }
};

}  // namespace

Json parseJson(const std::string& text) {
  Parser p(text);
  Json j = p.value(0);
  p.ws();
  if (p.i != text.size()) p.fail("trailing data");
  return j;
}

}  // namespace r2w
