// Chrome DevTools Protocol client: discovers the page target over the local
// /json/list endpoint, upgrades to WebSocket, and exchanges JSON commands.
#pragma once

#include <string>
#include <vector>

#include "json.h"
#include "ws.h"

namespace r2w {

struct CdpTarget {
  std::string id, type, title, url, wsUrl;
};

bool listTargets(int port, std::vector<CdpTarget>& out, std::string& err);

std::string jsonQuote(const std::string& s);

class Cdp {
 public:
  bool attach(int port, std::string& err, std::string* attachedUrl = nullptr);
  bool call(const std::string& method, const std::string& params, Json& result, std::string& err,
            int timeoutMs = 30000);
  bool evaluate(const std::string& expression, bool awaitPromise, Json& result, std::string& err,
                int timeoutMs = 30000);
  // Same, but returns a remote object handle instead of the value, so the
  // result can be used as the receiver of Runtime.callFunctionOn and as a
  // prototype for Runtime.queryObjects.
  bool evaluateHandle(const std::string& expression, bool awaitPromise, Json& result, std::string& err,
                      int timeoutMs = 30000);
  bool waitEvent(const std::string& method, Json& event, std::string& err, int timeoutMs);
  void close();

 private:
  bool sendAndWait(const std::string& method, const std::string& params, Json& message, std::string& err,
                   int timeoutMs);

  WebSocket ws_;
  int nextId_ = 1;
  std::vector<Json> events_;
};

}  // namespace r2w
