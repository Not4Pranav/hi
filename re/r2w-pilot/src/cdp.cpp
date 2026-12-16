#include "cdp.h"

#include <chrono>
#include <cstdio>

namespace r2w {

std::string jsonQuote(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  out.push_back('"');
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  out.push_back('"');
  return out;
}

bool listTargets(int port, std::vector<CdpTarget>& out, std::string& err) {
  const std::string body = httpGet(port, "/json/list", err);
  if (body.empty()) {
    if (err.empty()) err = "/json/list returned an empty response";
    return false;
  }
  Json list;
  try {
    list = parseJson(body);
  } catch (const std::exception& e) {
    err = std::string("/json/list is not valid JSON: ") + e.what();
    return false;
  }
  if (list.type != Json::ARR) {
    err = "/json/list is not an array";
    return false;
  }
  for (const auto& item : list.array) {
    CdpTarget t;
    if (const Json* v = item.get("id")) t.id = v->string;
    if (const Json* v = item.get("type")) t.type = v->string;
    if (const Json* v = item.get("title")) t.title = v->string;
    if (const Json* v = item.get("url")) t.url = v->string;
    if (const Json* v = item.get("webSocketDebuggerUrl")) t.wsUrl = v->string;
    if (!t.wsUrl.empty()) out.push_back(std::move(t));
  }
  return true;
}

namespace {

bool parseCdpJson(const std::string& text, Json& out, std::string& err) {
  try {
    out = parseJson(text);
    return true;
  } catch (const std::exception& e) {
    err = std::string("bad CDP message: ") + e.what();
    return false;
  }
}

bool parseWsUrl(const std::string& url, std::string& host, int& port, std::string& path) {
  const std::string prefix = "ws://";
  if (url.compare(0, prefix.size(), prefix) != 0) return false;
  const size_t slash = url.find('/', prefix.size());
  if (slash == std::string::npos) return false;
  const std::string authority = url.substr(prefix.size(), slash - prefix.size());
  path = url.substr(slash);
  const size_t colon = authority.rfind(':');
  if (colon == std::string::npos) {
    host = authority;
    port = 80;
  } else {
    host = authority.substr(0, colon);
    port = std::atoi(authority.c_str() + colon + 1);
  }
  return !host.empty() && port > 0;
}

}  // namespace

bool Cdp::attach(int port, std::string& err, std::string* attachedUrl) {
  std::vector<CdpTarget> targets;
  if (!listTargets(port, targets, err)) return false;
  const CdpTarget* page = nullptr;
  for (const auto& t : targets) {
    if (t.type != "page") continue;
    if (!page) page = &t;
    if (t.url.find("race2win") != std::string::npos) {
      page = &t;
      break;
    }
  }
  if (!page) {
    err = "no page target exposed by Chrome";
    return false;
  }
  std::string host, path;
  int wsPort = 0;
  if (!parseWsUrl(page->wsUrl, host, wsPort, path)) {
    err = "bad webSocketDebuggerUrl: " + page->wsUrl;
    return false;
  }
  if (!ws_.connect(host, wsPort, path, err)) return false;
  if (attachedUrl) *attachedUrl = page->url;
  return true;
}

bool Cdp::sendAndWait(const std::string& method, const std::string& params, Json& message, std::string& err,
                      int timeoutMs) {
  const int id = nextId_++;
  std::string msg = "{\"id\":" + std::to_string(id) + ",\"method\":" + jsonQuote(method);
  if (!params.empty()) msg += ",\"params\":" + params;
  msg += "}";
  if (!ws_.sendText(msg, err)) return false;

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  for (;;) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      err = "timeout waiting for " + method;
      return false;
    }
    const int remaining =
        static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    std::string text;
    if (!ws_.recvText(text, err, remaining)) return false;
    Json j;
    if (!parseCdpJson(text, j, err)) return false;
    const Json* mid = j.get("id");
    if (mid && mid->type == Json::NUM && static_cast<int>(mid->number) == id) {
      message = std::move(j);
      const Json* error = message.get("error");
      if (error) {
        const Json* emsg = error->get("message");
        err = method + " failed: " + (emsg ? emsg->string : "unknown error");
        return false;
      }
      return true;
    }
    events_.push_back(std::move(j));
  }
}

bool Cdp::call(const std::string& method, const std::string& params, Json& result, std::string& err,
               int timeoutMs) {
  Json msg;
  if (!sendAndWait(method, params, msg, err, timeoutMs)) return false;
  const Json* res = msg.get("result");
  result = res ? *res : Json{};
  if (!res) result.type = Json::OBJ;
  // A protocol-level success can still carry a thrown script exception; that is
  // a failure of the call, not an empty answer.
  if (const Json* ex = result.get("exceptionDetails")) {
    const Json* exObj = ex->get("exception");
    const Json* desc = exObj ? exObj->get("description") : nullptr;
    const Json* text = ex->get("text");
    err = method + " threw: " +
          (desc && desc->type == Json::STR ? desc->string
                                           : (text && text->type == Json::STR ? text->string : "unknown"));
    return false;
  }
  return true;
}

bool Cdp::evaluate(const std::string& expression, bool awaitPromise, Json& result, std::string& err,
                   int timeoutMs) {
  const std::string params = "{\"expression\":" + jsonQuote(expression) +
                             ",\"returnByValue\":true,\"awaitPromise\":" + (awaitPromise ? "true" : "false") +
                             ",\"userGesture\":true}";
  return call("Runtime.evaluate", params, result, err, timeoutMs);
}

bool Cdp::evaluateHandle(const std::string& expression, bool awaitPromise, Json& result, std::string& err,
                         int timeoutMs) {
  const std::string params = "{\"expression\":" + jsonQuote(expression) +
                             ",\"returnByValue\":false,\"awaitPromise\":" + (awaitPromise ? "true" : "false") +
                             ",\"userGesture\":true}";
  return call("Runtime.evaluate", params, result, err, timeoutMs);
}

bool Cdp::waitEvent(const std::string& method, Json& event, std::string& err, int timeoutMs) {
  for (size_t i = 0; i < events_.size(); i++) {
    const Json* m = events_[i].get("method");
    if (m && m->string == method) {
      event = events_[i];
      events_.erase(events_.begin() + static_cast<long>(i));
      return true;
    }
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  for (;;) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      err = "timeout waiting for event " + method;
      return false;
    }
    const int remaining =
        static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    std::string text;
    if (!ws_.recvText(text, err, remaining)) return false;
    Json j;
    if (!parseCdpJson(text, j, err)) return false;
    const Json* m = j.get("method");
    if (m && m->string == method) {
      event = std::move(j);
      return true;
    }
    events_.push_back(std::move(j));
  }
}

void Cdp::close() { ws_.close(); }

}  // namespace r2w
