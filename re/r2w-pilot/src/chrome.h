// Launches a Chrome/Chromium instance with a private profile and a local
// DevTools endpoint, then tears it down. Windows + POSIX.
#pragma once

#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// NOMINMAX: windows.h's min/max macros would rewrite std::min/std::max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace r2w {

struct ChromeOptions {
  std::string exe;  // empty -> discover
  int port = 9333;
  bool headless = true;
  bool noSandbox = false;
  bool swiftshader = true;
  std::string url = "about:blank";
  std::string userDataDir;  // empty -> temp dir
  std::string stderrLog;    // empty -> discard Chrome's stderr
};

struct ChromeInstance {
  bool launched = false;
  std::string userDataDir;
  int port = 0;
#ifdef _WIN32
  HANDLE process = nullptr;
  DWORD pid = 0;
#else
  int pid = 0;
#endif
};

bool findChrome(std::string& exe, std::string& err);
bool launchChrome(const ChromeOptions& opts, ChromeInstance& out, std::string& err);
void stopChrome(ChromeInstance& inst);

}  // namespace r2w
