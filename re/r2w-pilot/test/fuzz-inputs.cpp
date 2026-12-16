// Malformed and fuzz input tests for the JSON reader, the fixture reader, the
// line and lap solver, and the WebSocket/CDP layer. Built and run under
// AddressSanitizer and UndefinedBehaviorSanitizer by test/tools/fuzz-inputs.sh.
//
// The tests feed fixed malformed inputs and deterministic random inputs. A
// valid input may be accepted or rejected, but a bad input must never crash,
// leak or trigger undefined behaviour. The WebSocket and CDP tests run against
// a loopback server so no Chrome and no network are needed.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "cdp.h"
#include "fixture.h"
#include "json.h"
#include "lap.h"
#include "line.h"
#include "net.h"
#include "ws.h"

#ifndef _WIN32
#include <arpa/inet.h>
#include <cerrno>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what, const std::string& detail = std::string()) {
  std::cout << (ok ? "  ok   " : "  FAIL ") << what;
  if (!detail.empty()) std::cout << "  (" << detail << ")";
  std::cout << "\n";
  if (!ok) g_failures++;
}

struct Rng {
  uint64_t s = 0x9e3779b97f4a7c15ULL;
  uint64_t next() {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
  }
  size_t below(size_t n) { return n == 0 ? 0 : static_cast<size_t>(next() % n); }
};

std::filesystem::path g_tmp;

std::string writeTemp(const std::string& name, const std::string& bytes) {
  const std::filesystem::path p = g_tmp / name;
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  if (!bytes.empty()) f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  f.close();
  return p.string();
}

std::string readFile(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

void putU32le(std::string& s, uint32_t v) {
  for (int i = 0; i < 4; i++) s.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}

void putBe16(std::string& s, uint16_t v) {
  s.push_back(static_cast<char>((v >> 8) & 0xff));
  s.push_back(static_cast<char>(v & 0xff));
}

void putBe64(std::string& s, uint64_t v) {
  for (int i = 7; i >= 0; i--) s.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}

bool allFinite(const std::vector<double>& v) {
  for (double x : v) {
    if (!std::isfinite(x)) return false;
  }
  return true;
}

bool profileFinite(const r2w::Profile& p, size_t n) {
  if (p.v.size() != n || p.steer.size() != n || p.throttle.size() != n || p.brake.size() != n ||
      p.boost.size() != n)
    return false;
  if (!allFinite(p.v) || !allFinite(p.steer) || !allFinite(p.throttle) || !allFinite(p.brake)) return false;
  if (!std::isfinite(p.time)) return false;
  const r2w::ProfileStats& s = p.stats;
  return std::isfinite(s.avgSpeed) && std::isfinite(s.topSpeed) && std::isfinite(s.peakLatG) &&
         std::isfinite(s.fullThrottlePct) && std::isfinite(s.brakingPct) &&
         std::isfinite(s.fullSteerPct) && std::isfinite(s.atTopPct) && std::isfinite(s.minSpeed) &&
         std::isfinite(s.boostSeconds) && std::isfinite(s.maxVKappaOverG);
}

// ---------------------------------------------------------------- JSON
void jsonTests() {
  auto rejects = [&](const std::string& text, const std::string& label) {
    bool threw = false;
    std::string msg;
    try {
      r2w::parseJson(text);
    } catch (const std::exception& e) {
      threw = true;
      msg = e.what();
    }
    check(threw, "json: rejects " + label, msg);
  };
  auto accepts = [&](const std::string& text, const std::string& label) {
    bool ok = true;
    std::string msg;
    try {
      r2w::parseJson(text);
    } catch (const std::exception& e) {
      ok = false;
      msg = e.what();
    }
    check(ok, "json: accepts " + label, msg);
  };

  accepts("{}", "an empty object");
  accepts("[]", "an empty array");
  accepts("{\"a\":[1,-2.5e3,true,false,null,\"x\\u00e9\\ud83d\\ude00\"]}",
          "a mixed value with escapes and a surrogate pair");
  {
    const r2w::Json j = r2w::parseJson("{\"a\":42}");
    const r2w::Json* a = j.get("a");
    check(a && a->type == r2w::Json::NUM && a->number == 42, "json: object lookup returns its value");
  }
  const std::string deepOk = std::string(64, '[') + "0" + std::string(64, ']');
  accepts(deepOk, "modest nesting");

  const std::vector<std::pair<std::string, std::string>> bad = {
      {"empty input", ""},
      {"whitespace only", " \n\t\r"},
      {"an unclosed object", "{"},
      {"an unclosed array", "["},
      {"an object without a value", "{\"a\":}"},
      {"an object with a trailing comma", "{\"a\":1,}"},
      {"an array with a trailing comma", "[1,]"},
      {"a bare closing brace", "}"},
      {"an unterminated string", "\"abc"},
      {"a bad escape", "\"\\x\""},
      {"a short unicode escape", "\"\\u12\""},
      {"a bad hex digit", "\"\\u12G4\""},
      {"an unpaired high surrogate", "\"\\uD800\""},
      {"an unpaired low surrogate", "\"\\uDC00\""},
      {"a high surrogate with a non-low escape", "\"\\uD800\\u0041\""},
      {"a raw control character in a string", std::string("\"a\nb\"")},
      {"a truncated true", "tru"},
      {"a truncated false", "fals"},
      {"a truncated null", "nul"},
      {"a number with a leading zero", "01"},
      {"a number with a leading plus", "+1"},
      {"a number without an integer part", ".5"},
      {"a number without a fraction", "1."},
      {"a number without an exponent", "1e"},
      {"a non-finite number", "NaN"},
      {"a non-finite infinity", "Infinity"},
      {"a hex number", "0x10"},
      {"a number that overflows double", "1e999"},
      {"trailing data", "{\"a\":1} extra"},
  };
  for (const auto& kv : bad) rejects(kv.second, kv.first);
  rejects(std::string(600, '[') + std::string(600, ']'), "nesting past the depth limit");

  // Every proper prefix of a valid document is malformed and must be rejected.
  const std::vector<std::string> seeds = {
      "{}",
      "[]",
      "{\"a\":[1,2,3,null,true,false,\"hi\"]}",
      "\"\\ud83d\\ude00\"",
  };
  bool prefixesRejected = true;
  std::string prefixDetail;
  for (const auto& seed : seeds) {
    for (size_t cut = 0; cut < seed.size(); cut++) {
      try {
        r2w::parseJson(seed.substr(0, cut));
        prefixesRejected = false;
        prefixDetail = "accepted cut " + std::to_string(cut) + " of " + seed;
      } catch (const std::exception&) {
      }
    }
  }
  check(prefixesRejected, "json: rejects every truncated prefix of a valid document", prefixDetail);

  // Arbitrary bytes: either a value comes back or an exception is thrown; no
  // crash and no unexpected exception type.
  Rng rng;
  bool randomOk = true;
  std::string randomDetail;
  for (int i = 0; i < 4000; i++) {
    const size_t len = rng.below(80);
    std::string s;
    s.reserve(len);
    for (size_t k = 0; k < len; k++) s.push_back(static_cast<char>(rng.next() & 0xff));
    try {
      r2w::parseJson(s);
    } catch (const std::exception&) {
    } catch (...) {
      randomOk = false;
      randomDetail = "non-standard exception";
      break;
    }
  }
  check(randomOk, "json: fuzz 4000 arbitrary byte strings without a crash", randomDetail);

  // Byte-level mutations of valid documents exercise the token reader around
  // the grammar boundaries more often than uniform random bytes.
  bool mutateOk = true;
  std::string mutateDetail;
  const std::string alphabet = "{}[],:\"\\0123456789abcdefnultr-+eE. \n\t\r";
  for (int i = 0; i < 1000 && mutateOk; i++) {
    std::string s = seeds[rng.below(seeds.size())];
    const int ops = 1 + static_cast<int>(rng.below(4));
    for (int k = 0; k < ops; k++) {
      const size_t pos = rng.below(s.size() + 1);
      const size_t op = rng.below(3);
      if (op == 0 && !s.empty()) s.erase(pos == s.size() ? pos - 1 : pos, 1);
      else if (op == 1) s.insert(s.begin() + static_cast<long>(pos), alphabet[rng.below(alphabet.size())]);
      else if (!s.empty()) {
        const size_t at = rng.below(s.size());
        s[at] = alphabet[rng.below(alphabet.size())];
      }
    }
    try {
      r2w::parseJson(s);
    } catch (const std::exception&) {
    } catch (...) {
      mutateOk = false;
      mutateDetail = "non-standard exception";
    }
  }
  check(mutateOk, "json: fuzz 1000 mutated valid documents without a crash", mutateDetail);
}

// ---------------------------------------------------------------- fixture
void fixtureTests(const std::string& fixturePath) {
  const std::string valid = readFile(fixturePath);
  check(!valid.empty(), "fixture: the committed fixture is readable", fixturePath);
  if (valid.empty()) return;
  {
    bool ok = true;
    std::string msg;
    size_t count = 0;
    try {
      count = r2w::loadFixture(fixturePath).size();
    } catch (const std::exception& e) {
      ok = false;
      msg = e.what();
    }
    check(ok && count > 0, "fixture: the committed fixture loads",
          ok ? std::to_string(count) + " tracks" : msg);
  }

  auto loadBytes = [&](const std::string& bytes, const std::string& label, bool mustReject) {
    const std::string path = writeTemp("fixture.bin", bytes);
    bool threw = false;
    size_t count = 0;
    std::string msg;
    try {
      count = r2w::loadFixture(path).size();
    } catch (const std::exception& e) {
      threw = true;
      msg = e.what();
    }
    if (mustReject) {
      check(threw, "fixture: rejects " + label, threw ? msg : "loaded " + std::to_string(count) + " tracks");
    } else {
      check(true, "fixture: fuzz input did not crash (" + label + ")");
    }
  };

  const std::string magic("R2WTRK1\0", 8);
  auto header = [&](int32_t count) {
    std::string s = magic;
    putU32le(s, static_cast<uint32_t>(count));
    return s;
  };
  loadBytes("", "an empty file", true);
  loadBytes("R2W", "a short magic", true);
  loadBytes("R2WTRK1", "a truncated magic", true);
  loadBytes(magic, "a header without a count", true);
  loadBytes(std::string("BADMAGIC", 8) + std::string(4, '\0'), "a bad magic", true);
  loadBytes(header(-1), "a negative track count", true);
  loadBytes(header(0x7fffffff), "a huge track count", true);
  loadBytes(header(1) + std::string(179, '\0'), "a truncated record header", true);
  loadBytes(header(1) + std::string(180, '\0'), "a zero node count", true);
  {
    std::string rec(180, '\0');
    std::memcpy(&rec[0], "ring", 4);
    const uint32_t one = 1;
    rec[64] = static_cast<char>(one & 0xff);
    rec[65] = static_cast<char>((one >> 8) & 0xff);
    loadBytes(header(1) + rec, "a record with missing arrays", true);
  }
  // A count that could only be satisfied by a file much larger than the one
  // supplied must fail before any large allocation.
  loadBytes(header(1000000) + std::string(1024, '\0'), "a count larger than the file", true);

  const std::vector<size_t> cuts = {0, 1, 7, 8, 11, 12, 13, 100, 191, 192, 223, 224, 255, 256,
                                    valid.size() / 2, valid.size() - 1};
  bool cutsRejected = true;
  std::string cutDetail;
  for (const size_t cut : cuts) {
    const std::string path = writeTemp("fixture.bin", valid.substr(0, cut));
    try {
      r2w::loadFixture(path);
      cutsRejected = false;
      cutDetail = "accepted cut " + std::to_string(cut);
    } catch (const std::exception&) {
    }
  }
  check(cutsRejected, "fixture: rejects every truncated prefix of the committed fixture", cutDetail);

  Rng rng;
  bool randomOk = true;
  for (int i = 0; i < 300 && randomOk; i++) {
    std::string bytes;
    if (i % 3 == 0) {
      bytes = magic;
      putU32le(bytes, static_cast<uint32_t>(rng.below(20)));
    }
    const size_t len = rng.below(200);
    for (size_t k = 0; k < len; k++) bytes.push_back(static_cast<char>(rng.next() & 0xff));
    const std::string path = writeTemp("fixture.bin", bytes);
    try {
      r2w::loadFixture(path);
    } catch (const std::exception&) {
    } catch (...) {
      randomOk = false;
    }
  }
  check(randomOk, "fixture: fuzz 300 random byte blobs without a crash");

  bool mutateOk = true;
  const std::string prefix = valid.substr(0, std::min<size_t>(valid.size(), 4000));
  for (int i = 0; i < 200 && mutateOk; i++) {
    std::string bytes = prefix;
    const int flips = 1 + static_cast<int>(rng.below(8));
    for (int k = 0; k < flips && !bytes.empty(); k++) {
      bytes[rng.below(bytes.size())] = static_cast<char>(rng.next() & 0xff);
    }
    const std::string path = writeTemp("fixture.bin", bytes);
    try {
      r2w::loadFixture(path);
    } catch (const std::exception&) {
    } catch (...) {
      mutateOk = false;
    }
  }
  check(mutateOk, "fixture: fuzz 200 byte-mutated fixture prefixes without a crash");
}

// --------------------------------------------------------------- solver
std::string finiteSolveCheck(const r2w::Track& t, const r2w::Car& car, const r2w::Surface& surf,
                             bool standing, bool useBoost) {
  try {
    const r2w::Line centre = r2w::centreLine(t);
    r2w::Line line = centre;
    line.kappa = r2w::curvature(line.x, line.y);
    line.hasKappa = true;
    r2w::SolveOpts opts;
    opts.standing = standing;
    opts.useBoost = useBoost;
    const r2w::Profile p = r2w::solveLap(line, car, surf, opts);
    if (!profileFinite(p, static_cast<size_t>(t.n))) return "profile has a non-finite value or wrong size";
    const r2w::LineAudit centreAudit = r2w::lineAudit(centre);
    if (!centreAudit.inside) return "centreline is outside the corridor";
    const r2w::LineAudit lineAudit = r2w::lineAudit(line);
    if (!lineAudit.inside) return "solved line is outside the corridor";
  } catch (const std::exception& e) {
    return std::string("exception: ") + e.what();
  } catch (...) {
    return "non-standard exception";
  }
  return std::string();
}

std::string finiteOptimizeCheck(const r2w::Track& t, const r2w::Car& car, const r2w::Surface& surf) {
  try {
    const double spacing = std::isfinite(t.length) && t.length > 0 ? std::max(12.0, t.length) : 12.0;
    const r2w::Line l = r2w::optimizeLine(
        t,
        [&](const r2w::Line& cand) {
          r2w::Line m = cand;
          m.kappa = r2w::curvature(m.x, m.y);
          m.hasKappa = true;
          return r2w::solveLap(m, car, surf).time;
        },
        0.55, {{spacing, 1}});
    if (l.n != t.n) return "optimized line node count differs from the track";
    if (!allFinite(l.x) || !allFinite(l.y) || !allFinite(l.seg)) return "line has a non-finite value";
    if (!std::isfinite(l.length) || !std::isfinite(l.ds)) return "line length is not finite";
  } catch (const std::exception& e) {
    return std::string("exception: ") + e.what();
  } catch (...) {
    return "non-standard exception";
  }
  return std::string();
}

bool callHandled(const std::function<void()>& fn) {
  try {
    fn();
    return true;
  } catch (const std::exception&) {
    return true;
  } catch (...) {
    return false;
  }
}

void solverTests() {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  const std::vector<double> none;

  auto ring = [](int n, double r, double width, double kappa) {
    r2w::Track t;
    t.id = "fuzz";
    t.n = n;
    t.x.resize(n);
    t.y.resize(n);
    t.width.assign(n, width);
    t.kappa.assign(n, kappa);
    if (n <= 0) return t;
    for (int i = 0; i < n; i++) {
      const double a = 2 * 3.14159265358979323846 * i / n;
      t.x[i] = r * std::cos(a);
      t.y[i] = r * std::sin(a);
    }
    double len = 0;
    for (int i = 0; i < n; i++) {
      const int j = (i + 1) % n;
      len += std::hypot(t.x[j] - t.x[i], t.y[j] - t.y[i]);
    }
    t.length = len;
    t.ds = n > 0 ? len / n : 0.0;
    return t;
  };

  r2w::Car car;
  car.topSpeed = 14.6;
  car.launchAccel = 6.36;
  car.brakeDecel = 8.37;
  car.maxSteerDeg = 120;
  car.latGrip = 24;
  const r2w::Surface asphalt;

  check(r2w::curvature(none, none).empty(), "solver: curvature of empty geometry is empty");
  check(r2w::secondDerivs(none).empty(), "solver: periodic spline of empty controls is empty");
  check(r2w::splineAt(none, none, 0.0) == 0.0, "solver: splineAt on empty controls returns zero");
  {
    const r2w::Profile p = r2w::solveLap(r2w::Line{}, r2w::Car{}, asphalt);
    check(profileFinite(p, 0), "solver: an empty line solves to an empty finite profile");
  }
  {
    const r2w::Track emptyTrack;
    const r2w::Line centre = r2w::centreLine(emptyTrack);
    check(centre.n == 0 && std::isfinite(centre.length) && std::isfinite(centre.ds),
          "solver: an empty track centreline is finite");
  }
  {
    const r2w::Track emptyTrack;
    const r2w::Line l = r2w::optimizeLine(
        emptyTrack, [](const r2w::Line& cand) { return cand.length; }, 0.55, {{12.0, 1}});
    check(l.n == 0 && std::isfinite(l.length) && std::isfinite(l.ds),
          "solver: optimizeLine on an empty track is finite");
  }

  std::vector<std::pair<std::string, r2w::Track>> degenerate;
  degenerate.push_back({"empty", ring(0, 0, 10, 0)});
  degenerate.push_back({"single node", ring(1, 20, 10, 0.05)});
  degenerate.push_back({"two nodes", ring(2, 20, 10, 0.05)});
  degenerate.push_back({"duplicate points", ring(8, 0, 10, 0)});
  degenerate.push_back({"tiny radius", ring(16, 0.001, 10, 0)});
  degenerate.push_back({"zero width", ring(16, 20, 0, 0)});
  degenerate.push_back({"negative width", ring(16, 20, -10, 0)});
  degenerate.push_back({"extreme compiled curvature", ring(16, 20, 10, 1e12)});
  degenerate.push_back({"large finite coordinates", ring(16, 1e6, 10, 0)});
  {
    r2w::Track t = ring(6, 1, 10, 0);
    double len = 0;
    for (int i = 0; i < t.n; i++) {
      t.x[i] = 100.0 * i;
      t.y[i] = 250.0;
      const int j = (i + 1) % t.n;
      len += std::hypot(t.x[j] - t.x[i], t.y[j] - t.y[i]);
    }
    t.length = len;
    t.ds = len / t.n;
    degenerate.push_back({"collinear points", t});
  }

  std::vector<std::string> failures;
  for (const auto& c : degenerate) {
    for (bool standing : {false, true}) {
      for (bool useBoost : {true, false}) {
        const std::string why = finiteSolveCheck(c.second, car, asphalt, standing, useBoost);
        if (!why.empty())
          failures.push_back(c.first + (standing ? " standing" : " flying") +
                             (useBoost ? " boost" : " no boost") + ": " + why);
      }
    }
  }
  check(failures.empty(), "solver: degenerate geometry stays finite in every solve mode",
        failures.empty() ? "" : failures.front());

  failures.clear();
  for (const auto& c : degenerate) {
    const std::string why = finiteOptimizeCheck(c.second, car, asphalt);
    if (!why.empty()) failures.push_back(c.first + ": " + why);
  }
  check(failures.empty(), "solver: optimizeLine stays finite on the degenerate geometries",
        failures.empty() ? "" : failures.front());

  // Non-finite scalars in every solver input must never crash or trigger
  // undefined behaviour, even when the result is not a usable plan.
  std::vector<std::string> bad;
  const std::vector<double> vals = {nan, inf, -inf, 1e300, -1e300, 0.0};
  {
    r2w::Track t = ring(8, 20, 10, 0.05);
    for (double v : vals) {
      t.width.assign(t.n, v);
      t.kappa.assign(t.n, v);
      if (!callHandled([&] { (void)r2w::prepare(t); })) bad.push_back("prepare");
      if (!callHandled([&] { (void)r2w::insideReserveRoom(t); })) bad.push_back("insideReserveRoom");
      if (!callHandled([&] { (void)r2w::centreLine(t); })) bad.push_back("centreLine");
      if (!callHandled([&] {
            const r2w::LinePrepared g = r2w::prepare(ring(8, 20, 10, 0.05));
            (void)r2w::buildLine(t, std::vector<double>(t.n, v), g);
          }))
        bad.push_back("buildLine");
      if (!callHandled([&] { (void)r2w::curvature(std::vector<double>(t.n, v), t.y); }))
        bad.push_back("curvature");
      if (!callHandled([&] { (void)r2w::secondDerivs(std::vector<double>(8, v)); }))
        bad.push_back("secondDerivs");
      if (!callHandled([&] { (void)r2w::splineAt(std::vector<double>(8, v), std::vector<double>(8, 0), v); }))
        bad.push_back("splineAt");
      if (!callHandled([&] {
            (void)r2w::scheduleBoost(std::vector<double>(8, v), std::vector<double>(8, v), v, v, v);
          }))
        bad.push_back("scheduleBoost");
      if (!callHandled([&] {
            r2w::Line line = r2w::centreLine(t);
            line.seg.assign(line.n, v);
            line.ds = v;
            line.length = v;
            r2w::Car c = car;
            c.topSpeed = v;
            c.launchAccel = v;
            c.brakeDecel = v;
            c.maxSteerDeg = v;
            c.latGrip = v;
            c.dirtGrip = v;
            c.accelFadeStart = v;
            c.boostDuration = v;
            r2w::Surface s = asphalt;
            s.grip = v;
            s.drag = v;
            s.topMul = v;
            r2w::SolveOpts opts;
            opts.latUtil = v;
            opts.standing = true;
            (void)r2w::solveLap(line, c, s, opts);
          }))
        bad.push_back("solveLap");
      if (!callHandled([&] {
            r2w::Track all = t;
            all.length = v;
            all.ds = v;
            (void)r2w::optimizeLine(
                all, [](const r2w::Line& cand) { return cand.length; }, 0.55, {{12.0, 1}});
          }))
        bad.push_back("optimizeLine");
    }
  }
  check(bad.empty(), "solver: non-finite values never crash the solver API",
        bad.empty() ? "" : bad.front());

  {
    const r2w::Track t = ring(8, 20, 10, 0.05);
    const r2w::Line base = r2w::centreLine(t);
    r2w::Line line = base;
    line.x.assign(t.n, nan);
    line.y.assign(t.n, inf);
    r2w::SolveOpts opts;
    opts.latUtil = nan;
    std::vector<double> util(t.n, nan);
    opts.latUtilNodes = &util;
    std::vector<unsigned char> fixed(t.n, 1);
    opts.fixedBoost = &fixed;
    r2w::Car c = car;
    c.topSpeed = nan;
    r2w::Surface s = asphalt;
    s.grip = inf;
    bool ok = callHandled([&] { (void)r2w::solveLap(line, c, s, opts); });
    ok = ok && callHandled([&] { (void)r2w::lineAudit(line); });
    ok = ok && callHandled([&] {
      r2w::LinePrepared g = r2w::prepare(t);
      g.nx.assign(t.n, nan);
      g.ny.assign(t.n, -inf);
      (void)r2w::buildLine(t, std::vector<double>(t.n, nan), g);
    });
    check(ok, "solver: non-finite line, options and prepared normals are handled", "");
  }

  // Mismatched array lengths must be rejected or handled without reading past
  // the shorter array.
  {
    bool ok = true;
    std::string detail;
    const std::vector<double> two(2, 0.0), three(3, 0.0);
    if (!callHandled([&] { (void)r2w::curvature(three, two); })) {
      ok = false;
      detail = "curvature threw a non-standard exception";
    }
    auto rejected = [&](const std::function<void()>& fn) {
      try {
        fn();
        return false;
      } catch (const std::exception&) {
        return true;
      } catch (...) {
        return false;
      }
    };
    r2w::Track shortTrack;
    shortTrack.n = 3;
    shortTrack.x.assign(2, 0.0);
    shortTrack.y.assign(2, 0.0);
    shortTrack.width.assign(2, 0.0);
    shortTrack.kappa.assign(2, 0.0);
    if (!rejected([&] { (void)r2w::prepare(shortTrack); })) {
      ok = false;
      detail = "prepare accepted short track arrays";
    }
    r2w::Line shortLine;
    shortLine.n = 3;
    shortLine.x.assign(2, 0.0);
    shortLine.y.assign(2, 0.0);
    if (!rejected([&] { (void)r2w::solveLap(shortLine, car, asphalt); })) {
      ok = false;
      detail = "solveLap accepted a short line";
    }
    std::vector<double> vthree(3, 1.0), vtwo(2, 1.0);
    if (!rejected([&] { (void)r2w::scheduleBoost(vthree, vtwo, 5, 20, 10); })) {
      ok = false;
      detail = "scheduleBoost accepted a short seg array";
    }
    r2w::LinePrepared shortPrepared;
    shortPrepared.N = 3;
    shortPrepared.nx.assign(2, 0.0);
    shortPrepared.ny.assign(2, 0.0);
    const r2w::Track threeTrack = ring(3, 1, 10, 0);
    if (!rejected([&] { (void)r2w::buildLine(threeTrack, three, shortPrepared); })) {
      ok = false;
      detail = "buildLine accepted a short prepared grid";
    }
    r2w::Line auditLine;
    auditLine.n = 3;
    auditLine.z.assign(2, 0.0);
    auditLine.lim.assign(2, 1.0);
    if (r2w::lineAudit(auditLine).inside) {
      ok = false;
      detail = "lineAudit accepted a short line array";
    }
    check(ok, "solver: mismatched array lengths are handled safely", detail);
  }

  // Deterministic random degenerate geometry, all values finite: the solved
  // plan must stay finite and inside its corridor.
  Rng rng;
  bool fuzzOk = true;
  std::string fuzzDetail;
  for (int iter = 0; iter < 60 && fuzzOk; iter++) {
    const int n = static_cast<int>(rng.below(13));
    const double scales[] = {0.0, 1e-6, 1.0, 50.0, 1e4};
    const double scale = scales[rng.below(5)];
    const int pattern = static_cast<int>(rng.below(4));
    r2w::Track t;
    t.id = "fuzz";
    t.n = n;
    t.x.resize(n);
    t.y.resize(n);
    t.width.resize(n);
    t.kappa.resize(n);
    for (int i = 0; i < n; i++) {
      if (pattern == 0) {
        t.x[i] = 0.0;
        t.y[i] = 0.0;
      } else if (pattern == 1) {
        t.x[i] = scale * (i - 0.5 * n);
        t.y[i] = scale * 0.25;
      } else if (pattern == 2) {
        t.x[i] = scale * (static_cast<double>(static_cast<int>(rng.below(5)) - 2));
        t.y[i] = scale * (static_cast<double>(static_cast<int>(rng.below(5)) - 2));
      } else {
        t.x[i] = scale * (static_cast<double>(static_cast<int>(rng.below(21)) - 10) / 10.0);
        t.y[i] = scale * (static_cast<double>(static_cast<int>(rng.below(21)) - 10) / 10.0);
      }
      const double widths[] = {0.0, 0.05, 0.5, 2.0, 10.0, 50.0, -1.0};
      const double kappas[] = {0.0, 0.01, -0.01, 0.15, -0.15, 1.0, -1.0, 1e6};
      t.width[i] = widths[rng.below(7)];
      t.kappa[i] = kappas[rng.below(8)];
    }
    double len = 0;
    for (int i = 0; i < n; i++) {
      const int j = (i + 1) % n;
      len += std::hypot(t.x[j] - t.x[i], t.y[j] - t.y[i]);
    }
    t.length = len;
    t.ds = n > 0 ? len / n : 0.0;
    const double tops[] = {0.0, 1.0, 14.6, 80.0};
    const double accels[] = {0.0, 1.0, 6.36};
    const double brakes[] = {0.0, 1.0, 8.37};
    const double steers[] = {0.0, 1.0, 30.0, 120.0};
    const double grips[] = {0.0, 1.0, 24.0};
    r2w::Car c;
    c.topSpeed = tops[rng.below(4)];
    c.launchAccel = accels[rng.below(3)];
    c.brakeDecel = brakes[rng.below(3)];
    c.maxSteerDeg = steers[rng.below(4)];
    c.latGrip = grips[rng.below(3)];
    c.dirtGrip = rng.below(2) ? 0.0 : 1.0;
    c.accelFadeStart = rng.below(3) ? 0.7 : 1.0;
    c.boostDuration = rng.below(3) ? 5.0 : 0.0;
    r2w::Surface s;
    s.grip = rng.below(3) ? 1.0 : 0.5;
    s.topMul = rng.below(2) ? 1.0 : 1.5;
    s.dirt = rng.below(2) != 0;
    const std::string whyFly = finiteSolveCheck(t, c, s, false, true);
    const std::string whyStand = finiteSolveCheck(t, c, s, true, false);
    const std::string whyOpt = iter % 12 == 0 ? finiteOptimizeCheck(t, c, s) : std::string();
    if (!whyFly.empty() || !whyStand.empty() || !whyOpt.empty()) {
      fuzzOk = false;
      fuzzDetail = "iteration " + std::to_string(iter) + " (n=" + std::to_string(n) +
                   ", pattern=" + std::to_string(pattern) + "): " +
                   (!whyFly.empty() ? whyFly : !whyStand.empty() ? whyStand : whyOpt);
    }
  }
  check(fuzzOk, "solver: fuzz 60 finite degenerate geometries without a bad plan", fuzzDetail);

  // Deterministic random non-finite and extreme inputs: no crash, no UB.
  bool nonFiniteOk = true;
  std::string nonFiniteDetail;
  auto pickSpecial = [&]() {
    switch (rng.below(6)) {
      case 0: return nan;
      case 1: return inf;
      case 2: return -inf;
      case 3: return 1e300;
      case 4: return -1e300;
      default: return 0.0;
    }
  };
  for (int iter = 0; iter < 80 && nonFiniteOk; iter++) {
    const int n = static_cast<int>(rng.below(9));
    r2w::Track t;
    t.id = "fuzz";
    t.n = n;
    t.x.resize(n);
    t.y.resize(n);
    t.width.resize(n);
    t.kappa.resize(n);
    for (int i = 0; i < n; i++) {
      t.x[i] = static_cast<double>(static_cast<int>(rng.below(21)) - 10);
      t.y[i] = static_cast<double>(static_cast<int>(rng.below(21)) - 10);
      t.width[i] = static_cast<double>(rng.below(20));
      t.kappa[i] = static_cast<double>(static_cast<int>(rng.below(11)) - 5) * 0.1;
    }
    if (n > 0) {
      if (rng.below(2)) t.x[rng.below(n)] = pickSpecial();
      if (rng.below(2)) t.y[rng.below(n)] = pickSpecial();
      if (rng.below(3) == 0) t.width[rng.below(n)] = pickSpecial();
      if (rng.below(3) == 0) t.kappa[rng.below(n)] = pickSpecial();
    }
    t.length = rng.below(3) == 0 ? pickSpecial() : static_cast<double>(rng.below(1000));
    t.ds = rng.below(3) == 0 ? pickSpecial() : static_cast<double>(rng.below(100));
    r2w::Car c;
    c.topSpeed = rng.below(2) ? pickSpecial() : 14.6;
    c.launchAccel = rng.below(3) == 0 ? pickSpecial() : 6.36;
    c.brakeDecel = rng.below(3) == 0 ? pickSpecial() : 8.37;
    c.maxSteerDeg = rng.below(3) == 0 ? pickSpecial() : 120.0;
    c.latGrip = rng.below(2) ? pickSpecial() : 24.0;
    c.dirtGrip = rng.below(3) == 0 ? pickSpecial() : 1.0;
    c.accelFadeStart = rng.below(3) == 0 ? pickSpecial() : 0.7;
    c.boostDuration = rng.below(3) == 0 ? pickSpecial() : 5.0;
    r2w::Surface s;
    s.grip = rng.below(2) ? pickSpecial() : 1.0;
    s.topMul = rng.below(3) == 0 ? pickSpecial() : 1.0;
    s.dirt = rng.below(2) != 0;
    r2w::Line line;
    line.n = n;
    line.x = t.x;
    line.y = t.y;
    line.z.assign(n, 0.0);
    line.seg.resize(n);
    line.lim.assign(n, 1.0);
    line.lo.assign(n, -1.0);
    line.hi.assign(n, 1.0);
    for (int i = 0; i < n; i++) {
      const int j = (i + 1) % n;
      line.seg[i] = rng.below(2) ? std::hypot(line.x[j] - line.x[i], line.y[j] - line.y[i]) : 1.0;
      if (rng.below(3) == 0) line.seg[i] = pickSpecial();
    }
    line.ds = rng.below(3) == 0 ? pickSpecial() : 1.0;
    line.length = rng.below(3) == 0 ? pickSpecial() : 100.0;
    if (rng.below(3) == 0) {
      line.kappa.resize(n);
      for (int i = 0; i < n; i++) line.kappa[i] = rng.below(2) ? pickSpecial() : 0.1;
      line.hasKappa = true;
    }
    r2w::SolveOpts opts;
    opts.latUtil = rng.below(3) == 0 ? pickSpecial() : 0.85;
    opts.standing = rng.below(2) != 0;
    opts.useBoost = rng.below(2) != 0;
    std::vector<double> util(n, 0.85);
    for (int i = 0; i < n; i++) util[i] = rng.below(2) ? 0.85 : pickSpecial();
    if (rng.below(2)) opts.latUtilNodes = &util;
    std::vector<unsigned char> fixed(n, 0);
    for (int i = 0; i < n; i++) fixed[i] = static_cast<unsigned char>(rng.below(2));
    if (rng.below(3) == 0) opts.fixedBoost = &fixed;

    bool ok = callHandled([&] { (void)r2w::curvature(t.x, t.y); });
    ok = ok && callHandled([&] { (void)r2w::curvature(t.x, none); });
    ok = ok && callHandled([&] { (void)r2w::prepare(t); });
    ok = ok && callHandled([&] { (void)r2w::insideReserveRoom(t); });
    ok = ok && callHandled([&] { (void)r2w::centreLine(t); });
    ok = ok && callHandled([&] {
      const std::vector<double> zc(n, pickSpecial());
      const std::vector<double> M = r2w::secondDerivs(zc);
      (void)r2w::splineAt(zc, M, pickSpecial());
    });
    ok = ok && callHandled([&] {
      std::vector<double> vref(n), seg(n);
      for (int i = 0; i < n; i++) {
        vref[i] = pickSpecial();
        seg[i] = pickSpecial();
      }
      (void)r2w::scheduleBoost(vref, seg, pickSpecial(), pickSpecial(), pickSpecial());
    });
    ok = ok && callHandled([&] { (void)r2w::solveLap(line, c, s, opts); });
    ok = ok && callHandled([&] { (void)r2w::lineAudit(line); });
    if (iter % 4 == 0) {
      ok = ok && callHandled([&] {
        const double spacing = pickSpecial();
        (void)r2w::optimizeLine(
            t, [](const r2w::Line& cand) { return cand.length; }, 0.55, {{spacing, 1}});
      });
    }
    if (!ok) {
      nonFiniteOk = false;
      nonFiniteDetail = "iteration " + std::to_string(iter) + " (n=" + std::to_string(n) + ")";
    }
  }
  check(nonFiniteOk, "solver: fuzz 80 non-finite and extreme inputs without a crash", nonFiniteDetail);
}

#ifndef _WIN32

// ------------------------------------------------------- loopback server
int waitReadableFd(int fd, int ms) {
  fd_set set;
  FD_ZERO(&set);
  FD_SET(fd, &set);
  timeval tv{};
  tv.tv_sec = ms / 1000;
  tv.tv_usec = (ms % 1000) * 1000;
  return select(fd + 1, &set, nullptr, nullptr, &tv);
}

int acceptFor(int listenFd, int ms) {
  if (waitReadableFd(listenFd, ms) <= 0) return -1;
  return accept(listenFd, nullptr, nullptr);
}

bool sendAllFd(int fd, const std::string& data) {
  size_t off = 0;
  while (off < data.size()) {
#ifdef MSG_NOSIGNAL
    const ssize_t n = send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
#else
    const ssize_t n = send(fd, data.data() + off, data.size() - off, 0);
#endif
    if (n <= 0) return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

bool recvUntil(int fd, const std::string& marker, size_t maxLen, int timeoutMs) {
  std::string got;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (got.find(marker) == std::string::npos) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return false;
    const int remaining =
        static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    if (waitReadableFd(fd, std::max(1, remaining)) <= 0) return false;
    char buf[4096];
    const ssize_t n = recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) return false;
    got.append(buf, static_cast<size_t>(n));
    if (got.size() > maxLen) return false;
  }
  return true;
}

// Signal EOF to the client after the last write, then keep reading until the
// client closes, so the client never sends into a closed socket.
void finishFd(int fd) {
  shutdown(fd, SHUT_WR);
  char buf[1024];
  for (;;) {
    if (waitReadableFd(fd, 1000) <= 0) break;
    const ssize_t n = recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) break;
  }
  close(fd);
}

class LoopListener {
 public:
  LoopListener() {
    fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return;
    int one = 1;
    setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return;
    if (listen(fd_, 8) != 0) return;
    socklen_t len = sizeof(addr);
    if (getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) return;
    port_ = ntohs(addr.sin_port);
  }
  ~LoopListener() {
    if (fd_ >= 0) close(fd_);
  }
  int fd() const { return fd_; }
  int port() const { return port_; }

 private:
  int fd_ = -1;
  int port_ = 0;
};

std::string httpResponse(int status, const std::string& body) {
  const char* text = status == 200 ? "OK" : status == 403 ? "Forbidden" : "Error";
  return "HTTP/1.1 " + std::to_string(status) + " " + text +
         "\r\nContent-Length: " + std::to_string(body.size()) +
         "\r\nConnection: close\r\n\r\n" + body;
}

std::thread serveHttp(LoopListener& listener, const std::string& response) {
  return std::thread([&listener, response] {
    const int fd = acceptFor(listener.fd(), 5000);
    if (fd < 0) return;
    if (!recvUntil(fd, "\r\n\r\n", 65536, 5000)) {
      close(fd);
      return;
    }
    sendAllFd(fd, response);
    shutdown(fd, SHUT_WR);
    close(fd);
  });
}

std::string wsFrame(unsigned opcode, bool fin, const std::string& payload, bool masked = false,
                    int lengthMode = 0) {
  std::string out;
  out.push_back(static_cast<char>((fin ? 0x80 : 0) | (opcode & 0x0f)));
  const size_t n = payload.size();
  const bool long16 = lengthMode == 126 || (lengthMode == 0 && n >= 126 && n < 65536);
  const bool long64 = lengthMode == 127 || (lengthMode == 0 && n >= 65536);
  const unsigned char maskBit = masked ? 0x80 : 0;
  if (long64) {
    out.push_back(static_cast<char>(maskBit | 127));
    putBe64(out, static_cast<uint64_t>(n));
  } else if (long16) {
    out.push_back(static_cast<char>(maskBit | 126));
    putBe16(out, static_cast<uint16_t>(n));
  } else {
    out.push_back(static_cast<char>(maskBit | static_cast<unsigned char>(n & 0x7f)));
  }
  const unsigned char mask[4] = {0x11, 0x22, 0x33, 0x44};
  if (masked) out.append(reinterpret_cast<const char*>(mask), 4);
  std::string body = payload;
  if (masked) {
    for (size_t i = 0; i < body.size(); i++) body[i] = static_cast<char>(body[i] ^ mask[i % 4]);
  }
  return out + body;
}

std::string wsUpgradeHead() {
  return "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n";
}

std::thread serveWsBytes(LoopListener& listener, const std::string& bytes) {
  return std::thread([&listener, bytes] {
    const int fd = acceptFor(listener.fd(), 5000);
    if (fd < 0) return;
    if (!recvUntil(fd, "\r\n\r\n", 65536, 5000)) {
      close(fd);
      return;
    }
    sendAllFd(fd, wsUpgradeHead() + bytes);
    finishFd(fd);
  });
}

std::thread serveRawWs(LoopListener& listener, const std::string& response) {
  return std::thread([&listener, response] {
    const int fd = acceptFor(listener.fd(), 5000);
    if (fd < 0) return;
    if (!recvUntil(fd, "\r\n\r\n", 65536, 5000)) {
      close(fd);
      return;
    }
    sendAllFd(fd, response);
    finishFd(fd);
  });
}

std::string targetList(int port) {
  return "[{\"id\":\"1\",\"type\":\"page\",\"title\":\"stub\",\"url\":\"http://127.0.0.1/race2win\","
         "\"webSocketDebuggerUrl\":\"ws://127.0.0.1:" +
         std::to_string(port) + "/devtools/page/1\"}]";
}

std::thread serveCdp(LoopListener& listener, const std::vector<std::string>& frames) {
  return std::thread([&listener, frames] {
    const int http = acceptFor(listener.fd(), 5000);
    if (http < 0) return;
    if (!recvUntil(http, "\r\n\r\n", 65536, 5000)) {
      close(http);
      return;
    }
    sendAllFd(http, httpResponse(200, targetList(listener.port())));
    shutdown(http, SHUT_WR);
    close(http);

    const int ws = acceptFor(listener.fd(), 5000);
    if (ws < 0) return;
    if (!recvUntil(ws, "\r\n\r\n", 65536, 5000)) {
      close(ws);
      return;
    }
    std::string out = wsUpgradeHead();
    for (const auto& payload : frames) out += wsFrame(0x1, true, payload);
    sendAllFd(ws, out);
    finishFd(ws);
  });
}

// ------------------------------------------------------------ WebSocket
void websocketTests() {
  auto recvCase = [&](const std::string& label, const std::string& serverBytes, bool expectOk,
                      const std::string& expectOut, const std::string& expectErrPart) {
    LoopListener listener;
    check(listener.port() > 0, "ws: loopback listener starts", label);
    if (listener.port() <= 0) return;
    std::thread th = serveWsBytes(listener, serverBytes);
    r2w::WebSocket ws;
    std::string err;
    const bool connected = ws.connect("127.0.0.1", listener.port(), "/devtools/page/1", err);
    bool got = false;
    std::string out;
    if (connected) got = ws.recvText(out, err, 1000);
    ws.close();
    th.join();
    bool pass = connected && got == expectOk;
    if (expectOk) pass = pass && out == expectOut;
    if (!expectErrPart.empty()) pass = pass && err.find(expectErrPart) != std::string::npos;
    check(pass, label,
          "connected=" + std::string(connected ? "yes" : "no") + ", recv=" +
              (got ? "yes" : "no") + ", out=" + out + ", err=" + err);
  };

  recvCase("ws: reads an unfragmented text frame", wsFrame(0x1, true, "hello"), true, "hello", "");
  recvCase("ws: reads a masked server frame", wsFrame(0x1, true, "masked", true), true, "masked", "");
  recvCase("ws: joins fragmented text frames",
           wsFrame(0x1, false, "hel") + wsFrame(0x0, true, "lo"), true, "hello", "");
  recvCase("ws: ignores ping and reads the next text frame",
           wsFrame(0x9, true, "p") + wsFrame(0x1, true, "after"), true, "after", "");
  recvCase("ws: ignores a reserved opcode",
           wsFrame(0x3, true, "x") + wsFrame(0x1, true, "ok"), true, "ok", "");
  recvCase("ws: reports a close frame as failure", wsFrame(0x8, true, ""), false, "", "closed by peer");
  recvCase("ws: reads a 126-encoded payload", wsFrame(0x1, true, std::string(300, 'a')), true,
           std::string(300, 'a'), "");
  recvCase("ws: reads a 127-encoded short payload", wsFrame(0x1, true, "long-form", false, 127), true,
           "long-form", "");
  recvCase("ws: rejects a truncated header", std::string("\x81", 1), false, "", "closed");
  recvCase("ws: rejects a truncated extended length", std::string("\x81\x7e\x00", 3), false, "", "closed");
  recvCase("ws: rejects a truncated 64-bit length", std::string("\x81\x7f", 2) + std::string(4, '\0'),
           false, "", "closed");
  recvCase("ws: rejects a masked frame with a truncated mask",
           std::string("\x81\x85\x00\x00", 4), false, "", "closed");
  recvCase("ws: rejects a truncated payload", std::string("\x81\x05" "abc", 5), false, "", "closed");

  std::string huge;
  huge.push_back(static_cast<char>(0x81));
  huge.push_back(static_cast<char>(0x7f));
  putBe64(huge, 0xffffffffffffffffULL);
  recvCase("ws: rejects a forged 64-bit length without allocating", huge, false, "", "too large");

  std::string overCap;
  overCap.push_back(static_cast<char>(0x81));
  overCap.push_back(static_cast<char>(0x7f));
  putBe64(overCap, (64ULL << 20) + 1);
  recvCase("ws: rejects a frame over the size cap", overCap, false, "", "too large");

  // Handshake failures.
  {
    LoopListener listener;
    std::thread th = serveRawWs(listener, "HTTP/1.1 403 Forbidden\r\n\r\n");
    r2w::WebSocket ws;
    std::string err;
    const bool ok = ws.connect("127.0.0.1", listener.port(), "/", err);
    ws.close();
    th.join();
    check(!ok && err.find("upgrade rejected") != std::string::npos,
          "ws: reports an HTTP upgrade rejection", err);
  }
  {
    LoopListener listener;
    std::thread th = serveRawWs(listener, "HTTP/1.1 101 Switching Protocols\r\n");
    r2w::WebSocket ws;
    std::string err;
    const bool ok = ws.connect("127.0.0.1", listener.port(), "/", err);
    ws.close();
    th.join();
    check(!ok && err.find("handshake failed") != std::string::npos,
          "ws: rejects a handshake with no header terminator", err);
  }

  // Fuzz the frame reader with random byte streams after a valid handshake.
  Rng rng;
  bool fuzzOk = true;
  std::string detail;
  for (int i = 0; i < 80; i++) {
    std::string bytes;
    const size_t len = rng.below(90);
    for (size_t k = 0; k < len; k++) bytes.push_back(static_cast<char>(rng.next() & 0xff));
    LoopListener listener;
    std::thread th = serveWsBytes(listener, bytes);
    r2w::WebSocket ws;
    std::string err;
    const bool connected = ws.connect("127.0.0.1", listener.port(), "/", err);
    if (connected) {
      std::string out;
      ws.recvText(out, err, 200);
    } else {
      fuzzOk = false;
      detail = "handshake failed: " + err;
    }
    ws.close();
    th.join();
  }
  check(fuzzOk, "ws: fuzz 80 random server byte streams without a crash", detail);
}

// ------------------------------------------------------------------ CDP
void cdpListTests() {
  auto listCase = [&](const std::string& label, int status, const std::string& body, bool expectOk,
                      const std::string& expectErrPart, size_t expectTargets) {
    LoopListener listener;
    std::thread th = serveHttp(listener, httpResponse(status, body));
    std::vector<r2w::CdpTarget> targets;
    std::string err;
    const bool ok = r2w::listTargets(listener.port(), targets, err);
    th.join();
    bool pass = ok == expectOk && targets.size() == expectTargets;
    if (!expectErrPart.empty()) pass = pass && err.find(expectErrPart) != std::string::npos;
    check(pass, label, "ok=" + std::string(ok ? "yes" : "no") + ", targets=" +
                           std::to_string(targets.size()) + ", err=" + err);
  };

  listCase("cdp: listTargets reads a valid target list", 200, targetList(9000), true, "", 1);
  listCase("cdp: listTargets rejects malformed JSON", 200, "{bad", false, "not valid JSON", 0);
  listCase("cdp: listTargets rejects a non-array document", 200, "{}", false, "not an array", 0);
  listCase("cdp: listTargets rejects an HTTP error", 500, "oops", false, "500", 0);
  listCase("cdp: listTargets skips unusable entries", 200,
           "[null,1,{\"webSocketDebuggerUrl\":123},{\"type\":\"page\"}]", true, "", 0);

  {
    LoopListener listener;
    std::thread th = serveHttp(listener, "HTTP/1.1 200 OK\r\n");
    std::vector<r2w::CdpTarget> targets;
    std::string err;
    const bool ok = r2w::listTargets(listener.port(), targets, err);
    th.join();
    check(!ok && err.find("malformed HTTP response") != std::string::npos,
          "cdp: listTargets rejects a malformed HTTP response", err);
  }

  {
    const std::string body =
        "[{\"type\":\"page\",\"url\":\"x\",\"webSocketDebuggerUrl\":\"http://127.0.0.1/\"}]";
    LoopListener listener;
    std::thread th = serveHttp(listener, httpResponse(200, body));
    r2w::Cdp cdp;
    std::string err;
    const bool ok = cdp.attach(listener.port(), err);
    cdp.close();
    th.join();
    check(!ok && err.find("bad webSocketDebuggerUrl") != std::string::npos,
          "cdp: attach rejects a malformed websocket URL", err);
  }
  {
    const std::string body = "[{\"type\":\"other\",\"webSocketDebuggerUrl\":\"ws://127.0.0.1:1/\"}]";
    LoopListener listener;
    std::thread th = serveHttp(listener, httpResponse(200, body));
    r2w::Cdp cdp;
    std::string err;
    const bool ok = cdp.attach(listener.port(), err);
    cdp.close();
    th.join();
    check(!ok && err.find("no page target") != std::string::npos,
          "cdp: attach rejects a list with no page target", err);
  }

  // Fuzz /json/list bodies through the real HTTP reader.
  Rng rng;
  const std::string alphabet = "{}[],:\"\\0123456789abcdefnultr truefals-+eE. \n\t\r";
  bool fuzzOk = true;
  std::string detail;
  for (int i = 0; i < 60 && fuzzOk; i++) {
    std::string body;
    const size_t len = rng.below(80);
    for (size_t k = 0; k < len; k++) body.push_back(alphabet[rng.below(alphabet.size())]);
    LoopListener listener;
    if (listener.port() <= 0) {
      fuzzOk = false;
      detail = "loopback listener did not start";
      break;
    }
    std::thread th = serveHttp(listener, httpResponse(200, body));
    std::vector<r2w::CdpTarget> targets;
    std::string err;
    const bool ok = r2w::listTargets(listener.port(), targets, err);
    th.join();
    // listTargets must accept a body only when it parses as a JSON array, and
    // a rejection must carry an error message.
    bool parsesAsArray = false;
    try {
      parsesAsArray = r2w::parseJson(body).type == r2w::Json::ARR;
    } catch (const std::exception&) {
    }
    if (ok != parsesAsArray) {
      fuzzOk = false;
      detail = std::string("ok=") + (ok ? "yes" : "no") + " but parses as array=" +
               (parsesAsArray ? "yes" : "no") + ": " + body;
    } else if (!ok && err.empty()) {
      fuzzOk = false;
      detail = "rejected without an error message: " + body;
    }
  }
  check(fuzzOk, "cdp: fuzz 60 random /json/list bodies without a crash", detail);
}

void cdpCallTests() {
  auto callCase = [&](const std::string& label, const std::vector<std::string>& frames, bool expectOk,
                      const std::string& expectErrPart, bool expectValue42) {
    LoopListener listener;
    std::thread th = serveCdp(listener, frames);
    r2w::Cdp cdp;
    std::string err;
    bool ok = cdp.attach(listener.port(), err);
    r2w::Json result;
    if (ok) ok = cdp.call("Runtime.evaluate", "{}", result, err, 1000);
    bool value42 = false;
    if (ok) {
      const r2w::Json* v = result.get("value");
      value42 = v && v->type == r2w::Json::NUM && v->number == 42;
    }
    cdp.close();
    th.join();
    bool pass = ok == expectOk;
    if (expectValue42) pass = pass && value42;
    if (!expectErrPart.empty()) pass = pass && err.find(expectErrPart) != std::string::npos;
    check(pass, label, "ok=" + std::string(ok ? "yes" : "no") + ", err=" + err);
  };

  callCase("cdp: call returns a matching response", {"{\"id\":1,\"result\":{\"value\":42}}"}, true, "",
           true);
  callCase("cdp: call reports a protocol error", {"{\"id\":1,\"error\":{\"message\":\"boom\"}}"},
           false, "boom", false);
  callCase("cdp: call reports a thrown script exception",
           {"{\"id\":1,\"result\":{\"exceptionDetails\":{\"text\":\"oops\"}}}"}, false, "oops", false);
  callCase("cdp: call rejects malformed JSON in a response", {"{bad"}, false, "bad CDP message",
           false);
  callCase("cdp: call fails when the server closes without a response", {}, false, "closed", false);

  {
    const std::vector<std::string> frames = {
        "{\"method\":\"Custom.event\",\"params\":{\"x\":7}}",
        "{\"id\":1,\"result\":{\"value\":42}}",
    };
    LoopListener listener;
    std::thread th = serveCdp(listener, frames);
    r2w::Cdp cdp;
    std::string err;
    bool ok = cdp.attach(listener.port(), err);
    r2w::Json result;
    if (ok) ok = cdp.call("Runtime.evaluate", "{}", result, err, 1000);
    r2w::Json event;
    bool got = false;
    if (ok) got = cdp.waitEvent("Custom.event", event, err, 200);
    const r2w::Json* params = got ? event.get("params") : nullptr;
    const r2w::Json* x = params ? params->get("x") : nullptr;
    const bool value7 = x && x->type == r2w::Json::NUM && x->number == 7;
    cdp.close();
    th.join();
    check(ok && got && value7, "cdp: waitEvent returns an event stored while a call waited", err);
  }
  {
    LoopListener listener;
    std::thread th = serveCdp(listener, {"{bad"});
    r2w::Cdp cdp;
    std::string err;
    const bool attached = cdp.attach(listener.port(), err);
    r2w::Json event;
    const bool ok = attached && cdp.waitEvent("X", event, err, 1000);
    cdp.close();
    th.join();
    check(attached && !ok && err.find("bad CDP message") != std::string::npos,
          "cdp: waitEvent rejects malformed JSON in an event", err);
  }

  // Fuzz CDP responses with random text frames after a real attach and call.
  Rng rng;
  const std::string alphabet = "{}[],:\"\\0123456789abcdefnultr truefals-+eE. \n\t\r";
  bool fuzzOk = true;
  std::string detail;
  for (int i = 0; i < 40; i++) {
    std::string payload;
    const size_t len = rng.below(100);
    for (size_t k = 0; k < len; k++) payload.push_back(alphabet[rng.below(alphabet.size())]);
    LoopListener listener;
    std::thread th = serveCdp(listener, {payload});
    r2w::Cdp cdp;
    std::string err;
    const bool attached = cdp.attach(listener.port(), err);
    if (attached) {
      r2w::Json result;
      cdp.call("Runtime.evaluate", "{}", result, err, 500);
    } else {
      fuzzOk = false;
      detail = "attach failed: " + err;
    }
    cdp.close();
    th.join();
  }
  check(fuzzOk, "cdp: fuzz 40 random CDP response payloads without a crash", detail);
}

#else

void websocketTests() {
  check(false, "ws: loopback tests are not supported on Windows");
}
void cdpListTests() {}
void cdpCallTests() {}

#endif

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::cerr << "usage: fuzz-inputs <tracks.bin>\n";
    return 2;
  }
  std::error_code ec;
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  for (int i = 0; i < 8 && g_tmp.empty(); i++) {
    const auto cand = std::filesystem::temp_directory_path() /
                      ("r2w-fuzz-" + std::to_string(stamp) + "-" + std::to_string(i));
    if (!std::filesystem::exists(cand, ec) && std::filesystem::create_directories(cand, ec)) g_tmp = cand;
  }
  if (g_tmp.empty()) {
    std::cerr << "fuzz-inputs: cannot create a temp directory\n";
    return 2;
  }

  std::string netErr;
  r2w::netInit(netErr);
  jsonTests();
  fixtureTests(argv[1]);
  solverTests();
  websocketTests();
  cdpListTests();
  cdpCallTests();
  r2w::netShutdown();

  std::filesystem::remove_all(g_tmp, ec);
  std::cout << (g_failures == 0 ? "fuzz-inputs harness: PASS\n" : "fuzz-inputs harness: FAIL\n");
  return g_failures == 0 ? 0 : 1;
}
