// `--json`: exactly one machine-readable document on stdout, diagnostics on
// stderr. Commands already print their report as they work, so rather than
// threading a format flag through every printf, the sink points fd 1 at the
// null device while the command runs and restores it only to emit the result.
#pragma once

#include <cstdio>
#include <string>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace r2w {

inline int jsonDup(int fd) {
#ifdef _WIN32
  return _dup(fd);
#else
  return dup(fd);
#endif
}
inline int jsonDupTo(int fd, int target) {
#ifdef _WIN32
  return _dup2(fd, target);
#else
  return dup2(fd, target);
#endif
}
inline int jsonClose(int fd) {
#ifdef _WIN32
  return _close(fd);
#else
  return close(fd);
#endif
}
inline int jsonFileno(FILE* f) {
#ifdef _WIN32
  return _fileno(f);
#else
  return fileno(f);
#endif
}

inline std::string jsonEscape(const std::string& s) {
  std::string o;
  o.reserve(s.size());
  for (const char c : s) {
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char b[8];
          std::snprintf(b, sizeof(b), "\\u%04x", static_cast<unsigned>(c));
          o += b;
        } else {
          o += c;
        }
    }
  }
  return o;
}

class JsonSink {
 public:
  explicit JsonSink(bool on) : on_(on) {
    if (!on_) return;
    std::fflush(stdout);
    saved_ = jsonDup(1);
#ifdef _WIN32
    FILE* n = std::fopen("nul", "w");
#else
    FILE* n = std::fopen("/dev/null", "w");
#endif
    if (saved_ < 0 || !n) return;  // degrade to mixed output rather than lose the report
    jsonDupTo(jsonFileno(n), 1);
    std::fclose(n);
    redirected_ = true;
  }
  ~JsonSink() {
    if (!on_ || done_) {
      restore();
      return;
    }
    restore();
    const std::string doc = error_.empty()
                                ? std::string("{\"ok\":false,\"error\":\"no result emitted\"}")
                                : "{\"ok\":false,\"error\":\"" + jsonEscape(error_) + "\"}";
    std::printf("%s\n", doc.c_str());
    std::fflush(stdout);
  }
  JsonSink(const JsonSink&) = delete;
  JsonSink& operator=(const JsonSink&) = delete;

  bool on() const { return on_; }

  // Remember why the command is about to fail; the destructor emits it when the
  // command returns without a document of its own.
  void fail(const std::string& why) { error_ = why; }

  void emit(const std::string& doc) {
    if (!on_ || done_) return;
    done_ = true;
    restore();
    std::printf("%s\n", doc.c_str());
    std::fflush(stdout);
  }

 private:
  void restore() {
    if (!redirected_) return;
    std::fflush(stdout);
    jsonDupTo(saved_, 1);
    jsonClose(saved_);
    saved_ = -1;
    redirected_ = false;
  }
  bool on_ = false, done_ = false, redirected_ = false;
  int saved_ = -1;
  std::string error_;
};

}  // namespace r2w
