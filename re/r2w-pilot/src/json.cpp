#include "json.h"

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
          if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < s.size() && s[i] == '\\' && s[i + 1] == 'u') {
            i += 2;
            const unsigned lo = hex4();
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          }
          appendUtf8(out, cp);
          break;
        }
        default: fail("bad escape");
      }
    }
    return out;
  }

  Json value() {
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
        j.object.emplace_back(key, value());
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
        j.array.push_back(value());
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
    char* end = nullptr;
    const double v = std::strtod(s.c_str() + i, &end);
    if (end == s.c_str() + i) fail("bad value");
    i = static_cast<size_t>(end - s.c_str());
    j.type = Json::NUM;
    j.number = v;
    return j;
  }
};

}  // namespace

Json parseJson(const std::string& text) {
  Parser p(text);
  Json j = p.value();
  p.ws();
  if (p.i != text.size()) p.fail("trailing data");
  return j;
}

}  // namespace r2w
