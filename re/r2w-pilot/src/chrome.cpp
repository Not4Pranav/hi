#include "chrome.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <vector>

#include "net.h"

#ifndef _WIN32
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace r2w {
namespace {

#ifdef _WIN32
std::string quoteWinArg(const std::string& a) {
  if (a.find_first_of(" \t\"") == std::string::npos) return a;
  std::string out = "\"";
  for (char c : a) {
    if (c == '"') out += "\\\"";
    else out += c;
  }
  out += '"';
  return out;
}
#endif

std::string randomSuffix() {
  std::random_device rd;
  std::ostringstream os;
  os << std::hex << rd() << rd();
  return os.str();
}

bool fileExists(const std::string& p) {
  std::error_code ec;
  return std::filesystem::exists(p, ec);
}

}  // namespace

bool findChrome(std::string& exe, std::string& err) {
  if (const char* env = std::getenv("R2W_CHROME")) {
    if (fileExists(env)) {
      exe = env;
      return true;
    }
  }
#ifdef _WIN32
  const char* roots[] = {"PROGRAMFILES", "PROGRAMFILES(X86)", "LOCALAPPDATA"};
  for (const char* root : roots) {
    const char* base = std::getenv(root);
    if (!base) continue;
    const std::string p = std::string(base) + "\\Google\\Chrome\\Application\\chrome.exe";
    if (fileExists(p)) {
      exe = p;
      return true;
    }
  }
  const char* edge = std::getenv("PROGRAMFILES(X86)");
  if (edge) {
    const std::string p = std::string(edge) + "\\Microsoft\\Edge\\Application\\msedge.exe";
    if (fileExists(p)) {
      exe = p;
      return true;
    }
  }
#else
  const char* candidates[] = {"google-chrome", "google-chrome-stable", "chromium", "chromium-browser"};
  for (const char* name : candidates) {
    std::string cmd = "command -v ";
    cmd += name;
    if (FILE* f = popen(cmd.c_str(), "r")) {
      char buf[512];
      if (fgets(buf, sizeof(buf), f)) {
        std::string p(buf);
        while (!p.empty() && (p.back() == '\n' || p.back() == '\r')) p.pop_back();
        if (!p.empty() && fileExists(p)) {
          pclose(f);
          exe = p;
          return true;
        }
      }
      pclose(f);
    }
  }
#endif
  // Chrome for Testing installed next to the binary (used by the test rig).
  std::error_code ec;
  const std::filesystem::path here = std::filesystem::current_path(ec);
  if (!ec) {
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             here / ".browsers", std::filesystem::directory_options::skip_permission_denied, ec)) {
      if (ec) break;
      const std::string name = entry.path().filename().string();
      if (entry.is_regular_file() && (name == "chrome" || name == "chrome.exe")) {
        exe = entry.path().string();
        return true;
      }
    }
  }
  err =
      "Chrome not found: pass --chrome <path> or set R2W_CHROME (Chrome, Chromium or Edge works)";
  return false;
}

bool launchChrome(const ChromeOptions& opts, ChromeInstance& out, std::string& err) {
  std::string exe = opts.exe;
  if (exe.empty() && !findChrome(exe, err)) return false;
  if (!fileExists(exe)) {
    err = "Chrome executable does not exist: " + exe;
    return false;
  }

  std::string profile = opts.userDataDir;
  if (profile.empty()) {
    std::error_code ec;
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path(ec) / ("r2w-chrome-" + randomSuffix());
    if (ec) {
      err = "cannot create temp profile dir";
      return false;
    }
    profile = dir.string();
    std::filesystem::create_directories(dir, ec);
    if (ec) {
      err = "cannot create temp profile dir: " + profile;
      return false;
    }
  }

  std::vector<std::string> args;
  args.push_back(exe);
  args.push_back("--remote-debugging-port=" + std::to_string(opts.port));
  args.push_back("--remote-allow-origins=*");
  args.push_back("--user-data-dir=" + profile);
  args.push_back("--no-first-run");
  args.push_back("--no-default-browser-check");
  args.push_back("--disable-background-networking");
  args.push_back("--disable-component-update");
  args.push_back("--disable-sync");
  args.push_back("--disable-features=Translate,MediaRouter");
  args.push_back("--metrics-recording-only");
  args.push_back("--mute-audio");
  args.push_back("--window-size=1280,800");
  if (opts.headless) args.push_back("--headless=new");
  if (opts.swiftshader) {
    args.push_back("--enable-unsafe-swiftshader");
    args.push_back("--use-angle=swiftshader");
  }
  if (opts.noSandbox) args.push_back("--no-sandbox");
  args.push_back(opts.url);

#ifdef _WIN32
  std::string cmdline;
  for (const auto& a : args) cmdline += quoteWinArg(a) + " ";
  STARTUPINFOA si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  std::vector<char> mutableCmd(cmdline.begin(), cmdline.end());
  mutableCmd.push_back('\0');
  if (!CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si,
                      &pi)) {
    err = "CreateProcess failed for " + exe;
    return false;
  }
  out.process = pi.hProcess;
  out.pid = pi.dwProcessId;
  CloseHandle(pi.hThread);
#else
  const pid_t pid = fork();
  if (pid < 0) {
    err = "fork failed";
    return false;
  }
  if (pid == 0) {
    setsid();
    const int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      dup2(devnull, STDIN_FILENO);
      dup2(devnull, STDOUT_FILENO);
      dup2(devnull, STDERR_FILENO);
      close(devnull);
    }
    if (!opts.stderrLog.empty()) {
      const int log = open(opts.stderrLog.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
      if (log >= 0) {
        dup2(log, STDOUT_FILENO);
        dup2(log, STDERR_FILENO);
        if (log > 2) close(log);
      }
    }
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    execv(exe.c_str(), argv.data());
    _exit(127);
  }
  out.pid = pid;
#endif

  out.launched = true;
  out.userDataDir = profile;
  out.port = opts.port;

  // Wait for the DevTools endpoint to answer.
  for (int i = 0; i < 160; i++) {
    std::string probeErr;
    const std::string body = httpGet(opts.port, "/json/version", probeErr);
    if (!body.empty()) return true;
    sleepMs(250);
  }
  stopChrome(out);
  err = "Chrome started but the DevTools endpoint never answered on port " + std::to_string(opts.port);
  return false;
}

void stopChrome(ChromeInstance& inst) {
  if (!inst.launched) return;
#ifdef _WIN32
  if (inst.process) {
    TerminateProcess(inst.process, 0);
    WaitForSingleObject(inst.process, 5000);
    CloseHandle(inst.process);
    inst.process = nullptr;
  }
#else
  if (inst.pid > 0) {
    kill(inst.pid, SIGTERM);
    for (int i = 0; i < 30; i++) {
      int status = 0;
      const pid_t r = waitpid(inst.pid, &status, WNOHANG);
      if (r == inst.pid || r < 0) {
        inst.pid = 0;
        break;
      }
      sleepMs(100);
    }
    if (inst.pid > 0) {
      kill(inst.pid, SIGKILL);
      int status = 0;
      waitpid(inst.pid, &status, 0);
      inst.pid = 0;
    }
  }
#endif
  inst.launched = false;
  if (!inst.userDataDir.empty()) {
    std::error_code ec;
    std::filesystem::remove_all(inst.userDataDir, ec);
  }
}

}  // namespace r2w
