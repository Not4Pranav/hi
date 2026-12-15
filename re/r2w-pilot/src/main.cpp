// r2w_pilot — offline solver first, live pilot later.
//
//   r2w_pilot selftest
//   r2w_pilot verify --fixture test/fixture/tracks.bin --laps ../rare2win/sim/perfect-laps.json
//
// `verify` re-solves every track with the C++ port and compares the flying,
// standing and centreline lap times against sim/perfect-laps.json.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
// windows.h pulls in the obsolete winsock.h unless this is set, and winsock.h
// before winsock2.h (from net.h) makes the two headers clash. NOMINMAX keeps
// its min/max macros from breaking std::min({...}) and numeric_limits::max().
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "agent.h"
#include "cdp.h"
#include "chrome.h"
#include "control.h"
#include "fixture.h"
#include "json.h"
#include "jsonout.h"
#include "lap.h"
#include "line.h"
#include "model.h"
#include "net.h"

namespace {

constexpr double PI = 3.14159265358979323846;
constexpr double CLEARANCE = 0.55;

// Defined with the Time Trial picker; declared here for the self-test.
std::string slugOf(const std::string& s);
bool courseMatches(const std::string& want, const std::string& shown);
static void rotateBackups(const std::string& path);
// Extra lateral margin the plan leaves at the inside of a corner, on top of
// CLEARANCE, at a corner that uses the whole lateral grip (scaled down with the
// load). The line is solved for the fastest lap, so it sits on the inside edge
// of the corridor wherever that is quicker; the follower does not hold that
// edge, it turns in early and cuts the apex by a few tenths.
//
// Matched A/B on pebble-hill-kart (Race Mode, one browser session, four drives
// per reserve, strictly alternating). 0.15 ran 27.340 / 27.254 / 27.377 /
// 27.305 s (mean 27.319) against 0.30 at 27.526 / 27.422 / 27.542 / 27.593 (mean
// 27.521): the trim is worth 0.20 s a lap, 0.74%, and every 0.15 lap beat every
// 0.30 lap (paired differences 0.17-0.29 s, t ~ 7 on 3 dof).
//
// The live readout (`drive` prints edge / closest / pinch every second) is the
// car's distance to the asphalt edge: the game's half-width for the side the car
// is on, minus |line offset + car drift|, per node, from the live geometry. The
// pinch is a fixed node -- the plan's maximum-curvature corner, node 378 at both
// settings -- not the clearance minimum, which flips between two corners 4 mm
// apart as soon as the reserve moves the line. At that node 0.30 leaves 0.47-0.49
// m over four drives and 0.15 leaves 0.00 m (-0.02 to +0.01): at the hairpin the
// reserve does buy half a metre. Both still reach about 0 m elsewhere on the lap
// -- 0.30 at the turn-in at s 143.4, 0.15 at the hairpin itself and at s 104.8 --
// and no run at either setting went off-track; the centre touches the kerb, which
// grips 1.00, so it costs no lap time. The lap's worst corner is the flick at
// s 143-151, not the hairpin: there the line sweeps 1.07 m across the road in
// 7.5 m while riding the whole lateral grip (v*kappa = 1.55 rad/s, exactly the
// grip-limited yaw rate, so the feedforward alone leaves no authority to correct)
// and the follower trails the sweep by v*tau = 3.3 m of path, 0.8 m of offset --
// five times the 0.15 m the reserve moves that line. 0.15 keeps the 0.20 s.
// Practice is pinned to pebble-hill-kart through the game's own
// Time Trial setup (`drive --track`, see pinTimeTrialTrack): 27.471 / 27.473 s.
constexpr double INSIDE_RESERVE = 0.15;  // default; `drive --reserve` overrides it

// Defined early so cmdSelftest (defined below in this anonymous namespace) can
// name the capabilities and call the parser; the parser itself is defined later.
enum BrowserCaps {
  kCapsSession = 1u << 0,
  kCapsEval = 1u << 1,
  kCapsSolve = 1u << 2,
  kCapsDrive = 1u << 3,
};
struct BrowserArgs {
  std::string chrome;
  std::string url;
  std::string out;
  std::vector<std::string> clicks;
  std::vector<std::string> evals;
  std::string fixture;
  std::string track;
  std::string presets;
  std::string trace;
  std::string chromeLog;
  std::string weather = "dry";
  std::string tyre = "soft";
  bool plan = false;
  bool saveTriple = false;
  bool json = false;
  int port = 9333;
  int attachPort = 0;
  int waitMs = 8000;
  bool waitSet = false;
  double seconds = 45;
  int laps = 1;
  double reserve = INSIDE_RESERVE;
  bool reserveSet = false;
  bool headless = true;
  bool noSandbox = false;
};
BrowserArgs parseBrowserArgs(int argc, char** argv, unsigned caps);
// The follower caps its corner speed at this fraction of the lateral grip
// (control.h, UTIL) to keep some steering authority. The profile is solved at
// the same fraction: solving at the full limit puts the plan's corner speeds
// above the cap, so the follower has to brake *inside* the corner to reach it,
// and the game cuts yaw exactly while the pedal is down -- the car runs wide in
// the corners the line needs rotation. At the cap, the plan's own backward brake
// pass prepares the entry instead. Carried to the page as plan.util.
constexpr double LATERAL_UTIL = 0.85;  // measured starting point, see kTrackPresets
// The port now reproduces the JS reference to floating-point rounding: on the
// committed 58-circuit fixture the worst flying delta is about 3e-13 s. The
// gate only has to absorb rounding noise, so it is tight enough that a real
// change in the solver fails on the first run. A lap delta of 0.1 ms over a
// ~30 s lap is still a 3e-6 relative difference.
constexpr double GATE_MEDIAN = 0.0001;  // seconds (0.1 ms)
constexpr double GATE_MAX = 0.001;      // seconds (1 ms)

// ---------------------------------------------------------------- presets
// What the follower runs at on one (track, weather, tyre) combination: the
// lateral utilisation the speed profile is solved at -- and that the follower
// caps at (control.h, UTIL) -- plus the apex reserve the line is cut by. The
// racing line itself is always searched at full grip: solving it at the cap
// tightened the s 131 entry by 5 cm and put the car on the inside kerb, so the
// line's geometry and the follower's capability are separate knobs.
//
// Race2Win rotates a different circuit every UTC day out of a 58-circuit
// catalogue, with one of three weather bands and one of three compounds, so
// "the preset" is never one row: it is one row per (track, weather, tyre). The
// store resolves exactly that key in three layers, and every run prints which
// layer it used:
//
//   1. `track` rows carry the geometry of one circuit -- the flick window, the
//      apex window, the switchback hold and the approach trim, all in track
//      metres -- plus the utilisation and the apex reserve. `survey` derives a
//      row offline for every circuit in the fixture; a live drive measures the
//      drift of one (track, weather, tyre) and records it as a triple. A
//      circuit the fixture has no geometry for needs its row written by hand.
//   2. `weather` and `tyre` rows correct the track row for the day's grip. They
//      compose with it, so a band can be re-measured without touching any
//      circuit's geometry.
//   3. `triple` rows override any field for one exact (track, weather, tyre)
//      combination. That is where a measured daily combination is recorded: a
//      measurement made on one circuit, in one weather, on one compound lives
//      there and nowhere else.
//
// Only measured rows are trusted. Everything else says so: `confidence` is
// `measured`, `derived` (survey geometry, no live drift) or `fallback` (the
// global row), and an unlisted circuit, weather band or compound prints which
// value it used. The store loads from `presets/presets.txt` (or `--presets`);
// a missing file is the shipped compiled default, not an error.
//
// The flick window: the s 143-151 switchback, where the line sweeps 1.07 m
// across the road in 7.5 m. The 0.85 cap cut the profile to 13.48-13.64 m/s at
// that double apex while the full-grip line held 14.47 m/s flat, so the car
// arrived at the sweep with no rotation left. Lifting the whole window to full
// grip removed the dip but cost lap time and did not recover the margin: the
// minimum is car drift at the turn-in apex (n291, s 143.2), where the follower
// trails the line by v*tau and sits 0.55-0.59 m inside it. So the lift is
// scoped to the exit sweep only (flickStart 145.5 m, after that apex), the
// turn-in still sheds speed through the plan's own backward pass, and the
// flick apex gets its own inside reserve -- room between the line and the
// inside edge, like `reserve` but over one measured stretch -- so the car's
// inside drift does not eat the asphalt there. The corridor is applied through
// a spline, which drags the line a few metres before the window too -- that put
// the s 131 entry back on the inside kerb -- so the line is held at its
// uniform-reserve shape before holdStart and blended over holdSpan metres of
// hand-over; above that the apex reserve only moves the flick. The held entry
// is eased trimDepth metres in over trimFrom-trimTo, because a wide approach
// arrives at the flick with more inside drift.
//
// flickStart/flickLen, apexStart/apexLen, holdStart/holdSpan and the trim ramp
// are track-node metres (i * track.ds); 0 = no window. The live probe instead
// reports line metres (i * plan.ds), 1.5% shorter on pebble-hill, so a position
// read off the probe is not a window position. They are track geometry, so each
// track row carries its own.
struct TrackPreset {
  std::string id;
  double util = LATERAL_UTIL;
  double reserve = INSIDE_RESERVE;
  double flickUtil = 1.0;   // utilisation inside the flick window
  double flickStart = 0.0;  // 0 = no window
  double flickLen = 0.0;    // window length in metres
  double apexReserve = 0.0; // extra inside reserve over the flick apex, metres
  double apexStart = 0.0;   // 0 = no window
  double apexLen = 0.0;     // window length in metres
  // The switchback hold and the approach trim, as offsets from the apex window
  // on every row survey writes (the measured row's absolute metres are the
  // same relationship): holdStart/holdSpan keep the line at its
  // uniform-reserve shape before the apex, and trimFrom/trimFull/trimBack/
  // trimTo ease that held entry in by trimDepth.
  double holdStart = 0.0;
  double holdSpan = 0.0;
  double trimFrom = 0.0, trimFull = 0.0, trimBack = 0.0, trimTo = 0.0;
  double trimDepth = 0.03;
  std::string confidence = "fallback";  // measured | derived | fallback
  // The fixture record this row was derived from (FNV-1a 64, see
  // sim/export-fixture.mjs). `drive` refuses a derived row whose geo no longer
  // matches the fixture, so a regenerated tracks.bin cannot leave a window
  // behind that still calls itself derived.
  std::string geo;
};

// Measured rows only. A row exists when that circuit has been driven; any
// circuit without a row falls back to the global row and says so at run time.
// Measured so far: pebble-hill-kart / dry / soft -- the two Race drives at 0.15
// (`fixline-r015`), the 16-lap alternating trim decision (`ab-t02`/`ab-t03`),
// plus the flick window below.
const std::vector<TrackPreset> kMeasuredTracks = {
    // measured: 27.291 / 27.348 s, 0/0 off-track, max |offset| 0.98 / 0.97 m,
    // 0/0 kerb steps, flick margin 0.55 / 0.57 m and entry margin 0.25 / 0.23 m
    // at s 131.5. The same drive with the reserve windowed 2-4 m early, at
    // 142.0-144.4 track metres, left 0.33 m of margin (and 0.15 with no
    // reserve): the drift minimum reads s 143.8, so the window sits at
    // 144.0-147.0 track metres, directly on it, at 0.60 m of reserve, clipped
    // so the inside corridor limit stays kApexRoom short of the centreline (the
    // built line itself still runs 5 cm past it at the flick). The line before
    // s 136 is held at its uniform-reserve shape, and the held entry is eased
    // 3 cm in over 128-136 m because a wide approach arrives at the flick with
    // more inside drift. The lift covers the exit sweep from n296 (track
    // s 145.5); the car drifts 0.55-0.59 m inside at the turn-in apex.
    {"pebble-hill-kart", 0.85, 0.15, 1.00, 145.5, 7.5, 0.60, 144.0, 3.0,
     136.0, 2.0, 128.0, 130.5, 133.5, 136.0, 0.03, "measured", ""},
};

// The global row: the measured dry-soft figures with no flick or apex window
// (an unmeasured geometry has no known sweep or drift, so the cap stays
// everywhere and the reserve is uniform).
TrackPreset fallbackTrack() {
  TrackPreset p;
  p.id = "*";
  return p;
}

struct WeatherPreset {
  const char* name;
  double utilMul;
  double reserveAdd;
  double flickMul;
};

constexpr WeatherPreset kWeatherPresets[] = {
    {"dry", 1.00, 0.00, 1.00}, {"overcast", 0.99, 0.01, 0.99}, {"wet", 0.97, 0.03, 0.97}};

struct TyrePreset {
  const char* compound;
  double utilMul;
  double reserveAdd;
  double flickMul;
};

constexpr TyrePreset kTyrePresets[] = {
    {"soft", 1.00, 0.00, 1.00}, {"hard", 0.99, 0.01, 0.99}, {"wet", 0.98, 0.02, 0.98}};

// One exact (track, weather, tyre) combination. Only the fields it names are
// overridden; everything else stays what the track row and the corrections
// resolved, so a triple can pin a single number without restating the row.
// `recorded` is the witness: what the drive measured, written as
// `witness.<field>=<value>` and never applied. A marker that pins nothing would
// otherwise keep calling a re-derived window measured.
struct TriplePreset {
  std::string track, weather, tyre;
  std::map<std::string, double> values;
  std::map<std::string, double> recorded;
  std::string confidence = "measured";
  // Fixture record digest this measurement was made against (see TrackPreset::geo).
  // Empty when the measurement's geometry does not come from the fixture.
  std::string geo;
  int line = 0;  // where it was read from, so a replacement can name it
};

struct PresetStore {
  std::string path;
  std::vector<TrackPreset> tracks;
  std::vector<WeatherPreset> weather;
  std::vector<TyrePreset> tyres;
  std::vector<TriplePreset> triples;
};

struct DrivePreset {
  double util = LATERAL_UTIL;
  double reserve = INSIDE_RESERVE;
  double flickUtil = 1.0;
  double flickStart = 0.0;
  double flickLen = 0.0;
  double apexReserve = 0.0;
  double apexStart = 0.0;
  double apexLen = 0.0;
  double holdStart = 0.0;
  double holdSpan = 0.0;
  double trimFrom = 0.0, trimFull = 0.0, trimBack = 0.0, trimTo = 0.0;
  double trimDepth = 0.03;
  std::string track, weather, tyre;
  std::string source;  // measured | derived | fallback | triple
  // Fixture record digest this preset's geometry comes from (empty when it does
  // not depend on the fixture). A measured triple records its own.
  std::string geo;
  // Set when a triple's measured marker records values this combination no
  // longer resolves: the marker then vouches for a window nobody drove. Empty
  // means the marker still describes what is resolved.
  std::string witnessNote;
};

std::string fmt(const char* spec, double v);

// The session reports wetness, not a weather name: the band is the game's own
// dry | overcast | wet with wetness 0..1 (rare2win/FINDINGS.md).
const char* weatherBand(double wetness) {
  if (wetness < 0.05) return "dry";
  if (wetness < 0.55) return "overcast";
  return "wet";
}

// The inverse, for resolving a store row by the band it names: any wetness
// inside the band resolves it.
double bandWetness(const std::string& band) {
  if (band == "overcast") return 0.3;
  if (band == "wet") return 0.8;
  return 0.0;
}

// A number read from a file must be the whole value and finite: `nan` and `inf`
// parse cleanly but poison every comparison downstream, and an empty or partly
// numeric token used to slip through as 0.
bool presetNumber(const std::string& s, double& out) {
  char* end = nullptr;
  errno = 0;
  out = std::strtod(s.c_str(), &end);
  return end != s.c_str() && *end == '\0' && errno != ERANGE && std::isfinite(out);
}

// Command-line numbers: the whole token must parse, be finite and land in
// range. A bare atoi/atof turns `--wait soon` into 0 and `--reserve -0.4` into a
// negative reserve the clamp then hides, so a typo used to change the run
// silently. Returns "" when `out` is set, else the complaint to print.
std::string intArg(const std::string& opt, const std::string& s, int lo, int hi, int& out) {
  char* end = nullptr;
  errno = 0;
  const long v = std::strtol(s.c_str(), &end, 10);
  if (end == s.c_str() || *end != '\0' || errno == ERANGE || v < lo || v > hi)
    return opt + ": expected an integer " + std::to_string(lo) + ".." + std::to_string(hi) +
           ", got \"" + s + "\"";
  out = static_cast<int>(v);
  return "";
}

std::string doubleArg(const std::string& opt, const std::string& s, double lo, double hi,
                      double& out) {
  double v = 0;
  if (!presetNumber(s, v) || v < lo || v > hi)
    return opt + ": expected a number " + fmt("%g", lo) + ".." + fmt("%g", hi) + ", got \"" + s +
           "\"";
  out = v;
  return "";
}

// A bad command line is reported as a CliError so callers (main, and the
// selftest) can turn it into exit code 2 or a recorded pass/fail instead of
// terminating the process outright.
struct CliError {
  std::string msg;
};

// `--json` promises exactly one document on stdout, and a wrong command line is
// no exception: the flag may follow the bad token, so the whole line is read
// before any parsing starts.
bool g_json = false;

[[noreturn]] void flagFail(const std::string& msg) {
  throw CliError{msg};
}

// A numeric flag's value, or the run ends the way any other flag error does.
void intFlag(const std::string& opt, const std::string& s, int lo, int hi, int& out) {
  if (const std::string why = intArg(opt, s, lo, hi, out); !why.empty()) flagFail(why);
}

void realFlag(const std::string& opt, const std::string& s, double lo, double hi, double& out) {
  if (const std::string why = doubleArg(opt, s, lo, hi, out); !why.empty()) flagFail(why);
}

bool jsonRequested(int argc, char** argv) {
  for (int i = 2; i < argc; i++)
    if (std::string(argv[i]) == "--json") return true;
  return false;
}

// The syscalls the atomic store write makes, collected in a table so the
// fault-injection selftest below can fail each one in turn. The default table
// is the real calls, so production takes exactly the same path; nothing else
// in the program touches the table.
struct StoreIo {
  size_t (*write)(const void* buf, size_t size, size_t n, FILE* f);
  int (*flush)(FILE* f);
  int (*syncFile)(int fd);
  int (*closeFile)(FILE* f);
  int (*openDir)(const char* dir);
  int (*syncDir)(int fd);
  int (*closeFd)(int fd);
  int (*replace)(const char* from, const char* to);
};

size_t storeIoWrite(const void* buf, size_t size, size_t n, FILE* f) {
  return std::fwrite(buf, size, n, f);
}
int storeIoFlush(FILE* f) { return std::fflush(f); }
int storeIoCloseFile(FILE* f) { return std::fclose(f); }
#ifndef _WIN32
int storeIoSyncFile(int fd) { return fsync(fd); }
int storeIoOpenDir(const char* dir) { return open(dir, O_RDONLY | O_DIRECTORY); }
int storeIoSyncDir(int fd) { return fsync(fd); }
int storeIoCloseFd(int fd) { return close(fd); }
int storeIoReplace(const char* from, const char* to) { return std::rename(from, to) == 0 ? 0 : -1; }
#else
int storeIoSyncFile(int fd) { return _commit(fd); }
// No directory handle to fsync on Windows: the write-through replace covers it.
int storeIoOpenDir(const char*) { return -1; }
int storeIoSyncDir(int) { return 0; }
int storeIoCloseFd(int) { return 0; }
int storeIoReplace(const char* from, const char* to) {
  return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ? 0 : -1;
}
#endif

const StoreIo kStoreIo = {storeIoWrite,       storeIoFlush,   storeIoSyncFile, storeIoCloseFile,
                          storeIoOpenDir,     storeIoSyncDir, storeIoCloseFd,  storeIoReplace};

// Write a whole file atomically and durably: write to a temp file in the same
// directory, fsync the file, fsync the directory, rename it over the target,
// then fsync the directory again so the rename itself is durable. A crash
// mid-write leaves the previous file (or no file) intact, never a
// half-written one. A directory fsync failure is fatal (returns false);
// note the post-rename fsync can only fail after the target has been replaced.
bool writeAllWith(const std::string& path, const std::string& text, const StoreIo& io) {
  std::filesystem::path p(path);
  std::filesystem::path dir = p.parent_path();
  if (dir.empty()) dir = ".";
  std::error_code ec;
  if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec))
    return false;
  static std::atomic<unsigned> counter{0};
#ifdef _WIN32
  const unsigned pid = GetCurrentProcessId();
#else
  const unsigned pid = static_cast<unsigned>(getpid());
#endif
  const std::string tmp =
      path + ".tmp." + std::to_string(pid) + "." + std::to_string(counter.fetch_add(1));
  {
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = true;
    if (!text.empty() && io.write(text.data(), 1, text.size(), f) != text.size()) ok = false;
    if (ok && io.flush(f) != 0) ok = false;
    if (ok) {
#ifdef _WIN32
      const int fd = _fileno(f);
#else
      const int fd = fileno(f);
#endif
      if (fd < 0 || io.syncFile(fd) != 0) ok = false;
    }
    if (io.closeFile(f) != 0) ok = false;
    if (!ok) {
      std::remove(tmp.c_str());
      return false;
    }
  }
#ifndef _WIN32
  {
    int dfd = io.openDir(dir.c_str());
    if (dfd < 0) { std::remove(tmp.c_str()); return false; }
    if (io.syncDir(dfd) != 0) { io.closeFd(dfd); std::remove(tmp.c_str()); return false; }
    io.closeFd(dfd);
  }
#endif
  if (io.replace(tmp.c_str(), path.c_str()) != 0) {
    std::remove(tmp.c_str());
    return false;
  }
#ifndef _WIN32
  // Durability of the rename itself: fsync the directory after, not just before.
  // A failure here is reported, but the target already holds the complete text.
  {
    int dfd = io.openDir(dir.c_str());
    if (dfd < 0) return false;
    if (io.syncDir(dfd) != 0) { io.closeFd(dfd); return false; }
    io.closeFd(dfd);
  }
#endif
  return true;
}

bool writeAll(const std::string& path, const std::string& text) {
  return writeAllWith(path, text, kStoreIo);
}

// The bands bandWetness can invert and the compounds the store names. Anything
// else used to fall through to wetness 0 (dry) while the log still printed the
// word the user typed.
bool weatherBandOk(const std::string& band) {
  return band.empty() || band == "dry" || band == "overcast" || band == "wet";
}

bool tyreCompoundOk(const std::string& compound) {
  return compound.empty() || compound == "soft" || compound == "hard" || compound == "wet";
}

// Named-field assignment for a track row. Returns false with `why` set on an
// unknown key or a bad number, so a typo in the store is loud.
bool setTrackField(TrackPreset& t, const std::string& key, const std::string& val, std::string& why) {
  if (key == "confidence") {
    t.confidence = val;
    return true;
  }
  if (key == "geo") {
    t.geo = val;
    return true;
  }
  double v = 0;
  if (!presetNumber(val, v)) {
    why = "bad number for " + key + ": " + val;
    return false;
  }
  if (key == "util") t.util = v;
  else if (key == "reserve") t.reserve = v;
  else if (key == "flickUtil") t.flickUtil = v;
  else if (key == "flickStart") t.flickStart = v;
  else if (key == "flickLen") t.flickLen = v;
  else if (key == "apexReserve") t.apexReserve = v;
  else if (key == "apexStart") t.apexStart = v;
  else if (key == "apexLen") t.apexLen = v;
  else if (key == "holdStart") t.holdStart = v;
  else if (key == "holdSpan") t.holdSpan = v;
  else if (key == "trimFrom") t.trimFrom = v;
  else if (key == "trimFull") t.trimFull = v;
  else if (key == "trimBack") t.trimBack = v;
  else if (key == "trimTo") t.trimTo = v;
  else if (key == "trimDepth") t.trimDepth = v;
  else {
    why = "unknown track field " + key;
    return false;
  }
  return true;
}

// One name -> field map, so a resolved value can be read back as well as
// written: `applyTriple` writes through it and the witness check reads through
// it, and the two can never disagree about what a name means.
double* presetField(DrivePreset& p, const std::string& k) {
  if (k == "util") return &p.util;
  if (k == "reserve") return &p.reserve;
  if (k == "flickUtil") return &p.flickUtil;
  if (k == "flickStart") return &p.flickStart;
  if (k == "flickLen") return &p.flickLen;
  if (k == "apexReserve") return &p.apexReserve;
  if (k == "apexStart") return &p.apexStart;
  if (k == "apexLen") return &p.apexLen;
  if (k == "holdStart") return &p.holdStart;
  if (k == "holdSpan") return &p.holdSpan;
  if (k == "trimFrom") return &p.trimFrom;
  if (k == "trimFull") return &p.trimFull;
  if (k == "trimBack") return &p.trimBack;
  if (k == "trimTo") return &p.trimTo;
  if (k == "trimDepth") return &p.trimDepth;
  return nullptr;
}

void applyTriple(DrivePreset& p, const std::map<std::string, double>& v) {
  for (const auto& kv : v) {
    if (double* f = presetField(p, kv.first)) *f = kv.second;
  }
}

// The values a measured marker records, in the order they are printed: every
// field the resolved preset hands the planner, so retuning a constant or a
// weather/tyre multiplier invalidates the row instead of slipping past a
// window-only witness.
const char* const kWitnessFields[] = {"util",      "reserve",  "flickUtil", "flickStart",
                                     "flickLen",   "apexReserve", "apexStart", "apexLen",
                                     "holdStart",  "holdSpan", "trimFrom",   "trimFull",
                                     "trimBack",   "trimTo",    "trimDepth"};

// Applied after the triple, before a marker is compared against it, so a
// witness records the numbers the plan actually gets rather than pre-clamp ones
// a fresh resolve would never reproduce.
void clampPreset(DrivePreset& p) {
  p.util = std::min(1.0, std::max(0.5, p.util));
  p.reserve = std::max(0.0, p.reserve);
  p.flickUtil = std::min(1.0, std::max(p.util, p.flickUtil));
  p.trimDepth = std::max(0.0, p.trimDepth);
}

// The `triple` row a drive just earned: `confidence=measured`, pinning nothing
// (the witness records what was resolved, so the row overrides nothing and yet
// goes stale the moment a value it depends on moves) except the cut, when the
// run was told to drive a different one. Built from the preset through
// `presetField`, so a name here cannot drift from what the resolver reads and
// nobody hand-copies field names and values out of the log.
std::string measuredTripleRow(const DrivePreset& p, bool pinReserve) {
  std::string row = "triple " + p.track + "/" + p.weather + "/" + p.tyre;
  if (!p.geo.empty()) row += " geo=" + p.geo;
  row += " confidence=measured";
  if (pinReserve) row += " reserve=" + fmt("%g", std::max(0.0, p.reserve));
  DrivePreset fields = p;
  for (const char* f : kWitnessFields)
    row += " witness." + std::string(f) + "=" + fmt("%g", *presetField(fields, f));
  return row;
}

// The store text a save produces: the row replaces the one already standing for
// this (track, weather, tyre), or joins the block of measured rows. Every other
// line is kept byte for byte, so a save cannot rewrite a derived row, drop a
// comment or reorder the file.
std::string tripleStoreText(const std::string& prev, const std::string& key,
                            const std::string& row, bool& replaced) {
  std::vector<std::string> lines;
  {
    std::istringstream in(prev);
    std::string line;
    while (std::getline(in, line)) lines.push_back(line);
  }
  int lastTriple = -1, firstRow = -1, existing = -1;
  for (int i = 0; i < static_cast<int>(lines.size()); i++) {
    const auto first = lines[i].find_first_not_of(" \t");
    if (first == std::string::npos || lines[i][first] == '#') continue;
    std::istringstream is(lines[i]);
    std::string kind, name;
    is >> kind >> name;
    if (kind == "triple") {
      lastTriple = i;
      if (name == key) existing = i;
    } else if (firstRow < 0 && (kind == "track" || kind == "weather" || kind == "tyre")) {
      firstRow = i;
    }
  }
  replaced = existing >= 0;
  if (replaced) lines[existing] = row;
  else if (lastTriple >= 0) lines.insert(lines.begin() + lastTriple + 1, row);
  else if (firstRow >= 0) lines.insert(lines.begin() + firstRow, row);
  else lines.push_back(row);
  std::string out;
  for (size_t i = 0; i < lines.size(); i++) {
    if (i) out += "\n";
    out += lines[i];
  }
  if (prev.empty() || prev.back() == '\n') out += "\n";
  return out;
}

// The words `confidence` may carry. It is not decorative: on a track row
// `derived` is what switches the fixture-provenance gate on, and on a marker it
// is what the drive is trusted as. A typo (`confidence=derive`) used to load,
// pass every check, and disable the gate it names, so the parser rejects it
// with its line number like an unknown field.
bool confidenceWord(const std::string& w) {
  return w == "measured" || w == "derived" || w == "fallback";
}

// One key, one row. A second `triple` for the same combination used to be kept
// as a silent duplicate -- the first one won, so pasting a re-measurement over
// an existing marker left the stale numbers in force. Reject it instead, naming
// the row it collides with, so a paste either replaces that row or fails here.
void addTriple(PresetStore& s, const TriplePreset& tri, const std::string& path, int ln) {
  for (const auto& t : s.triples) {
    if (t.track != tri.track || t.weather != tri.weather || t.tyre != tri.tyre) continue;
    std::string where = tri.track + "/" + tri.weather + "/" + tri.tyre;
    if (t.line > 0) where += " (already defined at line " + std::to_string(t.line) + ")";
    throw std::runtime_error(path + ":" + std::to_string(ln) + ": duplicate triple " + where);
  }
  s.triples.push_back(tri);
}

// A triple overrides the layers below it, so every part of its key has to
// exist: the circuit's own row, and the game's weather band and tyre compound.
// A key that names none of them does not resolve to what it claims -- it lands
// on the fallback row and still reports the marker's confidence, so a typo
// (`palmgrve-kart/dry/soft`) would record a measurement of a circuit nobody
// drove. Checked once the whole file is read, so a triple may sit above the
// track row it belongs to.
void validateTripleKeys(const PresetStore& s, const std::string& path) {
  for (const auto& t : s.triples) {
    bool trackSeen = false, weatherSeen = false, tyreSeen = false;
    for (const auto& r : s.tracks)
      if (r.id == t.track) trackSeen = true;
    for (const auto& w : s.weather)
      if (w.name == t.weather) weatherSeen = true;
    for (const auto& y : s.tyres)
      if (y.compound == t.tyre) tyreSeen = true;
    std::string why;
    if (!trackSeen)
      why = "no track row for " + t.track +
            " -- a triple overrides its circuit's row, so it cannot name one the store has no row for";
    else if (!weatherSeen)
      why = "unknown weather band " + t.weather + " (dry | overcast | wet)";
    else if (!tyreSeen)
      why = "unknown compound " + t.tyre + " (soft | hard | wet)";
    if (why.empty()) continue;
    throw std::runtime_error(path + ":" + std::to_string(t.line) + ": triple " + t.track + "/" +
                             t.weather + "/" + t.tyre + ": " + why);
  }
}

// Loads `path`, starting from the compiled rows. A missing or empty path is the
// shipped default, described in `source`; a malformed file throws with its line
// number rather than silently dropping a row.
PresetStore loadPresetStore(const std::string& path, std::string& source) {
  PresetStore s;
  s.path = path;
  s.tracks = kMeasuredTracks;
  for (const auto& w : kWeatherPresets) s.weather.push_back(w);
  for (const auto& t : kTyrePresets) s.tyres.push_back(t);
  if (path.empty()) {
    source = "compiled defaults";
    return s;
  }
  std::ifstream f(path);
  if (!f) {
    source = "no preset file at " + path + ", compiled defaults";
    return s;
  }
  source = path;
  std::string line;
  int ln = 0;
  while (std::getline(f, line)) {
    ln++;
    const auto hash = line.find('#');
    if (hash != std::string::npos) line.erase(hash);
    std::istringstream is(line);
    std::string kind, id;
    if (!(is >> kind)) continue;
    if (!(is >> id)) continue;
    std::vector<std::pair<std::string, std::string>> fields;
    std::string tok;
    while (is >> tok) {
      const auto eq = tok.find('=');
      if (eq == std::string::npos) throw std::runtime_error(path + ":" + std::to_string(ln) + ": expected key=value, got " + tok);
      fields.emplace_back(tok.substr(0, eq), tok.substr(eq + 1));
    }
    if (kind == "track") {
      TrackPreset row = fallbackTrack();
      row.id = id;
      for (const auto& kv : fields) {
        std::string why;
        if (!setTrackField(row, kv.first, kv.second, why)) throw std::runtime_error(path + ":" + std::to_string(ln) + ": " + why);
      }
      if (!confidenceWord(row.confidence))
        throw std::runtime_error(path + ":" + std::to_string(ln) + ": unknown confidence " +
                                 row.confidence + " (measured | derived | fallback)");
      bool replaced = false;
      for (auto& t : s.tracks) {
        if (t.id == row.id) {
          t = row;
          replaced = true;
        }
      }
      if (!replaced) s.tracks.push_back(row);
    } else if (kind == "weather" || kind == "tyre") {
      double utilMul = 1.0, reserveAdd = 0.0, flickMul = 1.0;
      for (const auto& kv : fields) {
        double v = 0;
        if (!presetNumber(kv.second, v)) throw std::runtime_error(path + ":" + std::to_string(ln) + ": bad number " + kv.second);
        if (kv.first == "utilMul") utilMul = v;
        else if (kv.first == "reserveAdd") reserveAdd = v;
        else if (kv.first == "flickMul") flickMul = v;
        else throw std::runtime_error(path + ":" + std::to_string(ln) + ": unknown field " + kv.first);
      }
      if (kind == "weather") {
        bool seen = false;
        for (auto& w : s.weather) {
          if (id == w.name) {
            w.utilMul = utilMul;
            w.reserveAdd = reserveAdd;
            w.flickMul = flickMul;
            seen = true;
          }
        }
        if (!seen) throw std::runtime_error(path + ":" + std::to_string(ln) + ": unknown weather band " + id + " (dry | overcast | wet)");
      } else {
        bool seen = false;
        for (auto& t : s.tyres) {
          if (id == t.compound) {
            t.utilMul = utilMul;
            t.reserveAdd = reserveAdd;
            t.flickMul = flickMul;
            seen = true;
          }
        }
        if (!seen) throw std::runtime_error(path + ":" + std::to_string(ln) + ": unknown compound " + id + " (soft | hard | wet)");
      }
    } else if (kind == "triple") {
      const auto a = id.find('/');
      const auto b = a == std::string::npos ? std::string::npos : id.find('/', a + 1);
      if (a == std::string::npos || b == std::string::npos)
        throw std::runtime_error(path + ":" + std::to_string(ln) + ": triple key must be track/weather/tyre, got " + id);
      TriplePreset tri;
      tri.track = id.substr(0, a);
      tri.weather = id.substr(a + 1, b - a - 1);
      tri.tyre = id.substr(b + 1);
      for (const auto& kv : fields) {
        if (kv.first == "confidence") {
          tri.confidence = kv.second;
          continue;
        }
        if (kv.first == "geo") {
          tri.geo = kv.second;
          continue;
        }
        double v = 0;
        if (!presetNumber(kv.second, v)) throw std::runtime_error(path + ":" + std::to_string(ln) + ": bad number " + kv.second);
        // witness.<field>: recorded for the staleness check, never applied.
        if (kv.first.rfind("witness.", 0) == 0) {
          const std::string field = kv.first.substr(8);
          DrivePreset probe;
          if (!presetField(probe, field))
            throw std::runtime_error(path + ":" + std::to_string(ln) + ": unknown witness field " + field);
          tri.recorded[field] = v;
          continue;
        }
        // A pin the resolver has no field for would be dropped by applyTriple,
        // leaving a marker that is trusted as measured while the number it
        // names never reaches the plan.
        DrivePreset probe;
        if (!presetField(probe, kv.first))
          throw std::runtime_error(path + ":" + std::to_string(ln) + ": unknown preset field " +
                                   kv.first);
        tri.values[kv.first] = v;
      }
      if (!confidenceWord(tri.confidence))
        throw std::runtime_error(path + ":" + std::to_string(ln) + ": unknown confidence " +
                                 tri.confidence + " (measured | derived | fallback)");
      tri.line = ln;
      addTriple(s, tri, path, ln);
    } else {
      throw std::runtime_error(path + ":" + std::to_string(ln) + ": unknown row type " + kind);
    }
  }
  validateTripleKeys(s, path);
  return s;
}

const TriplePreset* tripleFor(const PresetStore& s, const std::string& track, const std::string& weather,
                              const std::string& tyre) {
  for (const auto& t : s.triples) {
    if (t.track == track && t.weather == weather && t.tyre == tyre) return &t;
  }
  return nullptr;
}

// The sentence above the row `drive` prints: whether it is a new marker or a
// replacement. A store that already holds this key names that row so the paste
// can go over it; without a name the paste leaves the old row (and, now, the
// loader rejects the duplicate) instead of quietly ignoring the measurement.
std::string measuredTripleNote(const PresetStore& store, const DrivePreset& p,
                               const std::string& path, double lapTime) {
  const std::string where = path.empty() ? "presets/presets.txt" : path;
  std::string note = "measured triple for " + p.track + "/" + p.weather + "/" + p.tyre + " in " +
                     fmt("%.3f", lapTime) + " s -- ";
  const TriplePreset* prior = tripleFor(store, p.track, p.weather, p.tyre);
  if (!prior) return note + "paste into " + where + ":";
  if (prior->line > 0)
    return note + "replace the existing row at " + where + ":" + std::to_string(prior->line) +
           " (a second row for the same key is rejected):";
  return note + "replace the existing row (a second row for the same key is rejected):";
}

// Why `drive` must not print a paste for a circuit, or empty when it may: a
// triple overrides its circuit's own row, so one the store has no row for is
// rejected by the loader (validateTripleKeys) and pasting it would fail on the
// user's next command. Nothing offline writes that row for such a circuit:
// `survey` only rows up circuits in the fixture, so the fix it names is by hand.
std::string tripleRowRefusal(const PresetStore& store, const std::string& trackId) {
  for (const auto& r : store.tracks)
    if (r.id == trackId) return std::string();
  return "the store has no track row for " + trackId +
         " -- a triple overrides its circuit's row and the loader rejects one without it; "
         "drive records triples only, so write a `track " + trackId +
         "` row by hand (survey writes rows only for circuits in test/fixture/tracks.bin)";
}

DrivePreset resolvePreset(const PresetStore& store, const std::string& trackId, double wetness,
                          const std::string& compound, bool quiet = false) {
  DrivePreset p;
  p.track = trackId;
  p.weather = weatherBand(wetness);
  p.tyre = compound;
  const TrackPreset* row = nullptr;
  bool trackSeen = false;
  for (const auto& t : store.tracks) {
    if (trackId == t.id) {
      row = &t;
      trackSeen = true;
    }
  }
  const TrackPreset fb = fallbackTrack();
  if (!row) row = &fb;
  p.util = row->util;
  p.reserve = row->reserve;
  p.flickUtil = row->flickUtil;
  p.flickStart = row->flickStart;
  p.flickLen = row->flickLen;
  p.apexReserve = row->apexReserve;
  p.apexStart = row->apexStart;
  p.apexLen = row->apexLen;
  p.holdStart = row->holdStart;
  p.holdSpan = row->holdSpan;
  p.trimFrom = row->trimFrom;
  p.trimFull = row->trimFull;
  p.trimBack = row->trimBack;
  p.trimTo = row->trimTo;
  p.trimDepth = row->trimDepth;
  p.source = trackSeen ? row->confidence : "fallback";
  p.geo = trackSeen ? row->geo : std::string();
  bool weatherSeen = false, tyreSeen = false;
  for (const auto& w : store.weather) {
    if (p.weather == w.name) {
      p.util *= w.utilMul;
      p.reserve += w.reserveAdd;
      p.flickUtil *= w.flickMul;
      weatherSeen = true;
    }
  }
  for (const auto& t : store.tyres) {
    if (compound == t.compound) {
      p.util *= t.utilMul;
      p.reserve += t.reserveAdd;
      p.flickUtil *= t.flickMul;
      tyreSeen = true;
    }
  }
  if (const TriplePreset* tri = tripleFor(store, p.track, p.weather, p.tyre)) {
    applyTriple(p, tri->values);
    p.source = tri->confidence;
    if (!tri->geo.empty()) p.geo = tri->geo;
    clampPreset(p);
    // The marker says this combination was driven. Check that it still
    // describes what is about to be driven: a witness that no longer matches
    // means a survey -- or a retuned LATERAL_UTIL or weather/tyre multiplier --
    // moved a value under a measurement nobody repeated.
    std::string was, now;
    for (const auto& kv : tri->recorded) {
      const double* cur = presetField(p, kv.first);
      if (!cur || std::fabs(*cur - kv.second) < 1e-9) continue;
      if (!was.empty()) {
        was += " ";
        now += " ";
      }
      was += kv.first + "=" + fmt("%g", kv.second);
      now += kv.first + "=" + fmt("%g", *cur);
    }
    if (!was.empty())
      p.witnessNote = tri->confidence + " marker for " + p.track + "/" + p.weather + "/" + p.tyre +
                      " was recorded on " + was + " but resolves " + now +
                      " -- the preset moved, so the marker no longer vouches for it";
    if (!quiet && !p.witnessNote.empty())
      std::printf("  WARNING preset: %s\n", p.witnessNote.c_str());
  }
  // An unlisted circuit, weather or compound keeps the documented fallback: a
  // preset that silently falls off a table would be worse than one that says
  // which value it used.
  if (!quiet) {
    if (!trackSeen)
      std::printf("  preset: no measured row for track %s, using the fallback (util %.2f, reserve %.2f m)\n",
                  trackId.c_str(), fb.util, fb.reserve);
    if (!weatherSeen)
      std::printf("  preset: no row for weather %s, using the fallback\n", p.weather.c_str());
    if (!tyreSeen)
      std::printf("  preset: no row for tyre %s, using the fallback grip only\n", compound.c_str());
  }
  clampPreset(p);
  return p;
}

// A measured triple pins nothing, so its witness is the only evidence the
// combination was driven at that window. Re-resolve every marker against
// `store` as it stands now (`survey` passes the file it just wrote) and report
// the ones that no longer match, so the caller fails on a stale one rather than
// on the next lap. Returns how many markers went stale.
int reportStaleWitnesses(const PresetStore& store, const char* prefix,
                         std::vector<std::string>* collected = nullptr) {
  int stale = 0;
  for (const auto& t : store.triples) {
    const DrivePreset p = resolvePreset(store, t.track, bandWetness(t.weather), t.tyre, true);
    if (p.witnessNote.empty()) continue;
    stale++;
    const std::string msg = std::string(prefix) + "STALE witness: " + p.witnessNote;
    std::printf("%s\n", msg.c_str());
    if (collected) collected->push_back(msg);
  }
  return stale;
}

// Why a derived row no longer describes the fixture, or empty when it does.
// A derived window is geometry: only `survey` can refresh it, and only from the
// tracks.bin that is about to be driven. Without this, regenerating the fixture
// leaves every row silently pointing at old metres.
std::string derivedGeometryNote(const TrackPreset& row, const std::vector<r2w::TrackFixture>& fx) {
  if (row.confidence != "derived") return {};
  const r2w::TrackFixture* f = nullptr;
  for (const auto& c : fx)
    if (c.track.id == row.id) f = &c;
  if (!f) return "track " + row.id + ": derived row, but the fixture has no such circuit";
  if (row.geo.empty())
    return "track " + row.id + ": derived row has no geo= marker (predates fixture provenance)";
  if (row.geo != f->digest)
    return "track " + row.id + ": derived from fixture " + row.geo + ", but this fixture is " +
           f->digest;
  return {};
}

// Why a measured triple no longer describes the fixture it was measured on, or
// empty when it does. A triple with a geo= marker carries its own fixture
// provenance (the track it was measured on may have been re-surveyed since);
// one without a marker has no fixture-level check and is not flagged here.
std::string tripleGeometryNote(const TriplePreset& tri, const std::vector<r2w::TrackFixture>& fx) {
  if (tri.geo.empty()) return {};
  const r2w::TrackFixture* f = nullptr;
  for (const auto& c : fx)
    if (c.track.id == tri.track) f = &c;
  if (!f) return "triple " + tri.track + "/" + tri.weather + "/" + tri.tyre +
                 ": measured on fixture, but the fixture has no such circuit";
  if (tri.geo != f->digest)
    return "triple " + tri.track + "/" + tri.weather + "/" + tri.tyre +
           ": measured on fixture " + tri.geo + ", but this fixture is " + f->digest;
  return {};
}

// Reports every derived row that outlives its tracks.bin (or has no record of
// which one it came from). Returns how many are stale.
int reportStaleGeometry(const PresetStore& store, const std::vector<r2w::TrackFixture>& fx,
                        const char* prefix, std::vector<std::string>* collected = nullptr) {
  int stale = 0;
  for (const auto& row : store.tracks) {
    const std::string why = derivedGeometryNote(row, fx);
    if (why.empty()) continue;
    stale++;
    const std::string msg = std::string(prefix) + "STALE geometry: " + why +
                            " -- re-run survey to derive it from this fixture";
    std::printf("%s\n", msg.c_str());
    if (collected) collected->push_back(msg);
  }
  return stale;
}

// Reports every measured triple whose geo= marker no longer names the fixture
// it was measured against. Returns how many are stale.
int reportStaleTripleGeometry(const PresetStore& store, const std::vector<r2w::TrackFixture>& fx,
                              const char* prefix, std::vector<std::string>* collected = nullptr) {
  int stale = 0;
  for (const auto& tri : store.triples) {
    const std::string why = tripleGeometryNote(tri, fx);
    if (why.empty()) continue;
    stale++;
    const std::string msg = std::string(prefix) + "STALE geometry: " + why +
                            " -- re-measure on this fixture (drive) and refresh geo=";
    std::printf("%s\n", msg.c_str());
    if (collected) collected->push_back(msg);
  }
  return stale;
}

// Re-resolve every marker in the store `survey` just wrote (or is diffing
// against) so a value this run moved fails here, not on the next lap. Returns
// an error message when the store cannot be read back.
std::string surveyStaleReport(const std::string& out, const std::vector<r2w::TrackFixture>& fx,
                              int& count, std::vector<std::string>& msgs) {
  if (out.empty() || !std::filesystem::exists(out)) return {};
  try {
    std::string src;
    const PresetStore written = loadPresetStore(out, src);
    count = reportStaleWitnesses(written, "survey: ", &msgs);
    count += reportStaleGeometry(written, fx, "survey: ", &msgs);
    count += reportStaleTripleGeometry(written, fx, "survey: ", &msgs);
  } catch (const std::exception& e) {
    return e.what();
  }
  return {};
}

// The provenance check shared by the live drive and its offline --plan. A
// triple with a matching marker is not the whole story: the derived row under
// it can still come from a different fixture (a re-run survey rewrites the row
// long after the measurement), so both layers are checked and the first stale
// one says which of the two commands can refresh it.
enum class GeometryLayer { none, triple, derived };

struct GeometryCheck {
  std::string why;                                 // empty when both layers match
  GeometryLayer layer = GeometryLayer::none;
};

const char* geometryLayerName(GeometryLayer l) {
  switch (l) {
    case GeometryLayer::triple: return "triple";
    case GeometryLayer::derived: return "derived";
    default: return "none";
  }
}

GeometryCheck presetGeometryCheck(const PresetStore& store, const DrivePreset& preset,
                                  const std::vector<r2w::TrackFixture>& fx) {
  const TriplePreset* tri = tripleFor(store, preset.track, preset.weather, preset.tyre);
  if (tri && !tri->geo.empty()) {
    const std::string why = tripleGeometryNote(*tri, fx);
    if (!why.empty()) return {why, GeometryLayer::triple};
  }
  for (const auto& row : store.tracks) {
    if (row.id != preset.track) continue;
    const std::string why = derivedGeometryNote(row, fx);
    if (!why.empty()) return {why, GeometryLayer::derived};
    break;
  }
  return {};
}

// Each layer has one owner, so the fix names the command that can refresh it.
std::string geometryFix(GeometryLayer layer, const std::string& fixture) {
  switch (layer) {
    case GeometryLayer::triple:
      return " -- re-measure with drive on " + fixture + " and refresh geo=";
    case GeometryLayer::derived:
      return " -- re-run survey against " + fixture + " before driving";
    default:
      return {};
  }
}

// Rows the loader accepts but the resolver would not use as written. Loading
// checks that a row parses; this checks that it means something: a util
// outside [0.5, 1], a flickUtil under its own util, or a negative reserve is
// silently rewritten by clampPreset, and a window with one edge set covers
// nothing at all. `survey` writes rows that pass, so a hit means the row was
// edited by hand (or predates a clamp) while still calling itself measured or
// derived. `presets` fails on one, so a store cannot keep vouching for numbers
// the follower never sees.
std::vector<std::string> presetLint(const PresetStore& store) {
  std::vector<std::string> out;
  for (const auto& t : store.tracks) {
    const std::string at = "track " + t.id + ": ";
    const double util = std::min(1.0, std::max(0.5, t.util)); // what the follower runs
    if (t.util != util)
      out.push_back(at + "util " + fmt("%g", t.util) + " is outside [0.5, 1] -- clamped to " +
                    fmt("%g", util));
    if (t.reserve < 0)
      out.push_back(at + "reserve " + fmt("%g", t.reserve) + " is negative -- clamped to 0");
    if (t.flickUtil > 1.0 || t.flickUtil < util)
      out.push_back(at + "flickUtil " + fmt("%g", t.flickUtil) + " is outside [" +
                    fmt("%g", util) + ", 1] -- clamped into it");
    if (t.trimDepth < 0)
      out.push_back(at + "trimDepth " + fmt("%g", t.trimDepth) + " is negative -- clamped to 0");
    if ((t.flickStart > 0) != (t.flickLen > 0))
      out.push_back(at + "flick window needs both flickStart and flickLen above 0 (start " +
                    fmt("%g", t.flickStart) + ", len " + fmt("%g", t.flickLen) + ")");
    if ((t.apexStart > 0) != (t.apexLen > 0))
      out.push_back(at + "apex window needs both apexStart and apexLen above 0 (start " +
                    fmt("%g", t.apexStart) + ", len " + fmt("%g", t.apexLen) + ")");
    if (t.apexReserve > 0 && t.apexLen <= 0)
      out.push_back(at + "apexReserve " + fmt("%g", t.apexReserve) +
                    " has no apex window to act in");
    if (t.holdStart > 0 && t.holdSpan <= 0)
      out.push_back(at + "holdStart " + fmt("%g", t.holdStart) + " has no holdSpan");
    if (!(t.trimFrom <= t.trimFull && t.trimFull <= t.trimBack && t.trimBack <= t.trimTo))
      out.push_back(at + "trim ramp is out of order (trimFrom " + fmt("%g", t.trimFrom) +
                    ", trimFull " + fmt("%g", t.trimFull) + ", trimBack " + fmt("%g", t.trimBack) +
                    ", trimTo " + fmt("%g", t.trimTo) + ")");
  }
  // A marker's pins go through the same clamp, so a filter over the resolved
  // preset catches every field without naming each rule twice.
  for (const auto& tri : store.triples) {
    DrivePreset p = resolvePreset(store, tri.track, bandWetness(tri.weather), tri.tyre, true);
    applyTriple(p, tri.values);
    DrivePreset clamped = p;
    clampPreset(clamped);
    for (const char* f : kWitnessFields) {
      const double said = *presetField(p, f), used = *presetField(clamped, f);
      if (std::fabs(said - used) < 1e-12) continue;
      out.push_back("triple " + tri.track + "/" + tri.weather + "/" + tri.tyre + " (line " +
                    std::to_string(tri.line) + "): " + f + "=" + fmt("%g", said) +
                    " would be clamped to " + fmt("%g", used));
    }
  }
  return out;
}

double medianOf(std::vector<double> a) {
  if (a.empty()) return 0;
  std::sort(a.begin(), a.end());
  return a[a.size() / 2];
}

std::string fmt(const char* spec, double v) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), spec, v);
  return buf;
}

// Shared by `survey`, `drive` and the selftest; defined with the survey below.
struct FlickBind {
  double peak = 0;  // m/s over the uniform cap's corner limit at its best node
  double at = 0;    // line metres of that node
  bool binds = false;
};

// Above the solves' numerical noise and well below a real flick's gain.
constexpr double kFlickBindGain = 0.10;

FlickBind measureFlickBind(const std::vector<double>& kappa, const std::vector<double>& v, int n,
                           double ds, double from, double to, double grip, double util,
                           double flickUtil, double maxSteerDeg, double topSpeed, double topMul);

// Defined with the replay below; the selftest covers the tight-node count.
// One `selftest` line. The save-path cases are built next to
// saveMeasuredTriple, where they can call it directly, and printed by
// cmdSelftest's single formatter so every check reads the same.
struct SelftestCase {
  bool ok = false;
  std::string what, detail;
};

bool selftestPathMargin(std::string& detail);
std::vector<SelftestCase> selftestSaveTriple();
std::vector<SelftestCase> selftestStoreFaults();
std::vector<SelftestCase> selftestSurveyDiffCrlf();

// ---------------------------------------------------------------- selftest
int cmdSelftest(r2w::JsonSink* sink = nullptr) {
  const bool jsonMode = sink && sink->on();
  int failures = 0;
  auto check = [&](bool ok, const std::string& what, const std::string& detail) {
    (jsonMode ? std::cerr : std::cout) << (ok ? "  ok   " : "  FAIL ") << what;
    if (!detail.empty()) (jsonMode ? std::cerr : std::cout) << "  (" << detail << ")";
    (jsonMode ? std::cerr : std::cout) << "\n";
    if (!ok) failures++;
  };

  // A 20 m circle sampled CCW: centreline, curvature sign and corridor.
  const int N = 512;
  const double R = 20.0;
  r2w::Track t;
  t.id = "circle";
  t.n = N;
  t.x.resize(N);
  t.y.resize(N);
  t.width.assign(N, 10.0);
  t.kappa.assign(N, 1.0 / R);
  for (int i = 0; i < N; i++) {
    const double a = 2 * 3.14159265358979323846 * i / N;
    t.x[i] = R * std::cos(a);
    t.y[i] = R * std::sin(a);
  }
  const r2w::LinePrepared g = r2w::prepare(t);
  check(std::fabs(g.hi[0] - 4.45) < 1e-12, "prepare: inside limit is min(width/2-clear, 0.7/k)", fmt("%.6f", g.hi[0]));

  {
    // A reserve wider than the corridor used to push the inside limit past the
    // centreline, and optimizeLine then threw "zero offset failed feasibility"
    // (drive --plan --reserve 1.0 hit it). insideReserveRoom() is the per-node
    // allowance and prepare() clips to it, so the centreline stays feasible
    // however wide the request is.
    const std::vector<double> room = r2w::insideReserveRoom(t, CLEARANCE);
    check(std::fabs(room[0] - 4.43) < 1e-12,
          "insideReserveRoom: inside limit less the 2 cm centreline gap", fmt("%.6f", room[0]));
    const std::vector<double> huge(N, 50.0);
    const r2w::LinePrepared tight = r2w::prepare(t, CLEARANCE, &huge);
    check(tight.hi[0] >= 0 && tight.lo[0] <= 0,
          "prepare: an over-wide reserve keeps the centreline inside the corridor",
          "hi " + fmt("%.3f", tight.hi[0]) + " lo " + fmt("%.3f", tight.lo[0]));
    bool solvedTight = true;
    try {
      const r2w::Line l = r2w::optimizeLine(t, [](const r2w::Line&) { return 0.0; }, CLEARANCE,
                                            {{12.0, 1}}, {}, &huge);
      solvedTight = r2w::lineAudit(l).inside;
    } catch (const std::exception&) {
      solvedTight = false;
    }
    check(solvedTight, "optimizeLine: an over-wide reserve solves instead of throwing", "");
  }

  const r2w::Line centre = r2w::centreLine(t);
  const double circ = 2 * 3.14159265358979323846 * R;
  check(std::fabs(centre.length - circ) < 0.02, "centreLine length", fmt("%.4f", centre.length));
  check(std::fabs(centre.ds - centre.length / N) < 1e-12, "centreLine uniform spacing", "");

  const std::vector<double> k = r2w::curvature(centre.x, centre.y);
  double kerr = 0;
  for (double v : k) kerr = std::max(kerr, std::fabs(v - 1.0 / R));
  check(kerr < 5e-4, "curvature sign/magnitude on CCW circle", fmt("%.2e", kerr));

  const std::vector<double> zero(16, 0.0);
  const std::vector<double> M = r2w::secondDerivs(zero);
  bool allZero = true;
  for (double v : M) allZero = allZero && std::fabs(v) < 1e-15;
  check(allZero, "periodic spline of a constant offset is constant", "");
  check(std::fabs(r2w::splineAt(zero, M, 3.25)) < 1e-15, "splineAt on zero controls", "");

  // Formula-a on a 20 m circle is top-speed limited: vLat = min(2.09/0.05,
  // sqrt(24/0.05)) = 21.9, capped by top 14.6.
  r2w::Car car;
  car.topSpeed = 14.6;
  car.launchAccel = 6.36;
  car.brakeDecel = 8.37;
  car.maxSteerDeg = 120;
  car.latGrip = 24;
  r2w::Line c2 = centre;
  c2.kappa = k;
  c2.hasKappa = true;
  const r2w::Profile p = r2w::solveLap(c2, car, r2w::Surface{});
  check(std::fabs(p.v[0] - 14.6) < 1e-9, "solveLap circle top speed", fmt("%.6f", p.v[0]));
  check(p.stats.maxVKappaOverG <= 1.0 + 1e-9, "solveLap stays inside grip", fmt("%.6f", p.stats.maxVKappaOverG));
  // Numeric golden value from re/rare2win/sim/lap.mjs on the same 20 m circle;
  // guards the port against silent numerical drift in the solver.
  check(std::fabs(p.time - 7.314269378148897) < 1e-4, "solveLap circle golden lap time (JS reference)",
        fmt("%.9f", p.time));
  {
    // Per-node utilisation: one node solved at full grip runs above the same
    // lap solved at the cap everywhere (that is the flick window's job), while
    // its neighbours stay capped. A tight circle so the corner limit, not the
    // top speed, is what binds.
    r2w::Line tight = c2;
    tight.kappa.assign(N, 0.15);  // grip binds before the steering-rate limit
    r2w::SolveOpts capOpt;
    capOpt.latUtil = 0.85;
    const r2w::Profile capped = r2w::solveLap(tight, car, r2w::Surface{}, capOpt);
    std::vector<double> mask(N, 0.85);
    mask[0] = 1.0;
    r2w::SolveOpts maskOpt;
    maskOpt.latUtilNodes = &mask;
    const r2w::Profile freed = r2w::solveLap(tight, car, r2w::Surface{}, maskOpt);
    check(freed.v[0] > capped.v[0] + 1e-9, "per-node utilisation lifts only its node",
          fmt("%.4f", freed.v[0]) + " vs " + fmt("%.4f", capped.v[0]));
  }

  const auto b1 = r2w::scheduleBoost(p.v, c2.seg, 5, 20, 14.6);
  const auto b2 = r2w::scheduleBoost(p.v, c2.seg, 5, 20, 14.6);
  check(b1 == b2, "scheduleBoost deterministic", "");
  bool some = false;
  for (auto v : b1) some = some || v;
  check(some, "scheduleBoost fires on a flat-out circle", "");

  const r2w::LineAudit audit = r2w::lineAudit(centre);
  check(audit.inside && audit.maxOffsetFrac == 0, "lineAudit on the centreline", "");

  {
    // The preset store, on the compiled defaults: every (track, weather, tyre)
    // key resolves to the numbers this build ships with, and the layer that
    // supplied them is visible rather than assumed.
    std::string why;
    const PresetStore store = loadPresetStore("", why);
    const DrivePreset ph = resolvePreset(store, "pebble-hill-kart", 0.0, "soft", true);
    check(std::fabs(ph.util - 0.85) < 1e-12 && std::fabs(ph.reserve - 0.15) < 1e-12,
          "preset: pebble-hill dry soft resolves the measured row",
          fmt("%.2f", ph.util) + " / " + fmt("%.2f", ph.reserve));
    check(std::fabs(ph.flickStart - 145.5) < 1e-12 && std::fabs(ph.apexStart - 144.0) < 1e-12 &&
              std::fabs(ph.holdStart - 136.0) < 1e-12 && std::fabs(ph.trimDepth - 0.03) < 1e-12,
          "preset: flick, apex, hold and trim travel with the row", "");
    check(ph.source == "measured", "preset: a measured row reports its confidence", ph.source);
    const DrivePreset wet = resolvePreset(store, "pebble-hill-kart", 0.8, "wet", true);
    check(wet.util < ph.util && wet.reserve > ph.reserve,
          "preset: weather and compound compose onto the track row",
          fmt("%.4f", wet.util) + " / " + fmt("%.3f", wet.reserve));
    const DrivePreset unknown = resolvePreset(store, "no-such-circuit", 0.0, "soft", true);
    check(std::fabs(unknown.util - LATERAL_UTIL) < 1e-12 && unknown.apexLen == 0 &&
              unknown.source == "fallback",
          "preset: an unlisted circuit falls back to the global row", unknown.source);
  }

  {
    // A measured triple that pins nothing records the values its drive saw as
    // a witness. It must be trusted while those values are unchanged and
    // flagged the moment anything it depends on moves, never reported as
    // measured either way.
    std::string e;
    const PresetStore s = loadPresetStore("", e);
    const DrivePreset plain = resolvePreset(s, "pebble-hill-kart", 0.0, "soft", true);
    PresetStore witnessed = s;
    TriplePreset tri;
    tri.track = "pebble-hill-kart";
    tri.weather = "dry";
    tri.tyre = "soft";
    tri.recorded["flickStart"] = plain.flickStart;
    tri.recorded["flickLen"] = plain.flickLen;
    tri.recorded["util"] = plain.util;
    witnessed.triples.push_back(tri);
    const DrivePreset match = resolvePreset(witnessed, "pebble-hill-kart", 0.0, "soft", true);
    check(match.witnessNote.empty() && match.source == "measured",
          "witness: a marker that matches the resolved preset is trusted", match.witnessNote);
    witnessed.triples.back().recorded["flickLen"] = plain.flickLen + 0.1;
    const DrivePreset moved = resolvePreset(witnessed, "pebble-hill-kart", 0.0, "soft", true);
    check(moved.witnessNote.find("resolves") != std::string::npos,
          "witness: a marker whose window moved is flagged", moved.witnessNote);
    // The window is not the whole preset: a marker has to go stale when a
    // field outside it moves, or a retuned LATERAL_UTIL (or a weather/tyre
    // multiplier) would slip past the check that is meant to catch it.
    witnessed.triples.back().recorded["flickLen"] = plain.flickLen;
    for (auto& row : witnessed.tracks) {
      if (row.id == "pebble-hill-kart") row.util += 0.01;
    }
    const DrivePreset retuned = resolvePreset(witnessed, "pebble-hill-kart", 0.0, "soft", true);
    check(retuned.witnessNote.find("util=") != std::string::npos &&
              retuned.witnessNote.find("flickLen=") == std::string::npos,
          "witness: a marker locks the non-window fields it recorded too", retuned.witnessNote);
  }

  {
    // `drive` prints the row for the preset it actually drove. Generated that
    // way it must record every field the resolver can read -- a missing one is
    // a hole a later retune walks through -- and pin nothing unless the cut
    // itself was overridden.
    DrivePreset driven;
    driven.track = "palmgrove-kart";
    driven.weather = "dry";
    driven.tyre = "soft";
    driven.util = 0.87;
    driven.reserve = 0.21;
    driven.flickUtil = 0.97;
    driven.flickStart = 96.6;
    driven.flickLen = 8.4;
    driven.trimDepth = 0.04;
    driven.geo = "cafebabe01234567";
    const std::string row = measuredTripleRow(driven, false);
    bool all = row.compare(0, 7, "triple ") == 0 &&
               row.find(" confidence=measured") != std::string::npos;
    for (const char* f : kWitnessFields)
      all = all && row.find(" witness." + std::string(f) + "=") != std::string::npos;
    check(all && row.find("witness.util=0.87") != std::string::npos &&
              row.find("witness.flickLen=8.4") != std::string::npos &&
              row.find(" witness.reserve=") != std::string::npos &&
              row.find(" reserve=") == std::string::npos &&
              row.find(" geo=cafebabe01234567") != std::string::npos,
          "drive: the printed marker records the preset it drove", row);
    const std::string pinned = measuredTripleRow(driven, true);
    check(pinned.find(" reserve=0.21") != std::string::npos,
          "drive: a --reserve run pins the cut it drove", pinned);
  }

  {
    // Re-driving a combination that already has a marker must not paste a
    // second row: the loader keeps one row per key (below) and the printed
    // sentence has to name the row it replaces so the paste goes over it.
    std::string e;
    const PresetStore s = loadPresetStore("", e);
    DrivePreset paste;
    paste.track = "pebble-hill-kart";
    paste.weather = "dry";
    paste.tyre = "soft";
    const std::string fresh = measuredTripleNote(s, paste, "presets/presets.txt", 27.5176);
    check(fresh.find("in 27.518 s -- paste into presets/presets.txt:") != std::string::npos &&
              fresh.find("replace") == std::string::npos,
          "drive: a row with no existing marker is offered as a fresh paste", fresh);
    PresetStore with = s;
    TriplePreset tri;
    tri.track = paste.track;
    tri.weather = paste.weather;
    tri.tyre = paste.tyre;
    tri.line = 31;
    addTriple(with, tri, "presets/presets.txt", 31);
    const std::string over = measuredTripleNote(with, paste, "presets/presets.txt", 27.5176);
    check(over.find("replace the existing row at presets/presets.txt:31") != std::string::npos,
          "drive: a re-driven combination names the row a paste replaces", over);
    // A circuit survey wrote no row for has nothing for a triple to override,
    // so a row printed there is a paste the loader rejects: `drive` has to say
    // why instead of offering it.
    check(tripleRowRefusal(s, paste.track).empty(),
          "drive: a circuit with a track row may record a measurement", paste.track);
    const std::string orphan = tripleRowRefusal(s, "no-such-circuit");
    check(orphan.find("no track row for no-such-circuit") != std::string::npos &&
              orphan.find("loader rejects one without it") != std::string::npos &&
              orphan.find("write a `track no-such-circuit` row by hand") != std::string::npos &&
              orphan.find("test/fixture/tracks.bin") != std::string::npos,
          "drive: a circuit survey skipped refuses the paste and says what writes the row", orphan);
  }

  {
    // `--save-triple` edits the store in place: the row for a re-driven
    // combination is replaced where it stands, a new one joins the measured
    // block, and every other line survives byte for byte.
    const std::string store =
        "# head\nweather dry utilMul=1.00\n\n"
        "triple palmgrove-kart/dry/soft geo=aa confidence=measured witness.util=0.85\n"
        "triple bramblewick-kart/dry/soft geo=bb confidence=measured witness.util=0.85\n\n"
        "track palmgrove-kart util=0.85 confidence=derived\n";
    bool replaced = false;
    const std::string over = tripleStoreText(
        store, "palmgrove-kart/dry/soft",
        "triple palmgrove-kart/dry/soft confidence=measured witness.util=0.87", replaced);
    check(replaced &&
              over.find("triple palmgrove-kart/dry/soft confidence=measured witness.util=0.87\n") !=
                  std::string::npos &&
              over.find("triple bramblewick-kart/dry/soft geo=bb") != std::string::npos &&
              over.find("geo=aa") == std::string::npos && over.compare(0, 7, "# head\n") == 0 &&
              over.find("track palmgrove-kart util=0.85 confidence=derived\n") != std::string::npos,
          "drive: --save-triple replaces a marker in place and keeps every other line", over);
    bool inserted = false;
    const std::string fresh = tripleStoreText(
        store, "kestrel-loop/dry/soft", "triple kestrel-loop/dry/soft confidence=measured", inserted);
    check(!inserted &&
              fresh.find("triple bramblewick-kart/dry/soft geo=bb confidence=measured "
                         "witness.util=0.85\ntriple kestrel-loop/dry/soft confidence=measured\n") !=
                  std::string::npos &&
              fresh.find("track palmgrove-kart") != std::string::npos,
          "drive: --save-triple joins the measured block without touching a track row", fresh);
    bool none = false;
    const std::string bare =
        tripleStoreText("track x util=0.85\n", "x/dry/soft", "triple x/dry/soft", none);
    check(!none && bare == "triple x/dry/soft\ntrack x util=0.85\n",
          "drive: --save-triple puts the first marker above the track rows", bare);
  }

  {
    // Two rows for one (track, weather, tyre) used to mean the first silently
    // won, so a re-measurement pasted under the old row was ignored. The loader
    // has to reject the duplicate and point at the row it collides with.
    PresetStore d;
    TriplePreset a, b;
    a.track = b.track = "pebble-hill-kart";
    a.weather = b.weather = "dry";
    a.tyre = b.tyre = "soft";
    a.line = 12;
    b.line = 40;
    addTriple(d, a, "p", 12);
    bool threw = false;
    std::string msg;
    try {
      addTriple(d, b, "presets/presets.txt", 40);
    } catch (const std::exception& ex) {
      threw = true;
      msg = ex.what();
    }
    check(threw && d.triples.size() == 1 &&
              msg.find("presets/presets.txt:40: duplicate triple pebble-hill-kart/dry/soft") !=
                  std::string::npos &&
              msg.find("already defined at line 12") != std::string::npos,
          "triple: a second row for the same key is rejected, not silently ignored", msg);
  }

  {
    // A triple overrides what the layers below it resolve, so its key has to
    // name a circuit the store has a row for and the game's weather and tyre
    // bands. A key that names neither used to resolve to the fallback row while
    // still calling itself measured.
    const auto loadRow = [](const std::string& body, std::string& why) {
      const std::filesystem::path p = std::filesystem::temp_directory_path() / "r2w-selftest-triple.txt";
      {
        std::ofstream f(p);
        f << body << "\n";
      }
      std::string src;
      bool ok = true;
      try {
        loadPresetStore(p.string(), src);
      } catch (const std::exception& e) {
        ok = false;
        why = e.what();
      }
      std::error_code ec;
      std::filesystem::remove(p, ec);
      return ok;
    };
    std::string why;
    const bool noTrack = loadRow("triple no-such-circuit/dry/soft confidence=measured", why);
    check(!noTrack && why.find("triple no-such-circuit/dry/soft: no track row for no-such-circuit") !=
                       std::string::npos,
          "triple: a key with no track row is rejected, not resolved to the fallback", why);
    why.clear();
    const bool badWeather = loadRow("triple pebble-hill-kart/dryy/soft confidence=measured", why);
    check(!badWeather && why.find("unknown weather band dryy") != std::string::npos,
          "triple: a key with an unknown weather band is rejected", why);
    why.clear();
    const bool badTyre = loadRow("triple pebble-hill-kart/dry/medium confidence=measured", why);
    check(!badTyre && why.find("unknown compound medium") != std::string::npos,
          "triple: a key with an unknown compound is rejected", why);
    why.clear();
    const bool above = loadRow("triple order-test/dry/soft confidence=derived\ntrack order-test util=0.85", why);
    check(above, "triple: a key may sit above the track row it belongs to", why);
    why.clear();
    const bool typoPin = loadRow("track typo-test util=0.85\n"
                               "triple typo-test/dry/soft confidence=measured utilz=1.20",
                               why);
    check(!typoPin && why.find("unknown preset field utilz") != std::string::npos,
          "triple: a pin the resolver has no field for is rejected, not silently dropped", why);
    why.clear();
    const bool badTripleConfidence =
        loadRow("track typo-test util=0.85\ntriple typo-test/dry/soft confidence=derive", why);
    check(!badTripleConfidence && why.find("unknown confidence derive") != std::string::npos,
          "triple: an unknown confidence word is rejected, not printed as provenance", why);
    why.clear();
    const bool badRowConfidence =
        loadRow("track typo-test util=0.85 confidence=derive geo=deadbeefdeadbeef", why);
    check(!badRowConfidence && why.find("unknown confidence derive") != std::string::npos,
          "track: an unknown confidence word is rejected, not accepted as no gate", why);
  }

  {
    // A row that loads can still be one the resolver rewrites: the clamps are
    // silent, so `presets` has to name a stated number that is not the one the
    // follower gets, and a window that covers nothing.
    const auto lintRows = [](const std::string& body, bool& loaded) {
      const std::filesystem::path p =
          std::filesystem::temp_directory_path() / "r2w-selftest-lint.txt";
      {
        std::ofstream f(p);
        f << body << "\n";
      }
      std::string src;
      PresetStore s;
      try {
        s = loadPresetStore(p.string(), src);
        loaded = true;
      } catch (const std::exception&) {
        loaded = false;
      }
      std::error_code ec;
      std::filesystem::remove(p, ec);
      return presetLint(s);
    };
    const auto has = [](const std::vector<std::string>& v, const std::string& needle) {
      for (const auto& l : v)
        if (l.find(needle) != std::string::npos) return true;
      return false;
    };
    bool loaded = false;
    const auto bad = lintRows("track lint-a util=1.20 flickStart=10.0", loaded);
    check(loaded && has(bad, "track lint-a: util 1.2 is outside [0.5, 1]") &&
              has(bad, "track lint-a: flick window needs both flickStart and flickLen"),
          "preset lint: a clamped util and a half-set window are named",
          bad.empty() ? std::string("no lint") : bad[0]);
    loaded = false;
    const auto pinned =
        lintRows("track lint-b util=0.85 flickUtil=0.90 flickStart=10.0 flickLen=2.0\n"
                 "triple lint-b/dry/soft confidence=measured util=1.20",
                 loaded);
    check(loaded && has(pinned, "triple lint-b/dry/soft (line 2): util=1.2 would be clamped to 1") &&
              !has(pinned, "track lint-b"),
          "preset lint: a marker pinning an impossible value is named, a consistent row is not",
          pinned.empty() ? std::string("no lint") : pinned.back());
    std::string lsrc;
    check(presetLint(loadPresetStore("", lsrc)).empty(),
          "preset lint: the compiled defaults are clean", lsrc);
  }

  // The Time Trial picker shows prose names; --track takes the preset id.
  check(courseMatches("palmgrove-kart", "Palmgrove Kart Ring") &&
            courseMatches("switchyard-kart", "Switchyard Kart") &&
            courseMatches("frostline-oval", "Frostline Ice Oval"),
        "picker: a course id matches its on-screen name", "");
  check(!courseMatches("palmgrove-kart", "Millpond Bend") &&
            !courseMatches("switchyard-kart", "palmgrove-kart"),
        "picker: a different course does not match", "");

  {
    // The shared flick-cap threshold is locked here, not only by whatever the
    // survey happened to write: two single-node windows whose peak sits either
    // side of kFlickBindGain. The corner limit is sqrt(grip*util/kappa) and the
    // flick limit sqrt(grip*flickUtil/kappa), with the steering-rate and
    // top-speed caps far above both, so the node's speed alone sets the gain.
    const double kappaNode = 0.004, grip = 20.0, util = 0.85, flickUtil = 1.0;
    const std::vector<double> kappa{kappaNode};
    const double base = std::sqrt(grip * util / kappaNode);
    const std::vector<double> vAbove{base + 0.11}, vBelow{base + 0.09};
    const FlickBind above =
        measureFlickBind(kappa, vAbove, 1, 1.0, 0.0, 0.0, grip, util, flickUtil, 30.0, 60.0, 1.0);
    const FlickBind below =
        measureFlickBind(kappa, vBelow, 1, 1.0, 0.0, 0.0, grip, util, flickUtil, 30.0, 60.0, 1.0);
    check(above.binds && std::fabs(above.peak - 0.11) < 1e-9,
          "flick bind: 0.11 m/s over the corner limit binds", fmt("%.4f", above.peak));
    check(!below.binds && std::fabs(below.peak - 0.09) < 1e-9,
          "flick bind: 0.09 m/s over the corner limit does not bind", fmt("%.4f", below.peak));
  }

  {
    // Fixture provenance. The digest the exporter writes has to be the one the
    // loader computes, and a derived row is stale unless its geo names the
    // record the current fixture holds -- a missing geo predates provenance
    // and is just as untrustworthy as a moved one.
    const std::string empty = r2w::digest64(reinterpret_cast<const unsigned char*>(""), 0);
    const std::string one = r2w::digest64(reinterpret_cast<const unsigned char*>("a"), 1);
    check(empty == "cbf29ce484222325" && one == "af63dc4c8601ec8c",
          "fixture: FNV-1a 64 matches the exporter's hash", empty + " / " + one);
    r2w::TrackFixture f;
    f.track.id = "provenance-test";
    f.digest = "0123456789abcdef";
    PresetStore s;
    TrackPreset row;
    row.id = f.track.id;
    row.confidence = "derived";
    s.tracks.push_back(row);
    const std::string missing = derivedGeometryNote(s.tracks.back(), {f});
    s.tracks.back().geo = "fedcba9876543210";
    const std::string wrong = derivedGeometryNote(s.tracks.back(), {f});
    s.tracks.back().geo = f.digest;
    const std::string right = derivedGeometryNote(s.tracks.back(), {f});
    s.tracks.back().confidence = "measured";
    const std::string measured = derivedGeometryNote(s.tracks.back(), {f});
    check(missing.find("no geo=") != std::string::npos &&
              wrong.find("but this fixture is") != std::string::npos && right.empty() &&
              measured.empty(),
          "fixture: a derived row is stale unless its geo names the current record", wrong);
  }

  {
    // Fixture provenance for measured triples: a geo= marker that no longer
    // names the current record is stale, a matching one is fine, and a triple
    // with no marker carries no fixture-level check.
    r2w::TrackFixture f;
    f.track.id = "provenance-triple";
    f.digest = "0123456789abcdef";
    TriplePreset tri;
    tri.track = f.track.id;
    tri.weather = "dry";
    tri.tyre = "soft";
    const std::string missing = tripleGeometryNote(tri, {f});
    tri.geo = "fedcba9876543210";
    const std::string wrong = tripleGeometryNote(tri, {f});
    tri.geo = f.digest;
    const std::string right = tripleGeometryNote(tri, {f});
    tri.geo = "";
    const std::string none = tripleGeometryNote(tri, {f});
    check(missing.empty() && wrong.find("but this fixture is") != std::string::npos &&
              right.empty() && none.empty(),
          "fixture: a measured triple is stale only when its geo marker moves", wrong);
  }

  {
    // The two layers drive checks together: a triple's own marker can still
    // name the fixture while the derived row beneath it was rebuilt from
    // another one (a later survey rewrites the row and leaves the measurement
    // alone). Either layer must refuse, say which layer is stale, and carry the
    // fix only its owner can apply.
    r2w::TrackFixture f;
    f.track.id = "two-layer";
    f.digest = "0123456789abcdef";
    PresetStore s;
    TrackPreset row;
    row.id = f.track.id;
    row.confidence = "derived";
    row.geo = f.digest;
    s.tracks.push_back(row);
    TriplePreset tri;
    tri.track = f.track.id;
    tri.weather = "dry";
    tri.tyre = "soft";
    tri.geo = f.digest;
    s.triples.push_back(tri);
    // The check reads only the key off the preset, so no resolution is needed.
    DrivePreset probe;
    probe.track = tri.track;
    probe.weather = tri.weather;
    probe.tyre = tri.tyre;
    // The note and the fix are one message to the driver, so each case asserts
    // the whole line it would print.
    auto at = [&](const GeometryCheck& c) { return c.why + geometryFix(c.layer, "tracks.bin"); };

    const GeometryCheck good = presetGeometryCheck(s, probe, {f});
    check(at(good).empty(), "geometry: a matching triple over a matching derived row passes",
          at(good));

    s.tracks.back().geo = "fedcba9876543210";
    const GeometryCheck rowStale = presetGeometryCheck(s, probe, {f});
    check(rowStale.layer == GeometryLayer::derived &&
              at(rowStale) == "track two-layer: derived from fixture fedcba9876543210, but this "
                              "fixture is 0123456789abcdef -- re-run survey against tracks.bin "
                              "before driving",
          "geometry: a stale derived row refuses even when the triple marker matches", at(rowStale));

    s.tracks.back().geo = f.digest;
    s.triples.back().geo = "fedcba9876543210";
    const GeometryCheck triStale = presetGeometryCheck(s, probe, {f});
    check(triStale.layer == GeometryLayer::triple &&
              at(triStale) == "triple two-layer/dry/soft: measured on fixture fedcba9876543210, "
                              "but this fixture is 0123456789abcdef -- re-measure with drive on "
                              "tracks.bin and refresh geo=",
          "geometry: a stale triple refuses with the re-measure fix", at(triStale));

    // When both moved, re-measuring rewrites the marker and the survey pass
    // that follows refreshes the row, so the triple is the first fix named.
    s.tracks.back().geo = "1111111111111111";
    const GeometryCheck both = presetGeometryCheck(s, probe, {f});
    check(both.layer == GeometryLayer::triple &&
              both.why.find("triple two-layer/dry/soft") == 0,
          "geometry: with both layers stale the triple names the first fix", both.why);
  }

  {
    // The replay's tight count is per node, not per step: a dense trace crosses
    // the same node several times and must not inflate the warning.
    std::string detail;
    check(selftestPathMargin(detail), "replay: a tight node touched by several steps counts once",
          detail);
  }

  {
    // --save-triple is the one path that rewrites the store on its own, so its
    // replace / no-op / new-key / rollback / write-failure branches run on a
    // throwaway copy rather than being rehearsed by hand once and forgotten.
    for (const auto& c : selftestSaveTriple()) check(c.ok, c.what, c.detail);
  }

  {
    // The atomic store write is the only thing between a lap and a corrupted
    // preset store, so every syscall it makes is failed in turn and the store
    // checked for truncation and stray temp files.
    for (const auto& c : selftestStoreFaults()) check(c.ok, c.what, c.detail);
  }

  {
    // The store a Windows checkout hands survey is CRLF while survey writes
    // LF, so the diff gate has to compare text, not bytes. This drives the
    // real --diff path over a CRLF copy of a store that matches its rows.
    for (const auto& c : selftestSurveyDiffCrlf()) check(c.ok, c.what, c.detail);
  }

  {
    // A CLI flag the parser cannot read used to become 0, or a truncated prefix
    // of itself, without a word; these helpers have to refuse instead.
    int i = 7;
    double d = 0.5;
    check(!intArg("--wait", "soon", 0, 100, i).empty() && i == 7,
          "args: an unparseable integer is refused, not turned into 0", "");
    check(!intArg("--wait", "10ms", 0, 100, i).empty(),
          "args: a number with trailing junk is refused", "");
    check(!intArg("--laps", "-1", 0, 100, i).empty(),
          "args: an out-of-range integer is refused", "");
    check(intArg("--wait", "250", 0, 1000, i).empty() && i == 250,
          "args: a value in range is taken whole", "");
    check(!doubleArg("--seconds", "nan", 0.1, 100, d).empty() && d == 0.5,
          "args: a non-finite number is refused", "");
    check(!doubleArg("--reserve", "-0.4", 0, 100, d).empty(),
          "args: a negative reserve is refused rather than clamped", "");
    check(doubleArg("--reserve", "0.6", 0, 100, d).empty() && std::fabs(d - 0.6) < 1e-12,
          "args: a number in range is taken whole", "");
  }

  {
    // Each browser command rejects the flags it never reads, instead of
    // silently accepting and ignoring them.
    const std::vector<std::pair<std::string, bool>> browserFlags = {
        {"--url", true},      {"--out", true},        {"--click", true},
        {"--eval", true},     {"--fixture", true},    {"--track", true},
        {"--presets", true},  {"--trace", true},      {"--wait", true},
        {"--seconds", true},  {"--reserve", true},    {"--laps", true},
        {"--weather", true},  {"--tyre", true},      {"--plan", false},
        {"--save-triple", false},
    };
    const auto capOf = [](const std::string& f) -> unsigned {
      if (f == "--url" || f == "--out" || f == "--click" || f == "--wait") return kCapsSession;
      if (f == "--eval") return kCapsEval;
      if (f == "--fixture" || f == "--presets") return kCapsSolve;
      return kCapsDrive;  // track/trace/seconds/reserve/laps/weather/tyre/plan/save-triple
    };
    const struct { const char* name; unsigned caps; } cmds[] = {
        {"cdp-selftest", 0u},
        {"probe", kCapsSession | kCapsEval},
        {"map", kCapsSession | kCapsSolve},
        {"drive", kCapsSession | kCapsSolve | kCapsDrive},
    };
    for (const auto& cmd : cmds) {
      std::vector<std::string> bad;
      for (const auto& [flag, needsVal] : browserFlags) {
        if (capOf(flag) & cmd.caps) continue;  // accepted by this command
        std::vector<std::string> storage = {"r2w", "x"};
        storage.push_back(flag);
        if (needsVal) storage.push_back("dummy");
        std::vector<char*> av;
        for (auto& s : storage) av.push_back(s.data());
        bool rejected = false;
        std::string msg;
        try {
          parseBrowserArgs((int)av.size(), av.data(), cmd.caps);
        } catch (const CliError& e) {
          msg = e.msg;
          rejected = (msg == "unknown option " + flag);
        } catch (...) {
          rejected = false;
        }
        if (!rejected) bad.push_back(flag + (msg.empty() ? "" : " -> " + msg));
      }
      check(bad.empty(),
            std::string("cli: ") + cmd.name + " rejects flags it does not read",
            bad.empty() ? std::string()
                        : bad.front() + (bad.size() > 1
                                             ? " (and " + std::to_string(bad.size() - 1) + " more)"
                                             : ""));
    }
  }

  {
    // The store is the other way a number gets in: `nan` loaded cleanly and then
    // poisoned every comparison the follower made with it.
    double v = 0;
    check(!presetNumber("nan", v) && !presetNumber("inf", v) && !presetNumber("", v),
          "presets: a non-finite or empty number is not a number", "");
    check(presetNumber("-0.25", v) && std::fabs(v + 0.25) < 1e-12,
          "presets: a finite number still parses", "");
    const auto rejects = [](const std::string& body, const std::string& want) {
      const std::filesystem::path p =
          std::filesystem::temp_directory_path() / "r2w-selftest-numbers.txt";
      {
        std::ofstream f(p);
        f << body << "\n";
      }
      std::string src, why;
      bool ok = true;
      try {
        loadPresetStore(p.string(), src);
      } catch (const std::exception& e) {
        ok = false;
        why = e.what();
      }
      std::error_code ec;
      std::filesystem::remove(p, ec);
      return !ok && why.find(want) != std::string::npos;
    };
    check(rejects("track nan-test util=nan", "bad number for util: nan"),
          "presets: util=nan is rejected at load", "");
    check(rejects("weather dry utilMul=inf", "bad number inf"),
          "presets: a non-finite weather multiplier is rejected at load", "");
  }

  (jsonMode ? std::cerr : std::cout) << (failures == 0 ? "selftest: PASS\n" : "selftest: FAIL\n");
  if (sink) {
    std::ostringstream doc;
    doc << "{\"command\":\"selftest\",\"ok\":" << (failures == 0 ? "true" : "false")
        << ",\"failures\":" << failures << "}";
    sink->emit(doc.str());
  }
  return failures == 0 ? 0 : 1;
}

// ------------------------------------------------------------------ verify
struct VerifyRow {
  std::string id;
  int n = 0;
  double cppCentre = 0, jsCentre = 0;
  double cppFly = 0, jsFly = 0;
  double cppStand = 0, jsStand = 0;
  double maxVK = 0, standVK = 0;
  bool inside = true;
  std::string error;
};

struct VerifyArgs {
  std::string fixture;
  std::string laps;
  std::string out;
  std::string summary;
  int jobs = 0;
  // Fraction of the lateral grip the flying profile is solved at. 1.0 is the
  // grip limit; above 1.0 asks for grip the car does not have.
  double latUtil = 1.0;
  bool json = false;
};

int cmdVerify(const VerifyArgs& args, r2w::JsonSink* sink = nullptr) {
  const auto t0 = std::chrono::steady_clock::now();
  std::vector<r2w::TrackFixture> fx;
  try {
    fx = r2w::loadFixture(args.fixture);
  } catch (const std::exception& e) {
    if (sink) sink->fail(e.what());
    std::cerr << "verify: " << e.what() << "\n";
    return 2;
  }

  std::ifstream lf(args.laps, std::ios::binary);
  if (!lf) {
    if (sink) sink->fail("cannot open " + args.laps);
    std::cerr << "cannot open " << args.laps << "\n";
    return 2;
  }
  const std::string lapText((std::istreambuf_iterator<char>(lf)), std::istreambuf_iterator<char>());
  r2w::Json laps;
  try {
    laps = r2w::parseJson(lapText);
  } catch (const std::exception& e) {
    if (sink) sink->fail(std::string("bad laps file: ") + e.what());
    std::cerr << "verify: bad laps file: " << e.what() << "\n";
    return 2;
  }
  const r2w::Json* tracks = laps.get("tracks");
  if (!tracks || tracks->type != r2w::Json::ARR) {
    if (sink) sink->fail("perfect-laps.json has no tracks array");
    std::cerr << "verify: perfect-laps.json has no tracks array\n";
    return 2;
  }
  std::map<std::string, const r2w::Json*> expected;
  std::vector<std::string> duplicate;
  for (const auto& row : tracks->array) {
    const r2w::Json* id = row.get("id");
    if (id && id->type == r2w::Json::STR) {
      if (!expected.emplace(id->string, &row).second) duplicate.push_back(id->string);
    }
  }
  // A reference circuit the fixture does not have is drift too: no fixture row
  // compares it, so an extra or stale circuit would otherwise pass silently.
  std::map<std::string, const r2w::Json*> unmatched = expected;
  for (const auto& f : fx) unmatched.erase(f.track.id);

  std::vector<VerifyRow> rows(fx.size());
  std::atomic<int> next{0};
  int jobs = args.jobs;
  if (jobs <= 0) {
    const unsigned hw = std::thread::hardware_concurrency();
    jobs = static_cast<int>(hw == 0 ? 4 : std::min<unsigned>(hw, 8));
  }

  auto worker = [&]() {
    for (;;) {
      const int i = next.fetch_add(1);
      if (i >= static_cast<int>(fx.size())) break;
      VerifyRow& r = rows[i];
      const r2w::TrackFixture& f = fx[i];
      r.id = f.track.id;
      r.n = f.track.n;
      try {
        r2w::Line centre = r2w::centreLine(f.track, CLEARANCE);
        centre.kappa = r2w::curvature(centre.x, centre.y);
        centre.hasKappa = true;
        const r2w::Profile cSol = r2w::solveLap(centre, f.car, f.surface);
        r.cppCentre = cSol.time;

        // The flying solves run at the requested lateral utilisation; 1.0 by
        // default. Asking for more than the grip makes the flying-grip gate
        // fail, which is how gate-drift.sh proves that gate can fail. The
        // standing solve stays at full grip: it has its own gate.
        r2w::SolveOpts util;
        util.latUtil = args.latUtil;
        const r2w::Line racing =
            r2w::optimizeLine(f.track,
                              [&](const r2w::Line& l) {
                                r2w::SolveOpts o = util;
                                o.fixedBoost = &cSol.boost;
                                return r2w::solveLap(l, f.car, f.surface, o).time;
                              },
                              CLEARANCE);
        r2w::Line tuned = racing;
        tuned.kappa = r2w::curvature(tuned.x, tuned.y);
        tuned.hasKappa = true;

        const r2w::Profile sol = r2w::solveLap(tuned, f.car, f.surface, util);
        r2w::SolveOpts so;
        so.standing = true;
        const r2w::Profile stand = r2w::solveLap(tuned, f.car, f.surface, so);
        r.cppFly = sol.time;
        r.cppStand = stand.time;
        r.maxVK = sol.stats.maxVKappaOverG;
        r.standVK = stand.stats.maxVKappaOverG;
        // lineAudit compares the offset with the bound the optimiser was given,
        // and that bound never drops below 5 cm. On a track narrower than twice
        // the clearance the line therefore stays "inside" a corridor that is
        // not inside the track. Check the walls directly too: the offset plus
        // the clearance must fit in the half width.
        r.inside = r2w::lineAudit(racing).inside;
        for (int k = 0; k < racing.n && r.inside; k++) {
          if (std::fabs(racing.z[k]) + CLEARANCE > 0.5 * f.track.width[k] + 1e-6) r.inside = false;
        }

        auto it = expected.find(r.id);
        if (it == expected.end()) {
          r.error = "track missing from perfect-laps.json";
        } else {
          const r2w::Json* jc = it->second->get("centreTime");
          const r2w::Json* jf = it->second->get("time");
          const r2w::Json* js = it->second->get("standing");
          if (!jc || !jf || !js) r.error = "expected row incomplete";
          else {
            r.jsCentre = jc->numOr(0);
            r.jsFly = jf->numOr(0);
            r.jsStand = js->numOr(0);
          }
        }
      } catch (const std::exception& e) {
        r.error = e.what();
      }
    }
  };

  std::vector<std::thread> pool;
  for (int i = 0; i < jobs; i++) pool.emplace_back(worker);
  for (auto& th : pool) th.join();

  std::vector<double> dFly, dStand, dCentre;
  // Two rows for one circuit are drift too: the map keeps only the last row, so
  // a repeated row would otherwise pass silently.
  bool anyError = !duplicate.empty();
  double maxLeak = 0, maxStandLeak = 0;
  bool allInside = true;
  for (const auto& r : rows) {
    if (!r.error.empty()) {
      anyError = true;
      continue;
    }
    dFly.push_back(std::fabs(r.cppFly - r.jsFly));
    dStand.push_back(std::fabs(r.cppStand - r.jsStand));
    dCentre.push_back(std::fabs(r.cppCentre - r.jsCentre));
    maxLeak = std::max(maxLeak, r.maxVK);
    maxStandLeak = std::max(maxStandLeak, r.standVK);
    allInside = allInside && r.inside;
  }
  for (const auto& id : duplicate) {
    anyError = true;
    std::cerr << "verify: reference circuit " << id << " has more than one row\n";
  }
  for (const auto& kv : unmatched) {
    anyError = true;
    std::cerr << "verify: reference circuit " << kv.first << " is not in the fixture\n";
  }

  std::printf("track                    nodes  fly_cpp    fly_js     d_ms   stand_d_ms  centre_d_ms\n");
  for (const auto& r : rows) {
    if (!r.error.empty()) {
      std::printf("%-24s %5d  ERROR: %s\n", r.id.c_str(), r.n, r.error.c_str());
      continue;
    }
    std::printf("%-24s %5d %9.4f %9.4f %8.2f %11.2f %12.2f\n", r.id.c_str(), r.n, r.cppFly, r.jsFly,
                1000 * (r.cppFly - r.jsFly), 1000 * (r.cppStand - r.jsStand), 1000 * (r.cppCentre - r.jsCentre));
  }

  const double medFly = medianOf(dFly);
  const double maxFly = dFly.empty() ? 0 : *std::max_element(dFly.begin(), dFly.end());
  const double medStand = medianOf(dStand);
  const double maxStand = dStand.empty() ? 0 : *std::max_element(dStand.begin(), dStand.end());
  const double medCentre = medianOf(dCentre);
  const double maxCentre = dCentre.empty() ? 0 : *std::max_element(dCentre.begin(), dCentre.end());
  // A reference regenerated from this port's own solve gives every delta
  // exactly zero. The JS tool never agrees with the port to the last bit, so a
  // perfect match is not evidence of parity: it means the reference came from
  // the port. Fail instead of passing it as the JS reference.
  auto allExactlyZero = [](const std::vector<double>& d) {
    return !d.empty() && std::all_of(d.begin(), d.end(), [](double v) { return v == 0.0; });
  };
  const bool zeroDeltas = allExactlyZero(dFly) && allExactlyZero(dStand) && allExactlyZero(dCentre);
  // The standing branch deliberately diverges from sim/lap.mjs (which has no
  // lateral cap there), so its reference delta is reported, not gated. What is
  // gated is that the standing profile now stays inside the grip limit.
  const bool standFeasible = maxStandLeak <= 1.0 + 1e-9;
  // The flying profile must stay inside the grip, and every solved line inside
  // the corridor. Both numbers were printed before but not gated, so a line the
  // car cannot hold still printed "gate: PASS".
  const bool flyFeasible = maxLeak <= 1.0 + 1e-9;
  const bool gate = !anyError && dFly.size() == fx.size() && medFly < GATE_MEDIAN && maxFly < GATE_MAX &&
                    flyFeasible && standFeasible && allInside && !zeroDeltas;
  const auto t1 = std::chrono::steady_clock::now();
  const double secs = std::chrono::duration<double>(t1 - t0).count();

  std::printf("\ntracks compared: %zu / %zu, jobs %d, %.2f s\n", dFly.size(), fx.size(), jobs, secs);
  std::printf("flying  : median |d| %.4f s, max %.4f s   (gate med < %.2f ms, max < %.2f ms)\n", medFly,
              maxFly, 1000 * GATE_MEDIAN, 1000 * GATE_MAX);
  std::printf("standing: median |d| %.4f s, max %.4f s   (reference branch is uncapped)\n", medStand,
              maxStand);
  std::printf("centre  : median |d| %.4f s, max %.4f s\n", medCentre, maxCentre);
  std::printf("feasibility: flying max v^2*kappa/g = %.4f (gate <= 1), standing max = %.4f "
              "(gate <= 1), every line inside corridor: %s (gate yes)\n",
              maxLeak, maxStandLeak, allInside ? "yes" : "NO");
  std::printf("gate: %s\n", gate ? "PASS" : "FAIL");
  // One line per part of the gate that failed, so a reader and gate-drift.sh
  // can tell a rejection from a crash, and can name the arm that caught it.
  if (!gate) {
    if (anyError) std::printf("reason: a circuit could not be compared\n");
    if (dFly.size() != fx.size())
      std::printf("reason: compared %zu of %zu circuits\n", dFly.size(), fx.size());
    if (medFly >= GATE_MEDIAN)
      std::printf("reason: flying median drift %.3f ms is over the %.2f ms gate\n", 1000 * medFly,
                  1000 * GATE_MEDIAN);
    if (maxFly >= GATE_MAX)
      std::printf("reason: flying max drift %.3f ms is over the %.2f ms gate\n", 1000 * maxFly,
                  1000 * GATE_MAX);
    if (!flyFeasible) std::printf("reason: flying grip %.4f is over 1\n", maxLeak);
    if (!standFeasible) std::printf("reason: standing grip %.4f is over 1\n", maxStandLeak);
    if (!allInside) std::printf("reason: a line left the corridor\n");
    if (zeroDeltas)
      std::printf("reason: every delta is exactly zero; the reference looks regenerated from this port\n");
  }

  if (!args.summary.empty()) {
    // Markdown for $GITHUB_STEP_SUMMARY: the deltas against the JS reference in
    // milliseconds, the gate they must pass and the worst circuits, so a port
    // difference is visible on the run page without opening the log.
    auto ms = [](double s) {
      char b[32];
      std::snprintf(b, sizeof b, "%.2f ms", 1000 * s);
      return std::string(b);
    };
    std::vector<size_t> order;
    for (size_t i = 0; i < rows.size(); i++)
      if (rows[i].error.empty()) order.push_back(i);
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
      return std::fabs(rows[a].cppFly - rows[a].jsFly) > std::fabs(rows[b].cppFly - rows[b].jsFly);
    });
    std::ostringstream m;
    m << "### JS reference parity: verify\n\n";
    m << "| field | median abs delta | max abs delta | gate |\n";
    m << "| --- | --- | --- | --- |\n";
    m << "| flying lap | " << ms(medFly) << " | " << ms(maxFly) << " | med < " << ms(GATE_MEDIAN)
      << ", max < " << ms(GATE_MAX) << " |\n";
    m << "| standing lap | " << ms(medStand) << " | " << ms(maxStand)
      << " | not gated (reference branch is uncapped) |\n";
    m << "| centre lap | " << ms(medCentre) << " | " << ms(maxCentre) << " | not gated |\n";
    m << "\nWorst flying deltas:\n\n| circuit | flying | standing | centre |\n| --- | --- | --- | --- |\n";
    for (size_t k = 0; k < order.size() && k < 5; k++) {
      const VerifyRow& r = rows[order[k]];
      m << "| `" << r.id << "` | " << ms(std::fabs(r.cppFly - r.jsFly)) << " | "
        << ms(std::fabs(r.cppStand - r.jsStand)) << " | " << ms(std::fabs(r.cppCentre - r.jsCentre))
        << " |\n";
    }
    m << "\n" << dFly.size() << " / " << fx.size() << " circuits compared, " << jobs
      << " jobs, " << ms(secs) << ". Every line inside the corridor: " << (allInside ? "yes" : "NO")
      << ". Flying grip max v^2*kappa/g: " << maxLeak << " (gate <= 1).\n\n";
    if (anyError) m << "**At least one circuit could not be compared.**\n\n";
    if (zeroDeltas)
      m << "**Every delta is exactly zero, so the reference looks regenerated "
           "from this port.**\n\n";
    m << "**gate: " << (gate ? "PASS" : "FAIL") << "**\n";
    std::ofstream sf(args.summary, std::ios::app);
    sf << m.str();
    if (!sf) {
      std::cerr << "verify: cannot write " << args.summary << "\n";
      return 1;
    }
  }

  if (!args.out.empty()) {
    std::ostringstream o;
    // 17 digits: the reference the gate-drift fixture cases build from this
    // report must round-trip exactly, or their lap-time deltas would be noise.
    o.precision(17);
    o << "{\n  \"fixture\": \"" << args.fixture << "\",\n";
    o << "  \"jobs\": " << jobs << ",\n  \"seconds\": " << secs << ",\n";
    o << "  \"tracks\": [\n";
    for (size_t i = 0; i < rows.size(); i++) {
      const auto& r = rows[i];
      o << "    { \"id\": \"" << r.id << "\", \"n\": " << r.n;
      if (r.error.empty()) {
        o << ", \"fly_cpp\": " << r.cppFly << ", \"fly_js\": " << r.jsFly;
        o << ", \"stand_cpp\": " << r.cppStand << ", \"stand_js\": " << r.jsStand;
        o << ", \"centre_cpp\": " << r.cppCentre << ", \"centre_js\": " << r.jsCentre;
        o << ", \"maxVKappaOverG\": " << r.maxVK << ", \"standMaxVKappaOverG\": " << r.standVK
          << ", \"inside\": " << (r.inside ? "true" : "false");
      } else {
        o << ", \"error\": \"" << r.error << "\"";
      }
      o << " }" << (i + 1 == rows.size() ? "" : ",") << "\n";
    }
    o << "  ],\n";
    o << "  \"median_fly\": " << medFly << ",\n  \"max_fly\": " << maxFly << ",\n";
    o << "  \"median_standing\": " << medStand << ",\n  \"max_standing\": " << maxStand << ",\n";
    o << "  \"median_centre\": " << medCentre << ",\n  \"max_centre\": " << maxCentre << ",\n";
    o << "  \"lat_util\": " << args.latUtil << ",\n";
    o << "  \"all_deltas_zero\": " << (zeroDeltas ? "true" : "false") << ",\n";
    // The limits the run was gated with, so a widened gate is visible in the
    // report and gate-drift.sh can reject it.
    o << "  \"gate_median\": " << GATE_MEDIAN << ",\n  \"gate_max\": " << GATE_MAX << ",\n";
    o << "  \"max_fly_vk\": " << maxLeak << ",\n";
    o << "  \"max_standing_vk\": " << maxStandLeak << ",\n";
    o << "  \"gate\": " << (gate ? "\"PASS\"" : "\"FAIL\"") << "\n}\n";
    if (!writeAll(args.out, o.str())) {
      std::cerr << "verify: cannot write " << args.out << "\n";
      return 1;
    }
  }

  if (sink) {
    std::ostringstream j;
    j << "{\"command\":\"verify\",\"ok\":" << (gate ? "true" : "false")
      << ",\"tracks\":" << fx.size() << ",\"compared\":" << dFly.size()
      << ",\"jobs\":" << jobs << ",\"seconds\":" << secs
      << ",\"median_fly\":" << medFly << ",\"max_fly\":" << maxFly
      << ",\"gate\":\"" << (gate ? "PASS" : "FAIL") << "\"}";
    sink->emit(j.str());
  }

  return gate ? 0 : 1;
}

// ------------------------------------------------------------ browser layer

std::string remoteString(const r2w::Json& evalResult) {
  const r2w::Json* res = evalResult.get("result");
  if (!res) return {};
  const r2w::Json* v = res->get("value");
  return v && v->type == r2w::Json::STR ? v->string : std::string();
}

struct ClickTarget {
  int x = -1, y = -1;
  std::string label;
  bool disabled = false;
};

bool findTarget(r2w::Cdp& cdp, const std::string& pattern, ClickTarget& t, std::string& err) {
  r2w::Json r;
  if (!cdp.evaluate("JSON.stringify(__r2w.hit(" + r2w::jsonQuote(pattern) + "))", false, r, err, 4000)) return false;
  const std::string text = remoteString(r);
  if (text.empty() || text == "null") return false;
  const r2w::Json j = r2w::parseJson(text);
  const r2w::Json* x = j.get("x");
  const r2w::Json* y = j.get("y");
  if (!x || !y) return false;
  t.x = static_cast<int>(x->numOr(-1));
  t.y = static_cast<int>(y->numOr(-1));
  const r2w::Json* l = j.get("label");
  if (l && l->type == r2w::Json::STR) t.label = l->string;
  const r2w::Json* d = j.get("disabled");
  t.disabled = d && d->type == r2w::Json::BOOL && d->boolean;
  return t.x >= 0 && t.y >= 0;
}

// A real mouse click at the element centre: the game's screens are plain DOM
// with their own handlers, so dispatching el.click() is not always enough.
bool clickAt(r2w::Cdp& cdp, const ClickTarget& t, std::string& err) {
  const std::string base =
      ",\"x\":" + std::to_string(t.x) + ",\"y\":" + std::to_string(t.y) + ",\"button\":\"left\"";
  r2w::Json r;
  if (!cdp.call("Input.dispatchMouseEvent", "{\"type\":\"mouseMoved\"" + base + ",\"buttons\":0}", r, err))
    return false;
  if (!cdp.call("Input.dispatchMouseEvent",
                "{\"type\":\"mousePressed\"" + base + ",\"buttons\":1,\"clickCount\":1}", r, err))
    return false;
  return cdp.call("Input.dispatchMouseEvent",
                  "{\"type\":\"mouseReleased\"" + base + ",\"buttons\":0,\"clickCount\":1}", r, err);
}

// ------------------------------------------------------- live Race Mode scene
// The full game (/game) is Phaser: no React tree and no global registry, so the
// fiber walk finds nothing there. The game is located the way a debugger would:
// import the Phaser module the page already loaded, pick the class whose
// prototype owns the boot/step/destroy lifecycle, then ask the heap for the
// objects built from it (Runtime.queryObjects). This only reads the live object
// graph; no page script is patched.
// Phaser's UMD bundle assigns its namespace to globalThis.Phaser, so the class
// is reachable by the library's own public name rather than a bundle symbol.
constexpr const char* kGamePrototype = "globalThis.Phaser && typeof globalThis.Phaser.Game === 'function' "
                                       "? globalThis.Phaser.Game.prototype : null";

// Runs with `this` = every Game instance; the scene that owns a live practice
// session (the game's own `get session()` is that practice object).
constexpr const char* kFindScene = R"JS(
function () {
  const scenesOf = (g) => (g && g.scene && (g.scene.scenes || (g.scene.keys ? Object.values(g.scene.keys) : []))) || [];
  for (const g of this) {
    for (const sc of scenesOf(g)) {
      const s = sc && ((sc.practice && sc.practice.session) || sc.session);
      if (s && s.track && s.track.geometry) return sc;
    }
  }
  return null;
}
)JS";

constexpr const char* kDumpOn = "function () { return JSON.stringify(__r2wDumpSession(this)); }";

// Remote handle from a Runtime.evaluate / Runtime.callFunctionOn reply.
std::string objectIdOf(const r2w::Json& reply) {
  const r2w::Json* res = reply.get("result");
  const r2w::Json* id = res ? res->get("objectId") : nullptr;
  return id && id->type == r2w::Json::STR ? id->string : std::string();
}

// Runtime.queryObjects answers with its own top-level `objects` handle.
std::string objectsIdOf(const r2w::Json& reply) {
  const r2w::Json* objs = reply.get("objects");
  const r2w::Json* id = objs ? objs->get("objectId") : nullptr;
  return id && id->type == r2w::Json::STR ? id->string : std::string();
}

bool callOn(r2w::Cdp& cdp, const std::string& objectId, const std::string& fn, bool byValue, r2w::Json& out,
            std::string& err) {
  const std::string params = "{\"objectId\":" + r2w::jsonQuote(objectId) +
                             ",\"functionDeclaration\":" + r2w::jsonQuote(fn) +
                             ",\"returnByValue\":" + (byValue ? "true" : "false") + "}";
  return cdp.call("Runtime.callFunctionOn", params, out, err);
}

// The live Phaser scene of a running race, or an empty id when the game has not
// booted (or the page has not loaded Phaser at all).
bool findPhaserScene(r2w::Cdp& cdp, std::string& sceneId, std::string& err) {
  sceneId.clear();
  r2w::Json r;
  if (!cdp.evaluateHandle(kGamePrototype, false, r, err, 30000)) return false;
  const std::string proto = objectIdOf(r);
  if (proto.empty()) {
    err = "page has no live globalThis.Phaser.Game";
    return false;
  }
  r2w::Json games;
  if (!cdp.call("Runtime.queryObjects", "{\"prototypeObjectId\":" + r2w::jsonQuote(proto) + "}", games, err))
    return false;
  const std::string arr = objectsIdOf(games);
  if (arr.empty()) {
    err = "Runtime.queryObjects returned no handle";
    return false;
  }
  r2w::Json scene;
  if (!callOn(cdp, arr, kFindScene, false, scene, err)) return false;
  sceneId = objectIdOf(scene);
  if (!sceneId.empty()) return true;
  // A Game exists but nothing in it has a session yet (still loading, or a
  // screen other than the race). Name the scenes so the caller can tell which.
  r2w::Json diag;
  const std::string d =
      "function(){ const keys=[]; for (const g of this) { const sm=g.scene;"
      " const sc=(sm&&(sm.scenes||[]))||[]; for (const s of sc)"
      " keys.push((s.sys&&s.sys.settings&&s.sys.settings.key)||'?'); }"
      " return 'no scene with track geometry; scenes: '+(keys.join(', ')||'none'); }";
  if (callOn(cdp, arr, d, true, diag, err)) err = remoteString(diag);
  return false;
}

bool dumpScene(r2w::Cdp& cdp, const std::string& sceneId, std::string& text, std::string& err) {
  r2w::Json r;
  if (!callOn(cdp, sceneId, kDumpOn, true, r, err)) return false;
  text = remoteString(r);
  return !text.empty();
}

bool startAndAttach(const BrowserArgs& a, r2w::ChromeInstance& inst, r2w::Cdp& cdp, std::string& err) {
  r2w::ChromeOptions o;
  o.exe = a.chrome;
  o.port = a.port;
  o.headless = a.headless;
  o.noSandbox = a.noSandbox;
  o.stderrLog = a.chromeLog;
  o.url = "about:blank";
  std::string attached;
  if (a.attachPort != 0) {
    if (!cdp.attach(a.attachPort, err, &attached)) return false;
  } else {
    std::cout << "launching chrome on port " << a.port << "...\n";
    if (!r2w::launchChrome(o, inst, err)) return false;
    std::cout << "chrome up (pid " << inst.pid << ")\n";
    if (!cdp.attach(a.port, err, &attached)) return false;
  }
  std::cout << "attached to " << attached << "\n";
  r2w::Json r;
  if (!cdp.call("Page.enable", "", r, err)) return false;
  if (!cdp.call("Runtime.enable", "", r, err)) return false;
  if (!cdp.call("Runtime.addBinding", "{\"name\":\"r2wPost\"}", r, err)) return false;
  // Headless pages can be treated as unfocused/occluded, which starves
  // requestIdleCallback and throttles timers the game boots on.
  r2w::Json focus;
  std::string focusErr;
  if (!cdp.call("Emulation.setFocusEmulationEnabled", "{\"enabled\":true}", focus, focusErr)) {
    std::cout << "focus emulation unavailable: " << focusErr << "\n";
  }
  // The game's service worker intercepts its own chunks. Serving them straight
  // from the network keeps a stale cache from silently stalling a lazy import.
  const std::string inject =
      "{\"source\":" +
      r2w::jsonQuote(std::string(r2w::kDumpJs) + r2w::kAgentJs + r2w::kDriveJs) + "}";
  if (!cdp.call("Page.addScriptToEvaluateOnNewDocument", inject, r, err)) return false;
  std::cout << "agent armed for the next document\n";
  return true;
}

bool waitForAgent(r2w::Cdp& cdp, int timeoutMs, std::string& err) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (std::chrono::steady_clock::now() < deadline) {
    r2w::Json r;
    std::string e;
    if (cdp.evaluate("typeof window.__r2w", false, r, e, 4000) && remoteString(r) == "object") return true;
    r2w::sleepMs(200);
  }
  err = "page agent did not appear within timeout";
  return false;
}

int cmdCdpSelftest(const BrowserArgs& a) {
  std::string err;
  r2w::netInit(err);
  int failures = 0;
  auto check = [&](bool ok, const std::string& what, const std::string& detail) {
    std::cout << (ok ? "  ok   " : "  FAIL ") << what;
    if (!detail.empty()) std::cout << "  (" << detail << ")";
    std::cout << "\n";
    if (!ok) failures++;
  };

  r2w::ChromeInstance inst;
  r2w::Cdp cdp;
  if (!startAndAttach(a, inst, cdp, err)) {
    std::cerr << "cdp-selftest: " << err << "\n";
    r2w::stopChrome(inst);
    return 1;
  }
  check(true, "chrome launched and page target attached", "port " + std::to_string(a.port));

  r2w::Json r;
  const std::string page = "data:text/html,<title>r2w selftest</title><div id=\"root\"></div>";
  if (!cdp.call("Page.navigate", "{\"url\":" + r2w::jsonQuote(page) + "}", r, err)) {
    std::cerr << "cdp-selftest: " << err << "\n";
    r2w::stopChrome(inst);
    return 1;
  }
  const bool injected = waitForAgent(cdp, 15000, err);
  check(injected, "agent injected at document start", injected ? "" : err);

  if (injected) {
    r2w::Json ev;
    std::string e;
    cdp.evaluate("__r2w.ping()", false, ev, e);
    check(remoteString(ev) == "pong", "Runtime.evaluate round-trip", remoteString(ev));

    cdp.evaluate("r2wPost('hello-from-page')", false, ev, e);
    bool got = false;
    std::string payload;
    for (int i = 0; i < 10 && !got; i++) {
      r2w::Json event;
      std::string we;
      if (!cdp.waitEvent("Runtime.bindingCalled", event, we, 2000)) break;
      const r2w::Json* params = event.get("params");
      const r2w::Json* p = params ? params->get("payload") : nullptr;
      if (p && p->type == r2w::Json::STR && p->string == "hello-from-page") {
        got = true;
        payload = p->string;
      }
    }
    check(got, "Runtime.addBinding delivers page -> native messages", payload);

    cdp.evaluate("JSON.stringify(__r2w.probe())", false, ev, e);
    const std::string probeJson = remoteString(ev);
    bool parsed = false;
    try {
      const r2w::Json p = r2w::parseJson(probeJson);
      const r2w::Json* title = p.get("title");
      parsed = title && title->string == "r2w selftest";
    } catch (const std::exception&) {
      parsed = false;
    }
    check(parsed, "probe() returns page state as JSON", probeJson.substr(0, 60));
  }

  r2w::stopChrome(inst);
  std::cout << (failures == 0 ? "cdp-selftest: PASS\n" : "cdp-selftest: FAIL\n");
  return failures == 0 ? 0 : 1;
}

int cmdProbe(const BrowserArgs& a) {
  std::string err;
  r2w::netInit(err);
  r2w::ChromeInstance inst;
  r2w::Cdp cdp;
  if (!startAndAttach(a, inst, cdp, err)) {
    std::cerr << "probe: " << err << "\n";
    r2w::stopChrome(inst);
    return 1;
  }

  r2w::Json r;
  if (!a.url.empty()) {
    if (!cdp.call("Page.navigate", "{\"url\":" + r2w::jsonQuote(a.url) + "}", r, err)) {
      std::cerr << "probe: " << err << "\n";
      r2w::stopChrome(inst);
      return 1;
    }
  }
  std::cout << "navigated, waiting for the page agent...\n";
  if (!waitForAgent(cdp, 20000, err)) {
    std::cerr << "probe: " << err << "\n";
    r2w::stopChrome(inst);
    return 1;
  }

  r2w::sleepMs(a.waitMs);
  for (const auto& pattern : a.clicks) {
    std::string e;
    ClickTarget t;
    if (findTarget(cdp, pattern, t, e) && clickAt(cdp, t, e)) {
      std::cout << "clicked: " << t.label << (t.disabled ? " [disabled]" : "") << "\n";
    } else {
      std::cout << "clicked: (nothing matched " << pattern << ")\n";
    }
    r2w::sleepMs(a.waitMs);
  }

  std::string e;
  for (const auto& expr : a.evals) {
    r2w::Json ev;
    if (cdp.evaluate(expr, true, ev, e, 30000)) std::cout << "eval: " << remoteString(ev) << "\n";
    else std::cout << "eval error: " << e << "\n";
  }
  r2w::Json texts;
  cdp.evaluate("JSON.stringify(__r2w.texts())", false, texts, e);
  std::cout << "page text: " << remoteString(texts).substr(0, 1200) << "\n";
  r2w::Json ui;
  cdp.evaluate("JSON.stringify(__r2w.ui())", false, ui, e);
  std::cout << "ui: " << remoteString(ui).substr(0, 3000) << "\n";
  r2w::Json look;
  cdp.evaluate("JSON.stringify({ system: !!__r2w.findSystem() })", false, look, e);
  std::string sceneId, se;
  const bool phaserScene = findPhaserScene(cdp, sceneId, se);
  std::cout << "lookup: " << remoteString(look) << " phaserScene: " << (phaserScene ? "yes" : "no");
  if (!phaserScene) std::cout << " (" << (se.empty() ? "no Phaser game" : se) << ")";
  std::cout << "\n";
  r2w::Json where;
  cdp.evaluate(
      "JSON.stringify({ href: location.href,"
      "  ui: document.getElementById('ui')?.getAttribute('data-current-screen'),"
      "  racing: document.documentElement.hasAttribute('data-r2w-racing'), webdriver: navigator.webdriver,"
      "  toast: document.querySelector('[data-testid=\"toasts\"]')?.innerText || '' })",
      false, where, e);
  std::cout << "page: " << remoteString(where) << "\n";
  std::vector<r2w::CdpTarget> targets;
  std::string te;
  if (r2w::listTargets(a.port, targets, te)) {
    for (const auto& t : targets) std::cout << "target: " << t.type << "  " << t.url << "  " << t.title << "\n";
  }
  r2w::Json errs;
  cdp.evaluate("JSON.stringify(__r2w.errors())", false, errs, e);
  std::cout << "errors: " << remoteString(errs).substr(0, 1500) << "\n";


  r2w::Json probed;
  if (!cdp.evaluate("JSON.stringify(__r2w.probe())", false, probed, e, 60000)) {
    std::cerr << "probe: " << e << "\n";
    r2w::stopChrome(inst);
    return 1;
  }
  const std::string payload = remoteString(probed);
  r2w::stopChrome(inst);
  if (payload.empty()) {
    std::cerr << "probe: empty payload\n";
    return 1;
  }
  if (!a.out.empty()) {
    if (!writeAll(a.out, payload)) {
      std::cerr << "probe: cannot write " << a.out << "\n";
      return 1;
    }
    std::cout << "wrote " << a.out << " (" << payload.size() << " bytes)\n";
  } else {
    std::cout << payload << "\n";
  }
  return 0;
}

// --------------------------------------------------------------------- map
std::vector<double> numArray(const r2w::Json* j) {
  std::vector<double> v;
  if (!j || j->type != r2w::Json::ARR) return v;
  v.reserve(j->array.size());
  for (const auto& e : j->array) v.push_back(e.numOr(0));
  return v;
}

// Surface constants from the client's uU table (index-*.js). Keeping a local
// copy means the wetness/tyre mapping here matches the physics loop exactly.
struct LiveSurface {
  double grip, topMul, wetLoss;
  bool dirt;
};

LiveSurface liveSurface(const std::string& name) {
  if (name == "grass") return {0.55, 0.45, 0.30, false};
  if (name == "sand") return {0.45, 0.45, 0.10, false};
  if (name == "gravel") return {0.40, 0.40, 0.10, false};
  if (name == "dirt") return {1.00, 0.98, 0.35, true};
  if (name == "ice") return {0.35, 0.95, 0.00, false};
  if (name == "kerb") return {1.00, 1.00, 0.10, false};
  if (name == "pit") return {1.00, 1.00, 0.10, false};
  return {1.00, 1.00, 0.10, false};  // asphalt
}

// ---------------------------------------------------------- live plumbing
// Shared by map and drive: poll both lookup paths until a usable session dump
// appears, running the click script meanwhile. Practice is React and answers
// the fiber walk; Race Mode is Phaser and answers the heap query.
struct LiveWait {
  r2w::Json dump;
  std::string text;
  std::string lastError;
  std::string sceneId;  // set when the dump came from the Race Mode scene
  int clicks = 0;
  bool found = false;
};

void waitForLive(const BrowserArgs& a, r2w::Cdp& cdp, const char* label, LiveWait& out) {
  std::cout << label << "\n";
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(a.waitMs);
  const auto clickEvery = std::chrono::milliseconds(6000);
  auto lastClick = std::chrono::steady_clock::now() - clickEvery;
  size_t nextClick = 0;  // walks the --click script; the last one repeats
  auto consider = [&](const std::string& text) {
    if (text.empty() || text == "null") return;
    try {
      r2w::Json d = r2w::parseJson(text);
      const r2w::Json* ok = d.get("ok");
      const r2w::Json* s = d.get("samples");
      const r2w::Json* n = s ? s->get("count") : nullptr;
      if (ok && ok->type == r2w::Json::BOOL && ok->boolean && n && n->numOr(0) > 0) {
        out.dump = std::move(d);
        out.text = text;
        out.found = true;
        return;
      }
      if (const r2w::Json* why = d.get("error")) out.lastError = why->string;
    } catch (const std::exception& ex) {
      out.lastError = std::string("bad map payload: ") + ex.what();
    }
  };
  auto nextRaceTry = std::chrono::steady_clock::now();
  while (!out.found && std::chrono::steady_clock::now() < deadline) {
    std::string e;
    r2w::Json v;
    if (cdp.evaluate("JSON.stringify(__r2w.mapDump())", false, v, e, 30000)) consider(remoteString(v));
    else out.lastError = e;
    if (!out.found && std::chrono::steady_clock::now() >= nextRaceTry) {
      nextRaceTry = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      std::string sid, se, text;
      if (findPhaserScene(cdp, sid, se) && dumpScene(cdp, sid, text, se)) {
        consider(text);
        if (out.found) out.sceneId = sid;
      } else if (!se.empty()) {
        out.lastError = se;
      }
    }
    if (out.found) break;
    if (!a.clicks.empty() && std::chrono::steady_clock::now() - lastClick >= clickEvery) {
      const std::string& pattern = a.clicks[std::min(nextClick, a.clicks.size() - 1)];
      ClickTarget t;
      std::string ce;
      if (findTarget(cdp, pattern, t, ce) && clickAt(cdp, t, ce)) {
        out.clicks++;
        if (nextClick + 1 < a.clicks.size()) nextClick++;
        std::printf("clicked %s (%d)%s\n", t.label.c_str(), out.clicks, t.disabled ? " [disabled]" : "");
      }
      lastClick = std::chrono::steady_clock::now();
    }
    r2w::sleepMs(500);
  }
}

// --------------------------------------------------- game course selection
// The daily page's Practice button always drives the Track of the Day, so two
// practice runs on different days are not comparable. The full game carries its
// own setup screen (Time Trial, `screen-S80`) with a class and a track picker;
// that is the game's own course selection, and the session it starts is the same
// rolling-start practice session the telemetry reads. This drives that screen.
struct GameScreen {
  std::string id, cls, track;
};

bool readGameScreen(r2w::Cdp& cdp, GameScreen& out, std::string& err) {
  r2w::Json r;
  const char* js =
      "(()=>{const vis=(e)=>e&&e.getBoundingClientRect().width>1;"
      "const s=[...document.querySelectorAll('[data-testid^=\"screen-\"]')].filter(vis);"
      "const el=s.length?s[s.length-1]:null;"
      "const t=document.querySelector('[data-testid=\"tt-track-value\"]');"
      "const c=document.querySelector('[data-testid=\"tt-class-value\"]');"
      "return JSON.stringify({screen:el?el.getAttribute('data-testid'):'',"
      "track:t?t.textContent.trim():'',cls:c?c.textContent.trim():''});})()";
  if (!cdp.evaluate(js, false, r, err, 4000)) return false;
  const std::string text = remoteString(r);
  if (text.empty()) {
    err = "no screen state from the page";
    return false;
  }
  const r2w::Json j = r2w::parseJson(text);
  const auto str = [&](const char* k) {
    const r2w::Json* v = j.get(k);
    return v && v->type == r2w::Json::STR ? v->string : std::string();
  };
  out.id = str("screen");
  out.track = str("track");
  out.cls = str("cls");
  return true;
}

// The game names courses in prose ("Palmgrove Kart Ring") while presets and the
// fixture key them by slug (palmgrove-kart), so the picker compares slugs: an
// exact match, the id as the leading words of the name, or the id's words in
// order (frostline-oval against "Frostline Ice Oval").
std::string slugOf(const std::string& s) {
  std::string o;
  bool dash = false;
  for (const char c : s) {
    if (std::isalnum(static_cast<unsigned char>(c))) {
      o += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      dash = false;
    } else if (!o.empty() && !dash) {
      o += '-';
      dash = true;
    }
  }
  while (!o.empty() && o.back() == '-') o.pop_back();
  return o;
}

bool courseMatches(const std::string& want, const std::string& shown) {
  if (want == shown) return true;
  const std::string w = slugOf(want);
  const std::string s = slugOf(shown);
  if (w.empty() || s.empty()) return false;
  if (w == s) return true;
  if (s.rfind(w, 0) == 0 && (s.size() == w.size() || s[w.size()] == '-')) return true;
  size_t pos = 0;
  for (size_t i = 0; i <= w.size();) {
    size_t j = w.find('-', i);
    if (j == std::string::npos) j = w.size();
    const std::string tok = w.substr(i, j - i);
    const size_t at = s.find(tok, pos);
    if (at == std::string::npos) return false;
    pos = at + tok.size();
    i = j + 1;
  }
  return true;
}

// Opens Time Trial and steps its track picker until it reads `want`, then starts
// it. Fails loudly when the game does not offer that course: silently driving
// another track is exactly the comparability bug this removes.
bool pinTimeTrialTrack(r2w::Cdp& cdp, const std::string& want, std::string& why) {
  GameScreen s;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (std::chrono::steady_clock::now() < deadline) {
    std::string e;
    if (readGameScreen(cdp, s, e)) {
      if (s.id == "screen-S80" && !s.track.empty()) break;
      if (s.id == "screen-S01") {
        r2w::Json r;
        cdp.evaluate("__r2w.clickText('tile-time-trial')", false, r, e, 4000);
      }
    }
    r2w::sleepMs(500);
  }
  if (s.id != "screen-S80" || s.track.empty()) {
    why = "the game's Time Trial setup never opened";
    return false;
  }
  // The picker is a ring: a course is reachable in one full lap of it, so the
  // bound only has to be large enough to cover every course the class offers.
  // 12 steps stopped before most of the list (palmgrove-kart sits past the
  // twelfth), so the loop now runs to a generous cap and stops early when the
  // ring wraps back onto the course it started from.
  constexpr int kPickerSteps = 64;
  const std::string start = s.track;
  int steps = 0;
  for (; steps < kPickerSteps && !courseMatches(want, s.track); steps++) {
    r2w::Json r;
    std::string e;
    if (!cdp.evaluate("__r2w.clickText('tt-track-next')", false, r, e, 4000)) {
      why = "the Time Trial track picker is unreachable (" + e + ")";
      return false;
    }
    r2w::sleepMs(250);
    if (!readGameScreen(cdp, s, e)) {
      why = e;
      return false;
    }
    if (s.track == start) break;  // wrapped: the ring has no other course
  }
  if (!courseMatches(want, s.track)) {
    why = "the game's Time Trial offers no \"" + want + "\" (stepped " + std::to_string(steps) +
          " track(s) and stopped on \"" + s.track + "\")";
    return false;
  }
  std::printf("time trial setup: class %s, track %s\n", s.cls.c_str(), s.track.c_str());
  r2w::Json r;
  std::string e;
  if (!cdp.evaluate("__r2w.clickText('^START$')", false, r, e, 4000)) {
    why = "cannot start the Time Trial (" + e + ")";
    return false;
  }
  return true;
}

// Geometry and conditions from one dump.
bool parseDumpTrack(const r2w::Json& dump, r2w::Track& track, bool& boost, std::string& why) {
  const r2w::Json* samples = dump.get("samples");
  const r2w::Json* id = dump.get("trackId");
  const auto num = [](const r2w::Json* o, const char* key) {
    const r2w::Json* v = o ? o->get(key) : nullptr;
    return v ? v->numOr(0) : 0.0;
  };
  track.id = id && id->type == r2w::Json::STR ? id->string : "live";
  track.n = static_cast<int>(num(samples, "count"));
  track.ds = num(samples, "spacing");
  track.length = num(&dump, "length");
  track.x = numArray(samples ? samples->get("x") : nullptr);
  track.y = numArray(samples ? samples->get("y") : nullptr);
  track.halfL = numArray(samples ? samples->get("halfL") : nullptr);
  track.halfR = numArray(samples ? samples->get("halfR") : nullptr);
  const std::vector<double>& halfL = track.halfL;
  if (track.halfR.size() != halfL.size()) track.halfR.clear();
  track.kappa = numArray(samples ? samples->get("curvature") : nullptr);
  // The corridor stays symmetric on halfL: the planner and the offline gate are
  // built on that, and halfR only feeds the live asphalt-edge readout.
  track.width.resize(halfL.size());
  for (size_t i = 0; i < halfL.size(); i++) track.width[i] = 2 * halfL[i];
  if (track.n <= 0 || static_cast<int>(track.x.size()) != track.n ||
      static_cast<int>(track.width.size()) != track.n ||
      static_cast<int>(track.kappa.size()) != track.n) {
    why = "live geometry is incomplete (n=" + std::to_string(track.n) + ")";
    return false;
  }
  const r2w::Json* cond = dump.get("conditions");
  const r2w::Json* boostFlag = cond ? cond->get("boostEnabled") : nullptr;
  boost = boostFlag && boostFlag->type == r2w::Json::BOOL && boostFlag->boolean;
  return true;
}

// The live car, tyre, surface and wetness, folded into the solver's Car and
// Surface the same way the physics loop folds them.
struct GripState {
  r2w::Car car;
  r2w::Surface surf;
  double grip = 0;
  double wetness = 0, tyreGrip = 1, tyreWear = 0;
  std::string surface, compound;
  bool specSeen = false;
};

bool readGrip(const r2w::Json& dump, const r2w::Car& base, bool boost, GripState& out, std::string& why) {
  const r2w::Json* cond = dump.get("conditions");
  const auto num = [](const r2w::Json* o, const char* key) {
    const r2w::Json* v = o ? o->get(key) : nullptr;
    return v ? v->numOr(0) : 0.0;
  };
  const r2w::Json* phys = dump.get("physics");
  const r2w::Json* carsJ = phys ? phys->get("cars") : nullptr;
  const r2w::Json* carJ =
      carsJ && carsJ->type == r2w::Json::ARR && !carsJ->array.empty() ? &carsJ->array[0] : nullptr;
  const r2w::Json* tyreJ = carJ ? carJ->get("tyre") : nullptr;
  // A session without a resolved car spec dumps `"spec": null`; that is not a
  // spec, and accepting it would solve the plan on default zeroed constants.
  const r2w::Json* specRaw = phys ? phys->get("spec") : nullptr;
  const r2w::Json* specJ = specRaw && specRaw->type == r2w::Json::OBJ ? specRaw : nullptr;
  const r2w::Json* surfJ = carJ ? carJ->get("surface") : nullptr;
  if (!carJ || !tyreJ) {
    why = "the dump has no live car/tyre snapshot, cannot transfer grip";
    return false;
  }
  out.surface = surfJ && surfJ->type == r2w::Json::STR ? surfJ->string : std::string("asphalt");
  out.compound = [&] {
    const r2w::Json* c = tyreJ->get("compound");
    return c && c->type == r2w::Json::STR ? c->string : std::string("?");
  }();
  out.wetness = num(cond, "wetness");
  out.tyreGrip = tyreJ->get("grip") ? tyreJ->get("grip")->numOr(1.0) : 1.0;
  out.tyreWear = num(tyreJ, "wear");

  const LiveSurface ls = liveSurface(out.surface);
  out.car = base;
  const auto specNum = [&](const char* k, double& dst) {
    const r2w::Json* v = specJ ? specJ->get(k) : nullptr;
    if (v && v->type == r2w::Json::NUM) dst = v->number;
  };
  specNum("topSpeed", out.car.topSpeed);
  specNum("launchAccel", out.car.launchAccel);
  specNum("brakeDecel", out.car.brakeDecel);
  specNum("latGrip", out.car.latGrip);
  specNum("accelFadeStart", out.car.accelFadeStart);
  specNum("boostDuration", out.car.boostDuration);
  specNum("dirtGrip", out.car.dirtGrip);
  if (specJ) {
    const r2w::Json* v = specJ->get("maxSteerRate");  // radians per second live
    if (v && v->type == r2w::Json::NUM) out.car.maxSteerDeg = v->number * 180.0 / 3.14159265358979323846;
  }
  out.specSeen = specJ != nullptr;

  out.surf.name = out.surface;
  out.surf.dirt = ls.dirt;
  out.surf.grip = ls.grip * (1 - ls.wetLoss * out.wetness) * out.tyreGrip;
  out.surf.topMul = ls.topMul * (1 - 0.03 * out.wetness);
  out.grip = out.car.latGrip * out.surf.grip;

  std::printf("\nlive grip transfer:\n");
  std::printf("  wetness %.2f  boost %s  car %s  surface %s  tyre %s wear %.2f grip %.4f\n", out.wetness,
              boost ? "on" : "off",
              (specJ && specJ->get("classId") && specJ->get("classId")->type == r2w::Json::STR)
                  ? specJ->get("classId")->string.c_str()
                  : "(offline fixture constants)",
              out.surface.c_str(), out.compound.c_str(), out.tyreWear, out.tyreGrip);
  std::printf("  grip %.4f * (1 - %.2f*%.2f) * %.4f = %.4f   (offline dry asphalt-soft: %.4f)\n",
              ls.grip, ls.wetLoss, out.wetness, out.tyreGrip, out.surf.grip, 1.0);
  std::printf("  top %.3f m/s x %.4f (wet) = %.3f   latGrip %.3f x %.4f = %.3f m/s^2   steer %.1f deg\n",
              out.car.topSpeed, out.surf.topMul, out.car.topSpeed * out.surf.topMul, out.car.latGrip,
              out.surf.grip, out.car.latGrip * out.surf.grip, out.car.maxSteerDeg);
  return true;
}

struct LivePlan {
  r2w::Line line;
  r2w::Profile centre, fly, stand;
  r2w::LineAudit audit;
  // Side channels for the live margin readout: the asphalt half-width per side
  // and the racing line's own offset from the centreline (left positive). With
  // the car's measured drift from the line, the page can put a number on the
  // room left between the car and the asphalt edge at the pinch.
  std::vector<double> halfL, halfR, lineOff;
  // The pinch: one fixed node -- the plan's maximum-curvature corner, the
  // corner the inside reserve is aimed at -- so every reserve setting reports
  // the same corner. The page reports the car's margin there. It cannot be the
  // clearance minimum: on pebble-hill the flick at s 150.9 and the hairpin at
  // s 196.8 are 4 mm apart, so a 0.15 m change of reserve flips the argmin.
  int pinch = -1;
  double pinchClear = 0;
  // The preset's utilisation: the follower caps at this and the profile is
  // solved at it, so the plan's corner speeds are the ones the car will run.
  double util = LATERAL_UTIL;
  // The reserve the line was built with, and the one the preset asked for. They
  // differ when the request was wider than the corridor allows (see the clamp
  // in solveLivePlan): `clampS` is the track position of the node that set the
  // limit. Callers report the pair and pin the applied value into the row.
  double reserve = 0, reserveAsked = 0, clampS = 0;
  // Per-node utilisation carried to the page: the preset's util everywhere
  // except the flick window, where it is the preset's flickUtil. The follower
  // caps at the same per-node value, so the plan and the car agree.
  std::vector<double> utilAt;
  int flickLo = -1, flickHi = -1;
};

bool solveLivePlan(const r2w::Track& track, const GripState& grip, bool boost,
                   const DrivePreset& preset, LivePlan& out, std::string& why, bool verbose = true) {
  try {
    r2w::Line centre = r2w::centreLine(track, CLEARANCE);
    centre.kappa = r2w::curvature(centre.x, centre.y);
    centre.hasKappa = true;
    out.util = preset.util;
    // Full grip for the geometry: the centreline profile only sets the corner
    // weights of the reserve, and the racing line keeps the shape the anchor
    // runs (the s 131 entry stays wide, off the inside kerb).
    r2w::SolveOpts gripOpt;
    gripOpt.useBoost = boost;
    out.centre = r2w::solveLap(centre, grip.car, grip.surf, gripOpt);
    // The capability: solved at the follower's own utilisation.
    r2w::SolveOpts base = gripOpt;
    base.latUtil = preset.util;

    // The follower margin, from the centreline profile: the lateral load the
    // corner asks of the car, as a fraction of the grip available, is what
    // grows the apex cut. Solved before the line so the corridor is decided
    // once; the centreline speed is the conservative estimate there (the
    // racing line straightens the corner and is at least as fast).
    std::vector<double> reserve(track.n, 0.0);
    std::vector<double> uniform(track.n, 0.0);
    std::vector<double> load(track.n, 0.0);
    const double gLat = std::max(1.0, grip.grip);
    const double apexEnd = preset.apexStart + preset.apexLen;
    // The reserve may not push the inside corridor limit onto or across the
    // centreline: past that point nothing is feasible and optimizeLine throws.
    // insideReserveRoom() is the per-node allowance (2 cm short of the
    // centreline), and the reserve scales with corner load, so the widest
    // uniform reserve that fits anywhere is the smallest room/load ratio over
    // the nodes that have room for one at all. A curvature spike with a
    // zero-width corridor is skipped here and clips only its own reserve below,
    // leaving that stretch on the centreline; letting one such node set the cap
    // would erase the reserve for the whole lap. The spline fit still cuts a few
    // centimetres past the centreline at the flick (loff -0.053 m at s 143.8).
    const std::vector<double> room = r2w::insideReserveRoom(track, CLEARANCE);
    constexpr double kMinReserveRoom = 0.05;
    double cap = 1e9;
    out.reserveAsked = preset.reserve;
    out.clampS = 0;
    for (int i = 0; i < track.n; i++) {
      const double v = out.centre.v[i];
      load[i] = std::min(1.0, v * v * std::fabs(track.kappa[i]) / gLat);
      if (load[i] > 1e-9 && room[i] >= kMinReserveRoom) {
        const double fits = room[i] / load[i];
        if (fits < cap) {
          cap = fits;
          out.clampS = i * track.ds;
        }
      }
    }
    out.reserve = std::min(preset.reserve, cap);
    for (int i = 0; i < track.n; i++) {
      uniform[i] = std::min(out.reserve * load[i], room[i]);
      reserve[i] = uniform[i];
      // Apex-local room: the follower trails the line by v*tau through the
      // flick, so it sits inside it by more than the uniform reserve covers.
      // This stretch gets the extra room on top; it is not a speed change.
      // The window is placed in the units of TrackPreset's fields, on the drift
      // minimum that reads s 143.8.
      const double s = i * track.ds;
      if (preset.apexLen <= 0 || s < preset.apexStart || s > apexEnd) continue;
      reserve[i] = uniform[i] + std::min(preset.apexReserve, std::max(0.0, room[i] - uniform[i]));
    }

    const auto lineObjective = [&](const r2w::Line& l) {
      // Full grip, not the follower's cap: the line is geometry, and the
      // cap-solved line cut the s 131 entry into the kerb.
      r2w::SolveOpts o;
      o.useBoost = boost;
      if (boost) o.fixedBoost = &out.centre.boost;
      return r2w::solveLap(l, grip.car, grip.surf, o).time;
    };
    auto optimizeWith = [&](const std::vector<double>& res) {
      return r2w::optimizeLine(track, lineObjective, CLEARANCE, {{12.0, 3}, {6.0, 3}, {3.0, 4}}, {}, &res);
    };

    out.line = optimizeWith(reserve);
    if (preset.apexLen > 0 && preset.apexReserve > 0 && preset.holdSpan > 0) {
      // The spline couples neighbouring controls: tightening the corridor over
      // the apex also drags the line a few metres before it, which put the
      // s 131 entry back on the inside kerb. Solve the uniform-reserve line as
      // well and hold it before kApexHoldStart, handing over over kApexHoldSpan
      // metres, so the apex reserve only shapes the flick itself. Both solutions
      // are feasible at every node, so the blend is feasible too.
      // The hold and the trim are the row's own geometry now: pebble-hill's
      // absolute metres below are that row's values, and survey writes the same
      // offsets from each circuit's apex window.
      const double holdStart = preset.holdStart;
      const double holdSpan = preset.holdSpan;
      // The wide approach arrives at the flick with more inside drift than a
      // tight one (measured: 0.64 m of cut against 0.30 m when the entry line
      // ran 6 cm further in), so ease the held entry line a couple of cm in
      // over 128-136 m, ending before the hand-over. That node's margin is
      // 0.21 m, and a trim costs ~4x its depth there, so 2-3 cm still leaves
      // more than 0.08 m.
      // Depth: 16 alternating Race drives at 0.15 (8 per depth, one session)
      // left the two indistinguishable -- 2 cm mean 27.351 s (median 27.344,
      // flick min 0.53 m, pinch 0.027 m) against 3 cm 27.380 s (27.352, 0.55 m,
      // 0.036 m), paired mean delta -0.029 s, sd 0.154, p 0.61. That gap sits
      // well inside the 0.26-0.31 s lap spread within either depth, so the
      // depth is inconclusive; 3 cm ships because it buys the wider flick
      // margin and the larger pinch for the same lap time.
      const double trimFrom = preset.trimFrom, trimFull = preset.trimFull;
      const double trimBack = preset.trimBack, trimTo = preset.trimTo;
      const r2w::Line plain = optimizeWith(uniform);
      std::vector<double> z = out.line.z;
      for (int i = 0; i < track.n; i++) {
        const double s = i * track.ds;
        if (s < holdStart + holdSpan) {
          double t = (s - holdStart) / holdSpan;
          if (t < 0) t = 0;
          if (t > 1) t = 1;
          t = t * t * (3 - 2 * t);
          z[i] = plain.z[i] + t * (out.line.z[i] - plain.z[i]);
        }
        if (trimTo > trimFrom && s > trimFrom && s < trimTo) {
          double w = 1.0;
          if (s < trimFull) {
            const double u = (s - trimFrom) / (trimFull - trimFrom);
            w = u * u * (3 - 2 * u);
          } else if (s > trimBack) {
            const double u = (trimTo - s) / (trimTo - trimBack);
            w = u * u * (3 - 2 * u);
          }
          z[i] -= preset.trimDepth * w;
        }
      }
      const double objective = out.line.objectiveTime;
      out.line = r2w::buildLine(track, z, r2w::prepare(track, CLEARANCE, &reserve));
      out.line.objectiveTime = objective;
      if (verbose)
        std::printf("\napex reserve hold: plain line before s %.1f m, blend over %.1f m\n", holdStart,
                    holdSpan);
    }
    out.halfL.assign(track.n, 0.0);
    out.halfR.assign(track.n, 0.0);
    for (int i = 0; i < track.n; i++) {
      out.halfL[i] = track.halfL.empty() ? 0.5 * track.width[i] : track.halfL[i];
      out.halfR[i] = track.halfR.empty() ? out.halfL[i] : track.halfR[i];
    }
    // line.z is the line node's offset from the centreline node of the same
    // index along that node's left normal (buildLine puts it there), so it is
    // the exact same-index offset the asphalt readout needs; no projection.
    out.lineOff = out.line.z;
    out.line.kappa = r2w::curvature(out.line.x, out.line.y);
    out.line.hasKappa = true;
    out.pinch = 0;
    double peakK = -1.0;
    for (int i = 0; i < track.n; i++) {
      const double ak = std::fabs(out.line.kappa[i]);
      if (ak > peakK) {
        peakK = ak;
        out.pinch = i;
      }
    }
    // This arm's own clearance at that node, so the pair of numbers is a
    // like-for-like comparison of what each reserve leaves at the same corner.
    out.pinchClear =
        std::min(out.halfL[out.pinch] - out.lineOff[out.pinch], out.halfR[out.pinch] + out.lineOff[out.pinch]);
    // The flick window: the preset's stretch where the profile -- and the
    // follower's cap with it -- is lifted to the full grip. The cap's other job
    // (steering authority away from the switchback) is untouched because every
    // node outside the window keeps the preset's utilisation.
    std::vector<double> utilAt(static_cast<size_t>(out.line.n), preset.util);
    if (preset.flickLen > 0) {
      const double flickEnd = preset.flickStart + preset.flickLen;
      for (int i = 0; i < out.line.n; i++) {
        const double s = i * out.line.ds;
        if (s < preset.flickStart || s > flickEnd) continue;
        utilAt[i] = preset.flickUtil;
        if (out.flickLo < 0) out.flickLo = i;
        out.flickHi = i;
      }
    }
    out.utilAt = utilAt;
    base.latUtilNodes = &out.utilAt;
    out.fly = r2w::solveLap(out.line, grip.car, grip.surf, base);
    r2w::SolveOpts stand = base;
    stand.standing = true;
    out.stand = r2w::solveLap(out.line, grip.car, grip.surf, stand);
    out.audit = r2w::lineAudit(out.line);
    return true;
  } catch (const std::exception& e) {
    why = e.what();
    return false;
  }
}

// The physical invariants a solved plan has to satisfy, worst case over the
// flying and the standing profile. The solver's own guarantees are the limits:
// no node above the speed cap (1.3x top while boosting), no corner above the
// utilisation the solve was allowed to use, no segment braking harder than
// brakeDecel plus that segment's scrub, and a line inside the corridor. A
// non-finite value anywhere is a bug in the solve, not a slow lap.
// `drive --plan` reports this so test/tools/plan-invariants.sh can fail on the
// circuit that breaks one instead of leaving it to a live lap.
struct PlanAudit {
  bool measured = false;  // false when the plan carries no per-node curvature
  int nodes = 0;
  int nonFinite = 0;
  double maxUtil = 0;       // max v^2|kappa|/g over the lap (printed row)
  double utilCap = 0;       // the highest per-node utilisation the solve allowed
  // Grip is checked node by node, against that node's own cap: comparing the
  // lap's worst utilisation with the lap's *widest* cap (the flick window's
  // full-grip figure) would let a node outside the window hide behind it.
  double maxUtilFrac = 0;   // worst v^2|kappa|/g over its own node's cap
  int worstNode = -1;       // the node that set maxUtilFrac
  double worstNodeUtil = 0; // that node's utilisation
  double worstNodeCap = 0;  // and the cap it was solved at
  double maxSpeedFrac = 0;  // max v / (boost ? 1.3 * top : top)
  double maxBrakeFrac = 0;  // max implied braking / (brakeDecel + scrub)
  bool inside = true;
  double maxOffsetFrac = 0;
  int boostNodes = 0;
  double boostSeconds = 0;
  int boostUses = 0;
};

PlanAudit auditPlan(const LivePlan& plan, const GripState& grip, const DrivePreset& preset) {
  PlanAudit a;
  const int n = plan.line.n;
  a.nodes = n;
  a.inside = plan.audit.inside;
  a.maxOffsetFrac = plan.audit.maxOffsetFrac;
  const int segs = static_cast<int>(plan.line.seg.size());
  const std::vector<double>& kappa = plan.line.kappa;
  if (n <= 0 || static_cast<int>(kappa.size()) != n) return a;  // nothing measurable
  a.measured = true;
  const auto finite = [](double v) { return std::isfinite(v); };
  a.utilCap = std::max(preset.util, preset.flickUtil);
  if (static_cast<int>(plan.utilAt.size()) == n) {
    a.utilCap = 0;
    for (const double u : plan.utilAt) a.utilCap = std::max(a.utilCap, u);
  }
  // The cap each node was actually solved at: the plan's per-node table when it
  // carries one, otherwise the preset's uniform figure.
  const auto capAt = [&](int i) {
    if (static_cast<int>(plan.utilAt.size()) == n) return plan.utilAt[i];
    return preset.util;
  };
  for (int i = 0; i < n; i++) {
    if (!finite(plan.line.x[i]) || !finite(plan.line.y[i])) a.nonFinite++;
    if (i < static_cast<int>(plan.line.z.size()) && !finite(plan.line.z[i])) a.nonFinite++;
    if (i < static_cast<int>(plan.lineOff.size()) && !finite(plan.lineOff[i])) a.nonFinite++;
  }
  const double g = std::max(1e-9, grip.grip);
  const double top = std::max(1e-9, grip.car.topSpeed * grip.surf.topMul);
  const double brake = std::max(1e-9, grip.car.brakeDecel);
  auto scan = [&](const r2w::Profile& p, bool standing) {
    int boostNodes = 0;
    for (int i = 0; i < n; i++) {
      if (!finite(p.v[i]) || !finite(p.steer[i]) || !finite(p.throttle[i]) ||
          !finite(p.brake[i]))
        a.nonFinite++;
      if (!finite(p.v[i])) continue;
      const double util = p.v[i] * p.v[i] * std::fabs(kappa[i]) / g;
      a.maxUtil = std::max(a.maxUtil, util);
      const double cap = capAt(i);
      const double frac = util / std::max(1e-9, cap);
      if (frac > a.maxUtilFrac) {
        a.maxUtilFrac = frac;
        a.worstNode = i;
        a.worstNodeUtil = util;
        a.worstNodeCap = cap;
      }
      a.maxSpeedFrac = std::max(a.maxSpeedFrac, p.v[i] / (p.boost[i] ? top * 1.3 : top));
      if (p.boost[i]) boostNodes++;
    }
    for (int i = 0; i < n; i++) {
      const int j = (i + 1) % n;
      // A standing plan starts at rest and crosses the finish line at speed,
      // so its last segment is not a braking segment.
      if (standing && i == n - 1) continue;
      if (!finite(p.v[i]) || !finite(p.v[j])) continue;
      const double seg = i < segs ? plan.line.seg[i] : plan.line.ds;
      if (!(seg > 0)) continue;
      const double implied = (p.v[j] * p.v[j] - p.v[i] * p.v[i]) / (2 * seg);
      if (implied >= 0 || !finite(implied)) continue;
      const double u = std::min(1.0, p.v[j] * p.v[j] * std::fabs(kappa[j]) / g);
      a.maxBrakeFrac = std::max(a.maxBrakeFrac, -implied / (brake + u * u));
    }
    a.boostNodes = std::max(a.boostNodes, boostNodes);
    a.boostSeconds = std::max(a.boostSeconds, p.stats.boostSeconds);
    a.boostUses = std::max(a.boostUses, p.stats.boostUses);
  };
  scan(plan.fly, false);
  scan(plan.stand, true);
  return a;
}

// A reserve wider than the corridor allows was clamped inside solveLivePlan:
// say so, and pin the applied value into the preset so the printed row and the
// JSON name the reserve that actually ran.
void reportReserveClamp(const LivePlan& plan, DrivePreset& preset) {
  if (plan.reserve >= plan.reserveAsked - 1e-9) return;
  std::printf("  reserve %.2f m is wider than the corridor allows: using the widest offset that "
              "fits, %.2f m (tightest at s %.1f m)\n",
              plan.reserveAsked, plan.reserve, plan.clampS);
  preset.reserve = plan.reserve;
}

// The flick-cap bind metric, shared by `survey` and `drive` so the definition
// and the 0.10 m/s threshold cannot drift between them.
//
// A window only exists to raise the follower's per-node cap, so it can only
// help where that cap is the node's limit. Lifting a cap the car never reaches
// changes nothing: the window is inert, and writing it would claim a lift the
// live follower never uses. At each node inside the window, take the uniform
// cap's own corner limit and the speed the plan actually ran there: the excess
// over that limit, bounded by the flick limit the window allows, is the lift
// the plan consumed. The peak of that excess is what the window bought.
FlickBind measureFlickBind(const std::vector<double>& kappa, const std::vector<double>& v, int n,
                           double ds, double from, double to, double grip, double util,
                           double flickUtil, double maxSteerDeg, double topSpeed, double topMul) {
  FlickBind out;
  const int count = std::min({n, static_cast<int>(kappa.size()), static_cast<int>(v.size())});
  const double topCap = topSpeed * topMul * 1.3;
  const double omega = maxSteerDeg * PI / 180.0;
  for (int i = 0; i < count; i++) {
    const double s = i * ds;
    if (s < from || s > to) continue;
    const double k = std::max(std::fabs(kappa[i]), 1e-6);
    const double steerCap = omega / k;
    const double baseLimit = std::min({steerCap, std::sqrt(grip * util / k), topCap});
    const double flickLimit = std::min({steerCap, std::sqrt(grip * flickUtil / k), topCap});
    const double gain = std::min(v[i], flickLimit) - baseLimit;
    if (gain > out.peak) {
      out.peak = gain;
      out.at = s;
    }
  }
  out.binds = out.peak >= kFlickBindGain;
  return out;
}

// ------------------------------------------------------------------ survey
// Derives one track row per circuit in the fixture, offline. The geometry a
// daily circuit needs is not a guess: solve the uniform-cap line, compare its
// profile with the same line at full grip, and the stretch where the cap costs
// the most speed is where the follower cannot rotate -- that is the flick
// window. The lift starts at the turn-in apex (the slowest node of that
// stretch) and runs to its exit; the apex reserve window sits 1.5 m before that
// apex and is 3 m long; the hold and the approach trim are offsets from the
// apex window, exactly the relationship the measured pebble-hill row has.
//
// The row is written with confidence=derived: offline geometry has no live
// drift measurement, so it is a starting point for `drive`, not a claim.
struct SurveyArgs {
  std::string fixture;
  std::string out;
  int jobs = 0;
  bool diff = false;  // report what overwriting the store would change; write nothing
  bool json = false;
  // Set when the diff is run as another command's gate (`drive --save-triple`):
  // the per-circuit table and run summary belong to a survey run, not that log.
  bool quiet = false;
};

struct SurveyRow {
  std::string id;
  std::string geo;  // fixture record digest, written as geo= on the row
  int n = 0;
  double flickStart = 0, flickLen = 0, apexStart = 0, apexLen = 0, apexReserve = 0;
  double baseFly = 0, baseStand = 0, candFly = 0, candStand = 0;
  // How much speed the raised cap actually bought at the best window node,
  // from the uniform cap's own corner limit there (m/s). 0 means the window
  // was never the limit and the lift went unused.
  double bindGain = 0, bindNodeS = 0;
  bool inside = true, windowed = false, hasApex = false, binds = false;
  std::string note;
};

// `survey` rebuilds the whole file from geometry, but a `triple` row is a live
// measurement it cannot produce: carry every one over verbatim, together with
// the comment block written directly above it, so regenerating the file cannot
// drop a calibration.
std::string preservedTriples(const std::string& path) {
  std::ifstream f(path);
  if (!f) return {};
  std::string keep, pending, line;
  while (std::getline(f, line)) {
    // A CRLF store would otherwise carry the '\r' into the rewritten file,
    // mixing endings in a file survey writes as LF.
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const auto first = line.find_first_not_of(" \t");
    if (first == std::string::npos) {
      pending.clear();
      continue;
    }
    if (line[first] == '#') {
      pending += line + "\n";
      continue;
    }
    std::istringstream is(line);
    std::string kind;
    is >> kind;
    if (kind == "triple") {
      if (!keep.empty()) keep += "\n";
      keep += pending + line + "\n";
    }
    // A comment block belongs to the row that follows it; a weather, tyre or
    // track row takes its own with it.
    pending.clear();
  }
  return keep;
}

// Store text with every line ending folded to '\n'. A Windows checkout hands
// this tool a CRLF presets.txt (core.autocrlf, which actions/checkout sets)
// while survey writes LF, and comparing raw lines then reports every track row
// as changed with every field identical -- the diff gate could never see a
// real drift behind it. Line endings are not preset data, so they are folded
// once here and every reader of the store sees the same text on both platforms.
std::string normalizeStoreText(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); i++) {
    if (text[i] != '\r') {
      out += text[i];
      continue;
    }
    // CRLF collapses to the LF that follows; a lone CR is a line break too.
    if (i + 1 < text.size() && text[i + 1] == '\n') continue;
    out += '\n';
  }
  return out;
}

std::string surveyReadFile(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return {};
  return normalizeStoreText(
      std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()));
}

// The `triple` rows of a store, verbatim and in file order. Used to prove a
// rewrite kept every measurement before it is allowed to replace the file.
std::vector<std::string> surveyTripleLines(const std::string& text) {
  std::vector<std::string> out;
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) {
    const auto first = line.find_first_not_of(" \t");
    if (first == std::string::npos || line[first] == '#') continue;
    std::istringstream is(line);
    std::string kind;
    is >> kind;
    if (kind == "triple") out.push_back(line);
  }
  return out;
}

// The `track` row survey writes for a solved circuit, without the newline.
std::string surveyRowText(const SurveyRow& r) {
  std::ostringstream o;
  o << "track " << r.id << " util=" << fmt("%.2f", LATERAL_UTIL)
    << " reserve=" << fmt("%.2f", INSIDE_RESERVE) << " flickUtil=1.00 flickStart="
    << fmt("%.1f", r.flickStart) << " flickLen=" << fmt("%.1f", r.flickLen);
  if (r.hasApex) {
    o << " apexReserve=" << fmt("%.2f", r.apexReserve) << " apexStart=" << fmt("%.1f", r.apexStart)
      << " apexLen=" << fmt("%.1f", r.apexLen) << " holdStart=" << fmt("%.1f", r.apexStart - 8.0)
      << " holdSpan=2.0" << " trimFrom=" << fmt("%.1f", r.apexStart - 16.0)
      << " trimFull=" << fmt("%.1f", r.apexStart - 13.5) << " trimBack=" << fmt("%.1f", r.apexStart - 10.5)
      << " trimTo=" << fmt("%.1f", r.apexStart - 8.0) << " trimDepth=0.03";
  }
  // geo goes before confidence: that is the order the store already uses, so a
  // rewrite leaves every row byte-identical.
  o << " geo=" << r.geo << " confidence=derived";
  return o.str();
}

// Writes the refreshed store, but never at the cost of a measurement: the
// previous file is copied to <path>.bak first, and the rewrite is refused
// unless every triple line it held survives verbatim and in the same order.
// 0 = written, 1 = already identical (left untouched), 2 = refused (err set).
// `backup`, if given, receives the .bak path a backup was actually taken to;
// the caller prints the progress line, so a test that drives this writer
// through a fault table stays quiet.
int writeSurveyStore(const std::string& path, const std::string& next, std::string& err,
                     const StoreIo* io = nullptr, std::string* backup = nullptr) {
  // Every write this store makes goes through `put`, so the selftest can fail
  // the backup or the store write itself, not just a bare writeAll.
  auto put = [&](const std::string& p, const std::string& t) {
    return io ? writeAllWith(p, t, *io) : writeAll(p, t);
  };
  const std::string prev = surveyReadFile(path);
  if (prev == next) return 1;
  const std::vector<std::string> before = surveyTripleLines(prev);
  const std::vector<std::string> after = surveyTripleLines(next);
  if (before != after) {
    err = std::to_string(before.size()) + " triple row(s) in " + path + " but " +
          std::to_string(after.size()) + " in the rewrite -- a measured triple would be dropped";
    return 2;
  }
  if (!prev.empty()) {
    rotateBackups(path);
    const std::string bak = path + ".bak";
    if (!put(bak, prev)) {
      err = "cannot back up " + path + " -> " + bak;
      return 2;
    }
    if (backup) *backup = bak;
  }
  if (!put(path, next)) {
    err = "cannot write " + path;
    return 2;
  }
  return 0;
}

struct SurveyDiff {
  int unchanged = 0, changed = 0, added = 0, removed = 0, triples = 0;
};

// `survey --diff`: the rows this run would write against the store's current
// `track` rows. A dry run -- nothing is written and no backup is taken.
// `quiet` suppresses the report itself; the selftest drives this path and must
// leave stdout alone when it runs under --json.
int runSurveyDiff(const std::string& path, const std::vector<SurveyRow>& rows,
                  SurveyDiff* out = nullptr, bool quiet = false) {
  const std::string old = surveyReadFile(path);
  if (old.empty() && std::filesystem::exists(path)) {
    std::cerr << "survey --diff: cannot read " << path << "\n";
    return 2;
  }
  std::map<std::string, std::string> before;
  std::vector<std::string> order;
  {
    std::istringstream in(old);
    std::string line;
    while (std::getline(in, line)) {
      const auto first = line.find_first_not_of(" \t");
      if (first == std::string::npos || line[first] == '#') continue;
      std::istringstream is(line);
      std::string kind, id;
      is >> kind >> id;
      if (kind != "track" || id.empty()) continue;
      before[id] = line;
      order.push_back(id);
    }
  }
  std::map<std::string, std::string> after, skipped;
  for (const auto& r : rows) {
    if (!r.note.empty() && r.baseFly <= 0) {
      skipped[r.id] = "solve failed";
      continue;
    }
    bool measured = false;
    for (const auto& t : kMeasuredTracks) {
      if (t.id == r.id) measured = true;
    }
    if (measured) {
      skipped[r.id] = "measured row in the compiled defaults";
      continue;
    }
    if (!r.windowed) {
      skipped[r.id] = "no window";
      continue;
    }
    if (!r.binds) {
      skipped[r.id] = "window never binds";
      continue;
    }
    after[r.id] = surveyRowText(r);
  }
  auto fields = [](const std::string& line) {
    std::map<std::string, std::string> kv;
    std::istringstream is(line);
    std::string tok;
    while (is >> tok) {
      const auto eq = tok.find('=');
      if (eq != std::string::npos) kv[tok.substr(0, eq)] = tok.substr(eq + 1);
    }
    return kv;
  };
  if (!quiet)
    std::printf("survey --diff: %s%s\n", path.c_str(),
                old.empty() ? " (does not exist -- writing would create it)"
                            : " (dry run; writing would back it up to the same path plus .bak)");
  int added = 0, changed = 0, unchanged = 0, removed = 0;
  for (const auto& [id, text] : after) {
    const auto it = before.find(id);
    if (it == before.end()) {
      added++;
      if (!quiet) std::printf("  + %s\n", text.c_str());
      continue;
    }
    if (it->second == text) {
      unchanged++;
      continue;
    }
    changed++;
    if (quiet) continue;
    std::printf("  ~ %s:", id.c_str());
    const auto a = fields(text), b = fields(it->second);
    for (const auto& [k, v] : a) {
      const auto o = b.find(k);
      if (o == b.end()) std::printf(" %s=%s", k.c_str(), v.c_str());
      else if (o->second != v) std::printf(" %s %s -> %s", k.c_str(), o->second.c_str(), v.c_str());
    }
    for (const auto& [k, v] : b) {
      if (!a.count(k)) std::printf(" %s=-%s", k.c_str(), v.c_str());
    }
    std::printf("\n");
  }
  for (const auto& id : order) {
    if (after.count(id)) continue;
    removed++;
    const auto s = skipped.find(id);
    const std::string why = s == skipped.end() ? std::string() : " (" + s->second + ")";
    if (!quiet) std::printf("  - %s%s\n", id.c_str(), why.c_str());
  }
  const int triples = static_cast<int>(surveyTripleLines(old).size());
  if (out) {
    out->unchanged = unchanged;
    out->changed = changed;
    out->added = added;
    out->removed = removed;
    out->triples = triples;
  }
  if (!quiet) {
    std::printf(
        "survey --diff: %d unchanged, %d changed, %d added, %d removed track row(s), %d measured "
        "triple(s) preserved\n",
        unchanged, changed, added, removed, triples);
    if (changed == 0 && added == 0 && removed == 0)
      std::printf("survey --diff: no changes -- the store already matches this fixture\n");
  }
  return 0;
}

// What `survey` does with one circuit: the same decision the writing loop
// applies, named so the JSON report can state it without re-deriving it.
std::string surveyAction(const SurveyRow& r) {
  if (!r.note.empty() && r.baseFly <= 0) return "not-derived";
  for (const auto& t : kMeasuredTracks)
    if (t.id == r.id) return "measured";
  if (!r.windowed) return "no-window";
  if (!r.binds) return "inert";
  return "written";
}

int cmdSurvey(const SurveyArgs& args, r2w::JsonSink* sink) {
  const auto t0 = std::chrono::steady_clock::now();
  std::vector<r2w::TrackFixture> fx;
  try {
    fx = r2w::loadFixture(args.fixture);
  } catch (const std::exception& e) {
    if (sink) sink->fail(e.what());
    std::cerr << "survey: " << e.what() << "\n";
    return 2;
  }
  std::vector<SurveyRow> rows(fx.size());
  std::atomic<int> next{0};
  int jobs = args.jobs;
  if (jobs <= 0) {
    const unsigned hw = std::thread::hardware_concurrency();
    jobs = static_cast<int>(hw == 0 ? 4 : std::min<unsigned>(hw, 8));
  }

  auto worker = [&]() {
    for (;;) {
      const int i = next.fetch_add(1);
      if (i >= static_cast<int>(fx.size())) break;
      SurveyRow& r = rows[i];
      const r2w::TrackFixture& f = fx[i];
      r.id = f.track.id;
      r.geo = f.digest;
      r.n = f.track.n;
      try {
        GripState g;
        g.car = f.car;
        g.surf = f.surface;
        g.grip = g.car.latGrip * g.surf.grip * (g.surf.dirt ? g.car.dirtGrip : 1.0);
        DrivePreset base;
        base.track = r.id;
        base.weather = "dry";
        base.tyre = "soft";
        LivePlan bp;
        std::string why;
        if (!solveLivePlan(f.track, g, false, base, bp, why, false)) {
          r.note = "uniform plan failed: " + why;
          continue;
        }
        r.baseFly = bp.fly.time;
        r.baseStand = bp.stand.time;
        r.inside = bp.audit.inside;

        // Where the cap costs speed, on the line's own profile. 0.30 m/s is
        // above the numerical noise of the two solves and well below the dip
        // that made pebble-hill's car arrive at the sweep without rotation.
        r2w::SolveOpts full;
        full.useBoost = false;
        const r2w::Profile vf = r2w::solveLap(bp.line, g.car, g.surf, full);
        const int n = bp.line.n;
        const double ds = bp.line.ds;
        int lo = -1, hi = -1;
        double bestGain = 0;
        for (int j = 0; j < n;) {
          if (vf.v[j] - bp.fly.v[j] < 0.30) {
            j++;
            continue;
          }
          const int s0 = j;
          double gain = 0;
          while (j < n && vf.v[j] - bp.fly.v[j] >= 0.30) {
            gain += (vf.v[j] - bp.fly.v[j]) * ds;
            j++;
          }
          if (gain > bestGain) {
            bestGain = gain;
            lo = s0;
            hi = j;
          }
        }
        if (lo < 0 || (hi - lo) * ds < 3.0) {
          r.note = "the cap never costs enough speed for a window";
          r.candFly = r.baseFly;
          r.candStand = r.baseStand;
          continue;
        }
        int turnIn = lo;
        for (int j = lo; j < hi; j++) {
          if (bp.fly.v[j] < bp.fly.v[turnIn]) turnIn = j;
        }
        r.flickStart = turnIn * ds;
        r.flickLen = std::max(3.0, (hi - turnIn) * ds);
        r.apexStart = std::max(0.0, r.flickStart - 1.5);
        r.apexLen = 3.0;
        r.apexReserve = 0.60;

        auto attempt = [&](const DrivePreset& p, LivePlan& out) {
          std::string e;
          return solveLivePlan(f.track, g, false, p, out, e, false) && out.audit.inside;
        };
        DrivePreset cand = base;
        cand.flickUtil = 1.0;
        cand.flickStart = r.flickStart;
        cand.flickLen = r.flickLen;
        cand.apexReserve = r.apexReserve;
        cand.apexStart = r.apexStart;
        cand.apexLen = r.apexLen;
        cand.holdStart = std::max(0.0, r.apexStart - 8.0);
        cand.holdSpan = 2.0;
        cand.trimFrom = std::max(0.0, r.apexStart - 16.0);
        cand.trimFull = std::max(0.0, r.apexStart - 13.5);
        cand.trimBack = std::max(0.0, r.apexStart - 10.5);
        cand.trimTo = std::max(0.0, r.apexStart - 8.0);
        cand.trimDepth = 0.03;

        // The ladder: apex room plus lift, then lift alone, then no window.
        // Moving the corridor off the apex lengthens the line, and on most
        // circuits that costs more than the lift gains -- pebble-hill needed
        // the room because the car drifts inside, which offline geometry
        // cannot see, so a row that is quicker without it is the honest one.
        LivePlan cp;
        bool ok = attempt(cand, cp);
        r.hasApex = ok;
        if (!ok || cp.fly.time > r.baseFly + 1e-9) {
          r.hasApex = false;
          r.apexReserve = 0;
          cand.apexReserve = 0;
          cand.apexLen = 0;
          cand.holdSpan = 0;
          cand.trimDepth = 0;
          cp = LivePlan();
          ok = attempt(cand, cp);
        }
        if (ok && cp.fly.time <= r.baseFly + 1e-9) {
          r.windowed = true;
          r.candFly = cp.fly.time;
          r.candStand = cp.stand.time;
          r.inside = cp.audit.inside;
          const FlickBind fb =
              measureFlickBind(cp.line.kappa, cp.fly.v, cp.line.n, cp.line.ds, r.flickStart,
                               r.flickStart + r.flickLen, g.grip, base.util, cand.flickUtil,
                               g.car.maxSteerDeg, g.car.topSpeed, g.surf.topMul);
          r.bindGain = fb.peak;
          r.bindNodeS = fb.at;
          r.binds = fb.binds;
          if (!r.binds) r.note = "window never binds: the uniform cap is not the limit there";
        } else {
          r.candFly = r.baseFly;
          r.candStand = r.baseStand;
          r.flickStart = r.flickLen = r.apexStart = r.apexLen = r.apexReserve = 0;
          r.hasApex = false;
          r.note = ok ? "windowed line is slower than the uniform cap" : "windowed solve failed";
        }
      } catch (const std::exception& e) {
        r.note = e.what();
      }
    }
  };

  std::vector<std::thread> pool;
  for (int i = 0; i < jobs; i++) pool.emplace_back(worker);
  for (auto& th : pool) th.join();

  if (!args.quiet)
    std::printf(
        "track                    nodes   flick_m      apex_m    base_s   window_s    d_ms   bind_m  note\n");
  int solved = 0, windowed = 0, outside = 0, inert = 0;
  for (const auto& r : rows) {
    if (!r.note.empty() && r.baseFly <= 0) {
      if (!args.quiet)
        std::printf("%-24s %5d  ERROR: %s\n", r.id.c_str(), r.n, r.note.c_str());
      continue;
    }
    solved++;
    if (r.windowed) windowed++;
    if (r.windowed && !r.binds) inert++;
    if (!r.inside) outside++;
    if (!args.quiet)
      std::printf("%-24s %5d %8.1f %8.1f %9.4f %10.4f %7.1f %7.2f  %s\n", r.id.c_str(), r.n,
                  r.flickStart, r.apexStart, r.baseFly, r.candFly, 1000 * (r.candFly - r.baseFly),
                  r.bindGain, r.note.c_str());
  }

  auto rowsJson = [&]() {
    std::ostringstream o;
    o << '[';
    for (size_t i = 0; i < rows.size(); i++) {
      const SurveyRow& r = rows[i];
      if (i) o << ',';
      o << "{\"id\":" << r2w::jsonQuote(r.id) << ",\"nodes\":" << r.n
        << ",\"flickStart\":" << fmt("%.4f", r.flickStart)
        << ",\"flickLen\":" << fmt("%.4f", r.flickLen)
        << ",\"apexStart\":" << fmt("%.4f", r.apexStart)
        << ",\"apexLen\":" << fmt("%.4f", r.apexLen)
        << ",\"apexReserve\":" << fmt("%.4f", r.apexReserve)
        << ",\"baseFly\":" << fmt("%.6f", r.baseFly)
        << ",\"windowFly\":" << fmt("%.6f", r.candFly)
        << ",\"deltaMs\":" << fmt("%.4f", 1000 * (r.candFly - r.baseFly))
        << ",\"bindGain\":" << fmt("%.4f", r.bindGain)
        << ",\"windowed\":" << (r.windowed ? "true" : "false")
        << ",\"binds\":" << (r.binds ? "true" : "false")
        << ",\"inside\":" << (r.inside ? "true" : "false")
        << ",\"action\":" << r2w::jsonQuote(surveyAction(r))
        << ",\"note\":" << r2w::jsonQuote(r.note) << '}';
    }
    o << ']';
    return o.str();
  };
  auto jsonArray = [](const std::vector<std::string>& v) {
    std::string o = "[";
    for (size_t i = 0; i < v.size(); i++) {
      if (i) o += ',';
      o += r2w::jsonQuote(v[i]);
    }
    return o + "]";
  };
  if (args.diff) {
    SurveyDiff d;
    const int rc = runSurveyDiff(args.out, rows, &d);
    // A diff run is the pre-flight before a write, so it reports the same stale
    // markers the write would: everything in the store still has to name this
    // fixture to be safe to drive on.
    int stale = 0;
    std::vector<std::string> staleMsgs;
    const std::string staleErr = surveyStaleReport(args.out, fx, stale, staleMsgs);
    if (!staleErr.empty()) {
      if (sink) sink->fail("cannot read back " + args.out + ": " + staleErr);
      std::cerr << "survey: cannot read back " << args.out << ": " << staleErr << "\n";
      return 2;
    }
    if (stale)
      std::printf("survey: %d stale preset row(s) -- a marker or window no longer matches what "
                  "the store resolves\n",
                  stale);
    if (sink) {
      const auto t1 = std::chrono::steady_clock::now();
      std::ostringstream o;
      o << "{\"command\":\"survey\",\"fixture\":" << r2w::jsonQuote(args.fixture)
        << ",\"out\":" << r2w::jsonQuote(args.out) << ",\"diff\":true,\"circuits\":"
        << fx.size() << ",\"solved\":" << solved << ",\"windowed\":" << windowed
        << ",\"inert\":" << inert << ",\"outside\":" << outside << ",\"seconds\":"
        << fmt("%.3f", std::chrono::duration<double>(t1 - t0).count())
        << ",\"diffCounts\":{\"unchanged\":" << d.unchanged << ",\"changed\":" << d.changed
        << ",\"added\":" << d.added << ",\"removed\":" << d.removed
        << ",\"triples\":" << d.triples << "},\"stale\":" << jsonArray(staleMsgs)
        << ",\"rows\":" << rowsJson() << ",\"ok\":" << (stale == 0 ? "true" : "false")
        << "}";
      sink->emit(o.str());
    }
    return rc ? rc : (stale ? 1 : 0);
  }

  int storeState = -1;  // 0 written, 1 already identical, 2 refused
  if (!args.out.empty()) {
    // Read the triples out before truncating the file we are rewriting.
    const std::string keep = preservedTriples(args.out);
    std::ostringstream o;
    o << "# r2w_pilot survey -- " << args.fixture << "\n";
    o << "# One row per windowed circuit, derived offline from its own geometry;\n";
    o << "# a circuit with no window -- or with a window the uniform cap never reaches,\n";
    o << "# so the lift would go unused -- resolves to the fallback row and is not written.\n";
    o << "# confidence=derived: no live drift measurement yet. hold*/trim* are offsets\n";
    o << "# from this circuit's apex window; a measured row overrides this file.\n";
    o << "# geo=<digest>: the tracks.bin record this row was derived from (see\n";
    o << "# test/fixture/manifest.json). `drive` refuses a derived row whose geo no longer\n";
    o << "# matches the fixture, and `presets --fixture` reports it, so regenerating\n";
    o << "# tracks.bin cannot leave old metres in force; re-run survey to refresh them.\n\n";
    for (const auto& w : kWeatherPresets)
      o << "weather " << w.name << " utilMul=" << fmt("%.2f", w.utilMul)
        << " reserveAdd=" << fmt("%.2f", w.reserveAdd) << " flickMul=" << fmt("%.2f", w.flickMul)
        << "\n";
    for (const auto& t : kTyrePresets)
      o << "tyre " << t.compound << " utilMul=" << fmt("%.2f", t.utilMul)
        << " reserveAdd=" << fmt("%.2f", t.reserveAdd)         << " flickMul=" << fmt("%.2f", t.flickMul) << "\n";
    o << "\n";
    if (!keep.empty()) o << keep << "\n";
    for (const auto& r : rows) {
      if (!r.note.empty() && r.baseFly <= 0) {
        o << "# " << r.id << ": not derived (" << r.note << ")\n";
        continue;
      }
      bool measured = false;
      for (const auto& t : kMeasuredTracks) {
        if (t.id == r.id) measured = true;
      }
      if (measured) {
        o << "# " << r.id << ": measured row in the compiled defaults, not overwritten\n";
        continue;
      }
      // A circuit with no window resolves to exactly the fallback row, so
      // writing it would only repeat what the fallback already says.
      if (!r.windowed) {
        o << "# " << r.id << ": no window -- resolves to the fallback row, not written\n";
        continue;
      }
      // A window whose lift the plan never spent is noise, not a preset: the
      // live follower applies the same per-node cap, so it would spend it just
      // as little.
      if (!r.binds) {
        o << "# " << r.id << ": window never binds (peak lift " << fmt("%.2f", r.bindGain)
          << " m/s at s " << fmt("%.1f", r.bindNodeS)
          << ") -- cap unused, resolves to the fallback row, not written\n";
        continue;
      }
      o << surveyRowText(r) << "\n";
    }
    std::string err, backup;
    storeState = writeSurveyStore(args.out, o.str(), err, nullptr, &backup);
    if (!backup.empty())
      std::printf("survey: backed up %s -> %s\n", args.out.c_str(), backup.c_str());
    if (storeState == 2) {
      if (sink) sink->fail("survey: " + err);
      std::cerr << "survey: " << err << "\n";
      return 2;
    }
    if (storeState == 1)
      std::printf("survey: %s already matches this fixture -- left untouched\n", args.out.c_str());
  }

  // A value this run moved is reported here, not on the next `drive` or
  // `presets`: check every marker against the file just written, which is what
  // a re-survey resolves from now on.
  int stale = 0;
  std::vector<std::string> staleMsgs;
  const std::string staleErr = surveyStaleReport(args.out, fx, stale, staleMsgs);
  if (!staleErr.empty()) {
    std::cerr << "survey: cannot read back " << args.out << ": " << staleErr << "\n";
    return 2;
  }
  if (stale)
    std::printf("survey: %d stale preset row(s) -- a marker or window no longer matches what the store resolves\n",
                stale);

  const auto t1 = std::chrono::steady_clock::now();
  const double secs = std::chrono::duration<double>(t1 - t0).count();
  if (!args.quiet)
    std::printf(
        "\nsurvey: %d / %zu circuits solved, %d with a flick window (%d never bind, not written), "
        "%d outside the corridor, %.2f s\n",
        solved, fx.size(), windowed, inert, outside, secs);
  if (storeState == 0) std::printf("rows written: %s\n", args.out.c_str());
  if (sink) {
    std::ostringstream o;
    o << "{\"command\":\"survey\",\"fixture\":" << r2w::jsonQuote(args.fixture)
      << ",\"out\":" << r2w::jsonQuote(args.out) << ",\"diff\":false,\"circuits\":" << fx.size()
      << ",\"solved\":" << solved << ",\"windowed\":" << windowed << ",\"inert\":" << inert
      << ",\"outside\":" << outside << ",\"seconds\":" << fmt("%.3f", secs)
      << ",\"store\":" << storeState << ",\"stale\":" << jsonArray(staleMsgs)
      << ",\"rows\":" << rowsJson() << ",\"ok\":"
      << (solved == static_cast<int>(fx.size()) && outside == 0 && stale == 0 ? "true" : "false")
      << "}";
    sink->emit(o.str());
  }
  return solved == static_cast<int>(fx.size()) && outside == 0 && stale == 0 ? 0 : 1;
}

// ---------------------------------------------------------------- presets
struct PresetsArgs {
  std::string file;
  std::string fixture;
  bool json = false;
};

int cmdPresets(const PresetsArgs& a, r2w::JsonSink* sink) {
  std::string source;
  PresetStore s;
  try {
    s = loadPresetStore(a.file.empty() ? "presets/presets.txt" : a.file, source);
  } catch (const std::exception& e) {
    if (sink) sink->fail(e.what());
    std::cerr << "presets: " << e.what() << "\n";
    return 2;
  }
  std::printf("presets: %s\n", source.c_str());
  std::printf("  %zu track rows, %zu weather bands, %zu compounds, %zu triples\n", s.tracks.size(),
              s.weather.size(), s.tyres.size(), s.triples.size());
  for (const auto& t : s.tracks) {
    std::printf(
        "  track %-24s util %.2f reserve %.2f m  flick %.1f+%.1f m  apex %.1f+%.1f m @ %.2f m  "
        "hold %.1f+%.1f m  trim %.1f-%.1f m x %.2f  [%s]\n",
        t.id.c_str(), t.util, t.reserve, t.flickStart, t.flickLen, t.apexStart, t.apexLen,
        t.apexReserve, t.holdStart, t.holdSpan, t.trimFrom, t.trimTo, t.trimDepth,
        t.confidence.c_str());
  }
  for (const auto& t : s.triples) {
    std::string wit;
    for (const auto& kv : t.recorded) wit += " " + kv.first + "=" + fmt("%g", kv.second);
    if (!wit.empty()) wit = ", witness" + wit;
    std::printf("  triple %s/%s/%s: %zu field(s) overridden [%s]%s\n", t.track.c_str(),
                t.weather.c_str(), t.tyre.c_str(), t.values.size(), t.confidence.c_str(),
                wit.c_str());
  }
  const std::vector<std::string> lint = presetLint(s);
  for (const auto& why : lint) std::printf("  LINT: %s\n", why.c_str());
  // Without a drive, re-reading the markers here is the only offline catch: a
  // re-survey that moved a window must fail this run, not the next lap.
  std::vector<std::string> witnessMsgs;
  const int stale = reportStaleWitnesses(s, "  ", sink && a.json ? &witnessMsgs : nullptr);
  int staleDerived = 0, staleTriple = 0;
  std::vector<std::string> derivedMsgs, tripleMsgs;
  // The run that forgets `--fixture` is the one that most needs the offline
  // checks: without a fixture it cannot notice a re-survey that moved a value a
  // marker vouches for. The shipped fixture sits beside the store in a
  // checkout, so check against it by default. A missing default degrades to a
  // note (a store-only tree still reads back), while an explicit path that
  // cannot be read is the caller's mistake and fails.
  const std::string fxPath = a.fixture.empty() ? "test/fixture/tracks.bin" : a.fixture;
  std::vector<r2w::TrackFixture> fx;
  bool haveFixture = true;
  try {
    fx = r2w::loadFixture(fxPath);
  } catch (const std::exception& e) {
    if (!a.fixture.empty()) {
      if (sink) sink->fail(e.what());
      std::cerr << "presets: " << e.what() << "\n";
      return 2;
    }
    haveFixture = false;
    std::printf("\nfixture: %s (%s), skipped the marker and coverage checks\n", fxPath.c_str(),
                e.what());
  }
  int covCircuits = 0, covMeasured = 0, covDerived = 0, covFallback = 0;
  if (haveFixture) {
    staleDerived = reportStaleGeometry(s, fx, "  ", sink && a.json ? &derivedMsgs : nullptr);
    staleTriple =
        reportStaleTripleGeometry(s, fx, "  ", sink && a.json ? &tripleMsgs : nullptr);
    int measured = 0, derived = 0, fallback = 0;
    std::string list;
    for (const auto& f : fx) {
      const DrivePreset p = resolvePreset(s, f.track.id, 0.0, "soft", true);
      if (p.source == "measured" || p.source == "triple") measured++;
      else if (p.source == "derived") derived++;
      else {
        fallback++;
        if (list.size() < 240) list += " " + f.track.id;
      }
    }
    covCircuits = static_cast<int>(fx.size());
    covMeasured = measured;
    covDerived = derived;
    covFallback = fallback;
    std::printf("\ncoverage: %zu circuits x 3 weather x 3 compounds = %zu combinations\n", fx.size(),
                fx.size() * 9);
    std::printf("  track rows measured %d, derived %d, fallback %d\n", measured, derived, fallback);
    if (!list.empty()) std::printf("  no row yet:%s\n", list.c_str());
  }
  if (stale) {
    std::printf("\n%d stale witness(es): a survey moved a value a marker vouched for\n", stale);
  }
  if (staleDerived) {
    std::printf("\n%d stale derived row(s): re-run survey against the fixture each row names\n",
                staleDerived);
  }
  if (staleTriple) {
    std::printf("\n%d stale measured triple(s): re-measure on the fixture each names\n", staleTriple);
  }
  if (!lint.empty()) {
    std::printf("\n%zu row(s) the resolver would rewrite: fix the row or re-measure it\n",
                lint.size());
  }
  if (a.json && sink) {
    auto arr = [](const std::vector<std::string>& v) {
      std::string o = "[";
      for (size_t i = 0; i < v.size(); i++) {
        if (i) o += ',';
        o += r2w::jsonQuote(v[i]);
      }
      return o + "]";
    };
    std::ostringstream o;
    o << "{\"command\":\"presets\",\"file\":" << r2w::jsonQuote(source)
      << ",\"tracks\":" << s.tracks.size() << ",\"weather\":" << s.weather.size()
      << ",\"tyres\":" << s.tyres.size() << ",\"triples\":" << s.triples.size()
      << ",\"fixture\":" << r2w::jsonQuote(haveFixture ? fxPath : "")
      << ",\"lint\":" << arr(lint) << ",\"staleWitnesses\":" << arr(witnessMsgs)
      << ",\"staleDerivedRows\":" << arr(derivedMsgs)
      << ",\"staleMeasuredTriples\":" << arr(tripleMsgs);
    if (haveFixture)
      o << ",\"coverage\":{\"circuits\":" << covCircuits << ",\"measured\":" << covMeasured
        << ",\"derived\":" << covDerived << ",\"fallback\":" << covFallback << "}";
    o << ",\"ok\":" << (stale || staleDerived || staleTriple || !lint.empty() ? "false" : "true")
      << "}";
    sink->emit(o.str());
  }
  return stale || staleDerived || staleTriple || !lint.empty() ? 1 : 0;
}

// ---------------------------------------------------------------- fixture
struct FixtureArgs {
  std::string fixture = "test/fixture/tracks.bin";
  std::string manifest = "test/fixture/manifest.json";
  bool manifestSet = false;
  bool json = false;
};

// Trim the NUL padding the exporter writes into the 64-byte id field.
static std::string trimFixtureId(const std::string& s) {
  std::string out = s;
  while (!out.empty() && out.back() == '\0') out.pop_back();
  return out;
}

int cmdFixture(const FixtureArgs& a, r2w::JsonSink* sink) {
  // Read the raw bytes first: the total digest covers the whole file, and a
  // truncated file has to be reported as such rather than as a load error.
  std::ifstream raw(a.fixture, std::ios::binary);
  if (!raw) {
    if (sink) sink->fail("cannot open " + a.fixture);
    std::cerr << "fixture: cannot open " << a.fixture << "\n";
    return 2;
  }
  const std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(raw)),
                                         std::istreambuf_iterator<char>());
  std::vector<r2w::TrackFixture> fx;
  try {
    fx = r2w::loadFixture(a.fixture);
  } catch (const std::exception& e) {
    if (sink) sink->fail(e.what());
    std::cerr << "fixture: " << e.what() << "\n";
    return 1;
  }

  int problems = 0;
  std::vector<std::string> problemList;
  auto fail = [&](const std::string& msg) {
    std::printf("  FAIL: %s\n", msg.c_str());
    problemList.push_back(msg);
    problems++;
  };

  if (fx.empty()) fail("fixture holds no tracks");

  // Unique, non-empty ids.
  std::set<std::string> ids;
  for (const auto& f : fx) {
    const std::string id = trimFixtureId(f.track.id);
    if (id.empty()) fail("a track has an empty id");
    if (!ids.insert(id).second) fail("duplicate track id: " + id);
    if (f.track.n <= 0) fail(id + ": non-positive node count");
    if (f.track.ds <= 0) fail(id + ": non-positive spacing");
    if (f.track.length <= 0) fail(id + ": non-positive length");
    if (f.digest.size() != 16) fail(id + ": bad digest length");
  }

  const std::string totalDigest = r2w::digest64(bytes.data(), bytes.size());

  // Manifest cross-check, when a manifest is available.
  bool manifestChecked = false;
  std::ifstream mf(a.manifest);
  if (!mf) {
    if (a.manifestSet) {
      if (sink) sink->fail("cannot open " + a.manifest);
      std::cerr << "fixture: cannot open " << a.manifest << "\n";
      return 2;
    }
  } else {
    manifestChecked = true;
    std::string text((std::istreambuf_iterator<char>(mf)), std::istreambuf_iterator<char>());
    r2w::Json m;
    try {
      m = r2w::parseJson(text);
    } catch (const std::exception& e) {
      fail(std::string("cannot parse manifest: ") + e.what());
      m.type = r2w::Json::NUL;
    }
    if (m.type == r2w::Json::OBJ) {
      const r2w::Json* tracks = m.get("tracks");
      if (!tracks || tracks->type != r2w::Json::NUM) fail("manifest: missing/numeric tracks count");
      else if (static_cast<size_t>(tracks->number) != fx.size())
        fail("manifest tracks=" + std::to_string(static_cast<int>(tracks->number)) +
             " but fixture holds " + std::to_string(fx.size()));

      const r2w::Json* digest = m.get("digest");
      if (!digest || digest->type != r2w::Json::STR) fail("manifest: missing digest");
      else if (digest->string != totalDigest)
        fail("manifest digest " + digest->string + " != fixture digest " + totalDigest);

      const r2w::Json* nodeCounts = m.get("nodeCounts");
      if (!nodeCounts || nodeCounts->type != r2w::Json::ARR) fail("manifest: missing nodeCounts array");
      else {
        if (nodeCounts->array.size() != fx.size())
          fail("manifest nodeCounts has " + std::to_string(nodeCounts->array.size()) +
               " entries, fixture has " + std::to_string(fx.size()));
        for (size_t i = 0; i < fx.size() && i < nodeCounts->array.size(); i++) {
          if (nodeCounts->array[i].type != r2w::Json::NUM) {
            fail("manifest nodeCounts[" + std::to_string(i) + "] is not a number");
            continue;
          }
          if (static_cast<int>(nodeCounts->array[i].number) != fx[i].track.n)
            fail(trimFixtureId(fx[i].track.id) + ": node count " +
                 std::to_string(fx[i].track.n) + " != manifest " +
                 std::to_string(static_cast<int>(nodeCounts->array[i].number)));
        }
      }

      const r2w::Json* man = m.get("manifest");
      if (!man || man->type != r2w::Json::ARR) fail("manifest: missing manifest array");
      else {
        if (man->array.size() != fx.size())
          fail("manifest array has " + std::to_string(man->array.size()) +
               " entries, fixture has " + std::to_string(fx.size()));
        for (size_t i = 0; i < fx.size() && i < man->array.size(); i++) {
          const r2w::Json& e = man->array[i];
          if (e.type != r2w::Json::OBJ) { fail("manifest entry " + std::to_string(i) + " is not an object"); continue; }
          const r2w::Json* idj = e.get("id");
          const r2w::Json* nj = e.get("n");
          const r2w::Json* geoj = e.get("geo");
          const std::string id = trimFixtureId(fx[i].track.id);
          if (!idj || idj->type != r2w::Json::STR || idj->string != id)
            fail(id + ": manifest id mismatch (" + (idj && idj->type == r2w::Json::STR ? idj->string : std::string("?")) + ")");
          if (!nj || nj->type != r2w::Json::NUM || static_cast<int>(nj->number) != fx[i].track.n)
            fail(id + ": manifest n mismatch");
          if (!geoj || geoj->type != r2w::Json::STR || geoj->string != fx[i].digest)
            fail(id + ": manifest geo " + (geoj && geoj->type == r2w::Json::STR ? geoj->string : std::string("?")) +
                 " != fixture digest " + fx[i].digest);
        }
      }
    } else if (m.type != r2w::Json::NUL) {
      fail("manifest is not a JSON object");
    }
  }

  std::printf("fixture: %s\n", a.fixture.c_str());
  std::printf("  %zu tracks, %zu bytes, digest %s\n", fx.size(), bytes.size(), totalDigest.c_str());
  if (manifestChecked) {
    std::printf("  manifest: %s (%s)\n", a.manifest.c_str(), problems == 0 ? "OK" : "problems found");
  } else {
    std::printf("  manifest: not found (%s), skipped cross-check\n", a.manifest.c_str());
  }
  auto emitJson = [&]() {
    if (!sink) return;
    std::ostringstream o;
    o << "{\"command\":\"fixture\",\"fixture\":" << r2w::jsonQuote(a.fixture)
      << ",\"manifest\":" << r2w::jsonQuote(a.manifest)
      << ",\"tracks\":" << fx.size() << ",\"bytes\":" << bytes.size()
      << ",\"digest\":" << r2w::jsonQuote(totalDigest)
      << ",\"manifestChecked\":" << (manifestChecked ? "true" : "false") << ",\"problems\":[";
    for (size_t i = 0; i < problemList.size(); i++) {
      if (i) o << ',';
      o << r2w::jsonQuote(problemList[i]);
    }
    o << "],\"ok\":" << (problems == 0 ? "true" : "false") << "}";
    sink->emit(o.str());
  };
  if (problems) {
    std::printf("\n%d problem(s) in the fixture\n", problems);
    emitJson();
    return 1;
  }
  std::printf("fixture: OK\n");
  emitJson();
  return 0;
}

std::string numArrayJson(const std::vector<double>& v, const char* spec) {
  std::string s = "[";
  char buf[64];
  for (size_t i = 0; i < v.size(); i++) {
    std::snprintf(buf, sizeof(buf), spec, v[i]);
    if (i) s += ',';
    s += buf;
  }
  s += ']';
  return s;
}

std::string boolArrayJson(const std::vector<unsigned char>& v) {
  std::string s = "[";
  for (size_t i = 0; i < v.size(); i++) {
    if (i) s += ',';
    s += v[i] ? '1' : '0';
  }
  s += ']';
  return s;
}

// Only what the page controller reads: the solved speed profile (pedal target)
// and the boost schedule. The planner's steer/throttle/brake arrays are open
// loop reporting for the solver and are not pushed to the session.
std::string planSetJson(const r2w::Profile& p, double grip) {
  return "{\"grip\":" + fmt("%.4f", grip) + ",\"v\":" + numArrayJson(p.v, "%.3f") +
         ",\"boost\":" + boolArrayJson(p.boost) + "}";
}

// The whole control plan: racing-line nodes and their curvature for the
// feedforward and projection, the corridor limit, and the solved speed and
// boost schedule. A grid start uses the same profile (the pedal law holds full
// throttle from rest), so the standing profile stays offline.
std::string buildPlanJson(const LivePlan& plan, const GripState& grip) {
  return "{\"length\":" + fmt("%.4f", plan.line.length) + ",\"ds\":" + fmt("%.6f", plan.line.ds) +
         ",\"n\":" + std::to_string(plan.line.n) +
         ",\"maxRate\":" + fmt("%.4f", grip.car.maxSteerDeg * 3.14159265358979323846 / 180.0) +
         ",\"util\":" + fmt("%.3f", plan.util) +
         ",\"utilAt\":" + numArrayJson(plan.utilAt, "%.3f") +
         ",\"brakeDecel\":" + fmt("%.3f", grip.car.brakeDecel) +
         ",\"x\":" + numArrayJson(plan.line.x, "%.3f") + ",\"y\":" + numArrayJson(plan.line.y, "%.3f") +
         ",\"lim\":" + numArrayJson(plan.line.lim, "%.3f") +
         ",\"hl\":" + numArrayJson(plan.halfL, "%.3f") +
         ",\"hr\":" + numArrayJson(plan.halfR, "%.3f") +
         ",\"loff\":" + numArrayJson(plan.lineOff, "%.3f") +
         ",\"pinch\":" + std::to_string(plan.pinch) +
         ",\"pinchClear\":" + fmt("%.3f", plan.pinchClear) +
         ",\"kappa\":" + (plan.line.hasKappa ? numArrayJson(plan.line.kappa, "%.6f") : "[]") +
         ",\"sets\":{\"fly\":" + planSetJson(plan.fly, grip.grip) + "}}";
}

// Pulls the compiled track out of the live practice session over CDP, then
// (optionally) diffs it against the offline fixture and solves it here.
int cmdMap(const BrowserArgs& a) {
  std::string err;
  r2w::netInit(err);
  r2w::ChromeInstance inst;
  r2w::Cdp cdp;
  if (!startAndAttach(a, inst, cdp, err)) {
    std::cerr << "map: " << err << "\n";
    r2w::stopChrome(inst);
    return 1;
  }

  r2w::Json r;
  if (!a.url.empty()) {
    if (!cdp.call("Page.navigate", "{\"url\":" + r2w::jsonQuote(a.url) + "}", r, err)) {
      std::cerr << "map: " << err << "\n";
      r2w::stopChrome(inst);
      return 1;
    }
    std::cout << "navigated " << a.url << "\n";
  }
  if (!waitForAgent(cdp, 20000, err)) {
    std::cerr << "map: " << err << "\n";
    r2w::stopChrome(inst);
    return 1;
  }
  LiveWait live;
  waitForLive(a, cdp, "waiting for the practice session...", live);
  cdp.close();
  r2w::stopChrome(inst);
  if (!live.found) {
    std::cerr << "map: the practice session never appeared after " << live.clicks << " click(s)";
    if (!live.lastError.empty()) std::cerr << " (" << live.lastError << ")";
    std::cerr << "\n";
    return 1;
  }

  r2w::Track track;
  bool boost = false;
  std::string why;
  if (!parseDumpTrack(live.dump, track, boost, why)) {
    std::cerr << "map: " << why << "\n";
    return 1;
  }

  if (!writeAll(a.out, live.text)) {
    std::cerr << "map: cannot write " << a.out << "\n";
    return 1;
  }
  std::printf("live track: %s  nodes %d  ds %.4f  length %.4f  boost %s\n", track.id.c_str(), track.n,
              track.ds, track.length, boost ? "on" : "off");
  std::printf("wrote %s (%zu bytes)\n", a.out.c_str(), live.text.size());

  if (a.fixture.empty()) return 0;

  const std::vector<r2w::TrackFixture> fx = r2w::loadFixture(a.fixture);
  const r2w::TrackFixture* ref = nullptr;
  for (const auto& f : fx) {
    if (f.track.id == track.id) ref = &f;
  }
  if (!ref) {
    std::printf("fixture has no %s, nothing to compare or solve against\n", track.id.c_str());
    return 1;
  }

  GripState grip;
  if (!readGrip(live.dump, ref->car, boost, grip, why)) {
    std::printf("\nmap: %s\n", why.c_str());
    return 1;
  }

  // Geometry against the compiled fixture comes after the grip readout: a race
  // session samples its own geometry, so a count mismatch must not hide the
  // live car state.
  std::printf("\nreference (offline fixture, dry car/surface):\n");
  // A Race Mode session samples its own geometry (0.5 m posts) instead of the
  // practice-mode spacing the fixture was compiled at, so a count mismatch is
  // expected there: the plan then runs on the geometry the race actually uses.
  if (ref->track.n != track.n) {
    std::printf("  node count differs: live %d vs compiled %d, planning on the live geometry\n",
                track.n, ref->track.n);
    goto grip_ready;
  }
  {
  double dx = 0, dy = 0, dw = 0, dk = 0, dkFlip = 0;
  for (int i = 0; i < track.n; i++) {
    dx = std::max(dx, std::fabs(track.x[i] - ref->track.x[i]));
    dy = std::max(dy, std::fabs(track.y[i] - ref->track.y[i]));
    dw = std::max(dw, std::fabs(track.width[i] - ref->track.width[i]));
    const double d1 = std::fabs(track.kappa[i] - ref->track.kappa[i]);
    const double d2 = std::fabs(track.kappa[i] + ref->track.kappa[i]);
    dk = std::max(dk, d1);
    dkFlip = std::max(dkFlip, d2);
  }
  std::printf("  max |dx| %.3e  max |dy| %.3e  max |dwidth| %.3e  max |dkappa| %.3e (flipped %.3e)\n", dx, dy,
              dw, dk, dkFlip);
  std::printf("  ds %.6f vs %.6f   length %.6f vs %.6f\n", track.ds, ref->track.ds, track.length,
              ref->track.length);
  }

grip_ready:
  LivePlan plan;
  std::string presetSource;
  const PresetStore store =
      loadPresetStore(a.presets.empty() ? "presets/presets.txt" : a.presets, presetSource);
  std::printf("presets: %s\n", presetSource.c_str());
  const DrivePreset mp = resolvePreset(store, track.id, grip.wetness, grip.compound);
  std::printf("preset %s / %s / %s [%s]: util %.2f, apex reserve %.2f m, flick %.0f-%.0f m at util "
              "%.2f, flick apex +%.2f m at %.0f-%.0f m, hold %.0f+%.0f m, trim %.0f-%.0f m x %.2f\n",
              mp.track.c_str(), mp.weather.c_str(), mp.tyre.c_str(), mp.source.c_str(), mp.util,
              mp.reserve, mp.flickStart, mp.flickStart + mp.flickLen, mp.flickUtil, mp.apexReserve,
              mp.apexStart, mp.apexStart + mp.apexLen, mp.holdStart, mp.holdSpan, mp.trimFrom,
              mp.trimTo, mp.trimDepth);
  if (!solveLivePlan(track, grip, boost, mp, plan, why)) {
    std::printf("\nmap: %s\n", why.c_str());
    return 1;
  }

  std::printf("\nplan on the live geometry (live car, live tyre and wetness):\n");
  std::printf("  centreline  %8.4f s\n", plan.centre.time);
  std::printf("  racing line %8.4f s   (flying)\n", plan.fly.time);
  std::printf("  standing    %8.4f s   (from rest, +%.4f s)\n", plan.stand.time,
              plan.stand.time - plan.fly.time);
  std::printf("  max v^2*kappa/g  flying %.4f  standing %.4f   inside corridor: %s   max offset %.1f%%\n",
              plan.fly.stats.maxVKappaOverG, plan.stand.stats.maxVKappaOverG,
              plan.audit.inside ? "yes" : "NO", 100 * plan.audit.maxOffsetFrac);
  return 0;
}

// --------------------------------------------------------------- drive

// FNV-1a over the quantised node arrays: an identity for the solved plan that
// does not depend on the machine. The values are rounded to 1e-6 (the printed
// precision), so two builds that solve the same plan to that precision hash the
// same way. A digest mismatch while every node delta is inside the tolerance is
// a rounding tie, and plan-parity reports it as a note, not a failure.
std::string planDigest(const std::vector<double>& v, const std::vector<double>& offset,
                       const std::vector<double>& steer, const std::vector<double>& throttle) {
  uint64_t h = 1469598103934665603ULL;
  const auto mix = [&h](uint64_t x) {
    for (int b = 0; b < 8; b++) {
      h ^= (x >> (8 * b)) & 0xffu;
      h *= 1099511628211ULL;
    }
  };
  const auto field = [&mix](const std::vector<double>& a) {
    mix(a.size());
    for (const double x : a) {
      const int64_t q = std::isfinite(x) ? static_cast<int64_t>(std::llround(x * 1e6)) : INT64_MAX;
      mix(static_cast<uint64_t>(q));
    }
  };
  field(v);
  field(offset);
  field(steer);
  field(throttle);
  char buf[17];
  std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(h));
  return buf;
}

// `drive --plan`: the offline half of a drive. Resolve the preset from the
// store, check that its fixture provenance still describes the fixture, solve
// the plan on that fixture's geometry and print the row a clean lap would
// produce. No browser and no session, so the resolution path a live run uses
// can be checked first -- and without a game to attach to.
int drivePlan(const BrowserArgs& a, r2w::JsonSink* sink) {
  auto fail = [&](const std::string& why) {
    if (sink) sink->fail("drive --plan: " + why);
    std::cerr << "drive --plan: " << why << "\n";
    return 2;
  };
  if (a.track.empty()) return fail("--plan needs --track <course-id-or-name>");
  std::string fxPath = a.fixture;
  if (fxPath.empty() && std::filesystem::exists("test/fixture/tracks.bin"))
    fxPath = "test/fixture/tracks.bin";
  if (fxPath.empty()) return fail("--plan needs a fixture to plan on (--fixture)");
  std::vector<r2w::TrackFixture> fx;
  try {
    fx = r2w::loadFixture(fxPath);
  } catch (const std::exception& e) {
    return fail(std::string("cannot read the fixture: ") + e.what());
  }
  // <course-id-or-name>: an exact id wins; otherwise the same fuzzy match the
  // Time Trial picker uses, and a name two circuits answer to is an error
  // rather than a guess between them.
  const r2w::TrackFixture* f = nullptr;
  std::vector<const r2w::TrackFixture*> named;
  for (const auto& c : fx) {
    if (c.track.id == a.track) {
      f = &c;
      break;
    }
    if (courseMatches(a.track, c.track.id)) named.push_back(&c);
  }
  if (!f) {
    if (named.empty()) return fail("the fixture has no circuit " + a.track);
    if (named.size() > 1) {
      std::string ids;
      for (const auto* c : named) ids += (ids.empty() ? "" : ", ") + c->track.id;
      return fail("\"" + a.track + "\" names more than one circuit (" + ids +
                  ") -- use the exact id");
    }
    f = named[0];
  }

  std::string source;
  PresetStore store;
  try {
    store = loadPresetStore(a.presets.empty() ? "presets/presets.txt" : a.presets, source);
  } catch (const std::exception& e) {
    return fail(std::string("cannot load presets: ") + e.what());
  }

  std::printf("drive --plan: offline dry run on %s (no browser, no session)\n", fxPath.c_str());
  std::printf("presets: %s\n", source.c_str());
  std::printf("  track %s: %d nodes, ds %.4f, length %.4f, fixture %s\n", f->track.id.c_str(),
              f->track.n, f->track.ds, f->track.length, f->digest.c_str());

  DrivePreset preset = resolvePreset(store, f->track.id, bandWetness(a.weather), a.tyre);
  if (a.reserveSet) preset.reserve = a.reserve;
  clampPreset(preset);
  std::printf(
      "  preset %s / %s / %s [%s]: util %.2f, apex reserve %.2f m, flick %.0f-%.0f m at util "
      "%.2f, flick apex +%.2f m inside reserve at %.0f-%.0f m, hold %.0f+%.0f m, trim %.0f-%.0f "
      "m x %.2f%s\n",
      preset.track.c_str(), preset.weather.c_str(), preset.tyre.c_str(), preset.source.c_str(),
      preset.util, preset.reserve, preset.flickStart, preset.flickStart + preset.flickLen,
      preset.flickUtil, preset.apexReserve, preset.apexStart, preset.apexStart + preset.apexLen,
      preset.holdStart, preset.holdSpan, preset.trimFrom, preset.trimTo, preset.trimDepth,
      a.reserveSet ? " (--reserve)" : "");
  if (!preset.geo.empty()) std::printf("  geo %s\n", preset.geo.c_str());
  if (!preset.witnessNote.empty())
    std::printf("  WARNING preset: %s\n", preset.witnessNote.c_str());

  const GeometryCheck geo = presetGeometryCheck(store, preset, fx);
  if (!geo.why.empty()) {
    std::printf("  STALE geometry: %s%s\n", geo.why.c_str(),
                geometryFix(geo.layer, fxPath).c_str());
  } else {
    std::printf("  geometry: the row and any measured triple name this fixture\n");
  }

  GripState g;
  g.car = f->car;
  g.surf = f->surface;
  g.grip = g.car.latGrip * g.surf.grip * (g.surf.dirt ? g.car.dirtGrip : 1.0);
  LivePlan plan;
  std::string why;
  const bool solved = solveLivePlan(f->track, g, false, preset, plan, why, false);
  if (!solved) {
    std::printf("  plan: %s\n", why.c_str());
    if (sink) sink->fail("cannot solve the preset on the fixture: " + why);
  } else {
    reportReserveClamp(plan, preset);
    std::printf("  plan on the fixture geometry (fixture car and surface):\n");
    std::printf("    centreline  %8.4f s\n", plan.centre.time);
    std::printf("    racing line %8.4f s   (flying)\n", plan.fly.time);
    std::printf("    standing    %8.4f s   (from rest, +%.4f s)\n", plan.stand.time,
                plan.stand.time - plan.fly.time);
    std::printf("    inside corridor: %s   max offset %.1f%%\n", plan.audit.inside ? "yes" : "NO",
                100 * plan.audit.maxOffsetFrac);
    const PlanAudit audit = auditPlan(plan, g, preset);
    std::printf(
        "    invariants: non-finite %d, grip %.3f/%.2f (worst node %d at %.3f/%.2f), speed "
        "%.3f of cap, braking %.3f of limit, boost %d node(s)\n",
        audit.nonFinite, audit.maxUtil, audit.utilCap, audit.worstNode, audit.worstNodeUtil,
        audit.worstNodeCap, audit.maxSpeedFrac, audit.maxBrakeFrac, audit.boostNodes);
  }
  std::printf("  row: %s\n", measuredTripleRow(preset, a.reserveSet).c_str());

  const bool ok = solved && geo.why.empty() && preset.witnessNote.empty();
  if (sink) {
    // The per-node plan as plain arrays: plan-invariants carries these into its
    // report so plan-parity can compare them node by node. `null` keeps the
    // document valid when the solve produced a non-finite node, which the
    // invariant sweep then fails on.
    const auto numArray = [](const std::vector<double>& xs) {
      std::string s = "[";
      for (size_t i = 0; i < xs.size(); i++) {
        if (i) s += ',';
        s += std::isfinite(xs[i]) ? fmt("%.6f", xs[i]) : "null";
      }
      s += ']';
      return s;
    };
    std::ostringstream o;
    o << "{\"command\":\"drive\",\"plan\":true,\"fixture\":" << r2w::jsonQuote(fxPath)
      << ",\"file\":" << r2w::jsonQuote(source) << ",\"track\":" << r2w::jsonQuote(f->track.id)
      << ",\"weather\":" << r2w::jsonQuote(preset.weather)
      << ",\"tyre\":" << r2w::jsonQuote(preset.tyre)
      << ",\"source\":" << r2w::jsonQuote(preset.source)
      << ",\"geo\":" << r2w::jsonQuote(preset.geo)
      << ",\"preset\":{\"util\":" << fmt("%.4f", preset.util)
      << ",\"reserve\":" << fmt("%.4f", preset.reserve)
      << ",\"flickUtil\":" << fmt("%.4f", preset.flickUtil)
      << ",\"flickStart\":" << fmt("%.4f", preset.flickStart)
      << ",\"flickLen\":" << fmt("%.4f", preset.flickLen)
      << ",\"apexReserve\":" << fmt("%.4f", preset.apexReserve)
      << ",\"apexStart\":" << fmt("%.4f", preset.apexStart)
      << ",\"apexLen\":" << fmt("%.4f", preset.apexLen)
      << ",\"holdStart\":" << fmt("%.4f", preset.holdStart)
      << ",\"holdSpan\":" << fmt("%.4f", preset.holdSpan)
      << ",\"trimFrom\":" << fmt("%.4f", preset.trimFrom)
      << ",\"trimFull\":" << fmt("%.4f", preset.trimFull)
      << ",\"trimBack\":" << fmt("%.4f", preset.trimBack)
      << ",\"trimTo\":" << fmt("%.4f", preset.trimTo)
      << ",\"trimDepth\":" << fmt("%.4f", preset.trimDepth) << "}"
      << ",\"witness\":" << r2w::jsonQuote(preset.witnessNote)
      << ",\"geometry\":" << r2w::jsonQuote(geo.why)
      << ",\"geometryLayer\":" << r2w::jsonQuote(geometryLayerName(geo.layer))
      << ",\"row\":" << r2w::jsonQuote(measuredTripleRow(preset, a.reserveSet));
    if (solved) {
      const PlanAudit audit = auditPlan(plan, g, preset);
      o << ",\"plan\":{\"centre\":" << fmt("%.6f", plan.centre.time) << ",\"fly\":"
        << fmt("%.6f", plan.fly.time) << ",\"stand\":" << fmt("%.6f", plan.stand.time)
        << ",\"inside\":" << (plan.audit.inside ? "true" : "false")
        << ",\"maxOffsetFrac\":" << fmt("%.6f", plan.audit.maxOffsetFrac) << "}"
        << ",\"audit\":{\"measured\":" << (audit.measured ? "true" : "false")
        << ",\"nodes\":" << audit.nodes << ",\"nonFinite\":" << audit.nonFinite
        << ",\"maxUtil\":" << fmt("%.6f", audit.maxUtil)
        << ",\"utilCap\":" << fmt("%.6f", audit.utilCap)
        << ",\"maxUtilFrac\":" << fmt("%.6f", audit.maxUtilFrac)
        << ",\"worstNode\":" << audit.worstNode
        << ",\"worstNodeUtil\":" << fmt("%.6f", audit.worstNodeUtil)
        << ",\"worstNodeCap\":" << fmt("%.6f", audit.worstNodeCap)
        << ",\"maxSpeedFrac\":" << fmt("%.6f", audit.maxSpeedFrac)
        << ",\"maxBrakeFrac\":" << fmt("%.6f", audit.maxBrakeFrac)
        << ",\"inside\":" << (audit.inside ? "true" : "false")
        << ",\"maxOffsetFrac\":" << fmt("%.6f", audit.maxOffsetFrac)
        << ",\"boostNodes\":" << audit.boostNodes
        << ",\"boostSeconds\":" << fmt("%.6f", audit.boostSeconds)
        << ",\"boostUses\":" << audit.boostUses << "}"
        << ",\"nodes\":{\"n\":" << plan.line.n
        << ",\"digest\":"
        << r2w::jsonQuote(planDigest(plan.fly.v, plan.lineOff, plan.fly.steer, plan.fly.throttle))
        << ",\"v\":" << numArray(plan.fly.v) << ",\"offset\":" << numArray(plan.lineOff)
        << ",\"steer\":" << numArray(plan.fly.steer)
        << ",\"throttle\":" << numArray(plan.fly.throttle) << "}";
    } else
      o << ",\"plan\":null,\"error\":" << r2w::jsonQuote(why);
    o << ",\"ok\":" << (ok ? "true" : "false") << "}";
    sink->emit(o.str());
  }
  return ok ? 0 : 1;
}

// `--save-triple`: what a clean lap's marker did to the store.
struct TripleSave {
  bool written = false, replaced = false, unchanged = false;
  std::string backup, error;
};

// `--save-triple`: a clean lap writes its marker into the store itself instead
// of handing back a line to paste. A store that is already stale is refused
// before anything is written -- that row was stale before the lap, so naming
// the save would send the user after the wrong fix. Otherwise the file is
// copied to <path>.bak first, and the rewritten store then has to pass the
// same `survey --diff` gate a hand edit is judged by -- it reloads, every
// derived row still names this fixture and no marker went stale -- or the
// backup is put back and nothing changed.
// Rotate the store's backup slots so a new save keeps the last few versions:
// path.bak holds the immediately previous store, .bak.1 the one before that,
// .bak.2 the oldest retained. Called before writing a fresh .bak.
static void rotateBackups(const std::string& path) {
  std::error_code ec;
  std::filesystem::remove(path + ".bak.2", ec);
  if (std::filesystem::exists(path + ".bak.1", ec))
    std::filesystem::rename(path + ".bak.1", path + ".bak.2", ec);
  if (std::filesystem::exists(path + ".bak", ec))
    std::filesystem::rename(path + ".bak", path + ".bak.1", ec);
}

TripleSave saveMeasuredTriple(const std::string& path, const std::string& key,
                              const std::string& row, const std::string& fixture,
                              const StoreIo* io = nullptr) {
  TripleSave out;
  // The backup, the store write and the rollback all go through `put`, so the
  // selftest can fail each of them and check the pair of files it leaves.
  auto put = [&](const std::string& p, const std::string& t) {
    return io ? writeAllWith(p, t, *io) : writeAll(p, t);
  };
  const std::string prev = surveyReadFile(path);
  bool replaced = false;
  const std::string next = tripleStoreText(prev, key, row, replaced);
  out.replaced = replaced;
  // Baseline: the staleness the gate would find in the store as it stands.
  // That is the gate's own report, and it only reads the store and the fixture
  // (re-deriving rows cannot make an existing marker stale), so it runs here
  // without a solve and without writing. A hit means the store was broken
  // before this lap, so the refusal names the store and leaves it -- and its
  // .bak -- alone. It runs before the no-op return too: a repeat lap must not
  // report success on a store that is already stale.
  std::vector<r2w::TrackFixture> fx;
  try {
    fx = r2w::loadFixture(fixture);
  } catch (const std::exception& e) {
    out.error = "cannot check the store against " + fixture + " before saving: " + e.what();
    return out;
  }
  int baseline = 0;
  std::vector<std::string> staleMsgs;
  const std::string staleErr = surveyStaleReport(path, fx, baseline, staleMsgs);
  if (!staleErr.empty()) {
    out.error = "cannot check the store against " + fixture + " before saving: " + staleErr;
    return out;
  }
  if (baseline > 0) {
    out.error = "the store was already stale before this save -- a survey --diff over it unchanged "
                "reports " +
                std::to_string(baseline) + " stale row(s) against " + fixture +
                " -- nothing was written; refresh the store first";
    return out;
  }
  if (prev == next) {
    out.written = true;
    out.unchanged = true;
    return out;
  }
  // Undo a write: put the old text back, or remove the file the save created
  // (never a directory or other object that merely shares the path).
  auto restore = [&] {
    if (!prev.empty()) return put(path, prev);
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec)) std::filesystem::remove(path, ec);
    return !ec;
  };
  const std::string bak = path + ".bak";
  if (!prev.empty()) {
    rotateBackups(path);
    if (!put(bak, prev)) {
      out.error = "cannot back up " + path + " -> " + bak;
      return out;
    }
    out.backup = bak;
  }
  if (!put(path, next)) {
    out.error = "cannot write " + path;
    restore();
    return out;
  }
  SurveyArgs sa;
  sa.fixture = fixture;
  sa.out = path;
  sa.diff = true;
  sa.quiet = true;
  const int rc = cmdSurvey(sa, nullptr);
  if (rc == 0) {
    out.written = true;
    return out;
  }
  const bool restored = restore();
  out.error = "the rewritten store failed the survey --diff check against " + fixture + " (exit " +
              std::to_string(rc) + ") -- " +
              (restored ? (prev.empty() ? "removed " + path : "restored " + path + " from " + bak)
                        : "URGENT: could not restore " + path + " from " + bak);
  return out;
}

// ------------------------------------------------- save-triple selftest
// Little-endian record writer for the one-circuit fixture below. The real
// tracks.bin is 1.4 MB and every `survey --diff` re-solves all 58 records, so
// gating against it would turn each of these checks into a survey run; a 20 m
// circle solves in milliseconds and is all the provenance gate needs.
void putU32le(std::string& s, unsigned v) {
  for (int i = 0; i < 4; i++) s += static_cast<char>((v >> (8 * i)) & 0xff);
}

void putF64le(std::string& s, double v) {
  char b[8];
  std::memcpy(b, &v, sizeof(b));
  s.append(b, sizeof(b));
}

// The record `loadFixture` reads: id, node count, ds, length, the car and
// surface the JS report used, then x/y/width/kappa. Same layout as
// sim/export-fixture.mjs, one circuit.
std::string selftestRingFixture() {
  const int n = 256;
  const double R = 20.0, circ = 2 * PI * R;
  std::string rec("selftest-ring");
  rec.append(64 - rec.size(), '\0');
  putU32le(rec, static_cast<unsigned>(n));
  putF64le(rec, circ / n);
  putF64le(rec, circ);
  for (double v : {14.6, 6.36, 8.37, 120.0, 24.0, 1.0, 0.2, 0.0}) putF64le(rec, v);
  for (double v : {1.0, 0.0, 1.0, 0.0}) putF64le(rec, v);
  for (int arr = 0; arr < 4; arr++)
    for (int i = 0; i < n; i++) {
      const double a = 2 * PI * i / n;
      putF64le(rec, arr == 0   ? R * std::cos(a)
                        : arr == 1 ? R * std::sin(a)
                        : arr == 2 ? 10.0
                                   : 1.0 / R);
    }
  std::string out("R2WTRK1\0", 8);
  putU32le(out, 1);
  return out + rec;
}

// The store paths `--save-triple` can take, on a store nothing else reads. Each
// case asserts the outcome *and* the file: a save that reports success but
// leaves the store changed in some other way is the failure these are for.
std::vector<SelftestCase> selftestSaveTriple() {
  std::vector<SelftestCase> out;
  auto add = [&](bool ok, std::string what, std::string detail) {
    out.push_back({ok, std::move(what), std::move(detail)});
  };
  std::error_code ec;
  std::filesystem::path dir;
  for (int i = 0; i < 8 && dir.empty(); i++) {
    const auto cand =
        std::filesystem::temp_directory_path() /
        ("r2w-selftest-save-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
         std::to_string(i));
    if (!std::filesystem::exists(cand, ec) && std::filesystem::create_directories(cand, ec)) dir = cand;
  }
  const auto cleanup = [&] {
    std::error_code e;
    std::filesystem::remove_all(dir, e);
  };
  if (dir.empty()) {
    add(false, "save-triple: a throwaway store directory can be created",
        std::filesystem::temp_directory_path().string());
    return out;
  }
  const std::string fxPath = (dir / "ring.bin").string();
  std::string digest;
  try {
    if (!writeAll(fxPath, selftestRingFixture())) throw std::runtime_error("cannot write " + fxPath);
    digest = r2w::loadFixture(fxPath).at(0).digest;
  } catch (const std::exception& e) {
    add(false, "save-triple: the one-circuit fixture loads", e.what());
    cleanup();
    return out;
  }

  const std::string track = "selftest-ring";
  const std::string storePath = (dir / "store.txt").string();
  const std::string drySoft = "triple " + track + "/dry/soft";
  if (!writeAll(storePath, "# a store with one marker\ntrack " + track + "\n" + drySoft +
                               " geo=" + digest + " confidence=measured\n")) {
    add(false, "save-triple: the throwaway store can be written", storePath);
    cleanup();
    return out;
  }
  std::string src;
  const DrivePreset dryPreset =
      resolvePreset(loadPresetStore(storePath, src), track, bandWetness("dry"), "soft", true);
  const std::string row = measuredTripleRow(dryPreset, true);

  // 1. The key already has a marker: the save must rewrite that one line, keep
  // every other line byte for byte, and leave the old store in <path>.bak.
  const TripleSave replaced = saveMeasuredTriple(storePath, track + "/dry/soft", row, fxPath);
  const std::string afterReplace = surveyReadFile(storePath);
  const auto replacedTriples = surveyTripleLines(afterReplace);
  add(replaced.written && replaced.replaced && !replaced.unchanged &&
          replaced.backup == storePath + ".bak",
      "save-triple: an existing key is replaced, not appended",
      replaced.written ? std::string("replaced=") + (replaced.replaced ? "1" : "0") +
                             " backup=" + replaced.backup
                       : replaced.error);
  add(afterReplace.rfind("# a store with one marker\ntrack " + track + "\n", 0) == 0 &&
          replacedTriples.size() == 1 && replacedTriples[0] == row &&
          surveyReadFile(storePath + ".bak") != afterReplace,
      "save-triple: a replace keeps every other line and backs the old store up", "");

  // 2. The same row again: nothing to write, so the file is untouched and no
  // backup is taken (a no-op must not clobber the good .bak from case 1).
  const std::string beforeAgain = surveyReadFile(storePath);
  const std::string bakBefore = surveyReadFile(storePath + ".bak");
  const TripleSave again = saveMeasuredTriple(storePath, track + "/dry/soft", row, fxPath);
  add(again.written && again.unchanged && again.backup.empty() &&
          surveyReadFile(storePath) == beforeAgain &&
          surveyReadFile(storePath + ".bak") == bakBefore,
      "save-triple: re-saving the same row writes nothing and keeps the .bak",
      again.error);

  // 3. A combination the store does not cover: the row joins the measured
  // block, and the gate the save runs has to accept the new row (a witness
  // that no longer resolves fails here, not on the next lap).
  const DrivePreset wetPreset =
      resolvePreset(loadPresetStore(storePath, src), track, bandWetness("wet"), "hard", true);
  const std::string wetRow = measuredTripleRow(wetPreset, false);
  const TripleSave added = saveMeasuredTriple(storePath, track + "/wet/hard", wetRow, fxPath);
  const std::string afterAddText = surveyReadFile(storePath);
  const auto afterAdd = surveyTripleLines(afterAddText);
  add(added.written && !added.replaced && afterAdd.size() == 2 && afterAdd[1] == wetRow,
      "save-triple: a new key joins the marked rows and passes the gate",
      added.written ? "triples=" + std::to_string(afterAdd.size()) : added.error);

  // 4. A store whose other marker names a fixture this is not: it was stale
  // before the save, so the save must refuse before writing anything and say
  // the row is pre-existing -- blaming the lap for a row it never touched
  // sends the user after the wrong fix.
  const std::string poisonPath = (dir / "poisoned.txt").string();
  const std::string poisoned = "# a marker from another fixture\ntrack " + track + "\n" + drySoft +
                               " geo=0000000000000000 confidence=measured\n";
  TripleSave refused;
  if (!writeAll(poisonPath, poisoned)) {
    add(false, "save-triple: the poisoned store can be written", poisonPath);
  } else {
    refused = saveMeasuredTriple(poisonPath, track + "/wet/hard", wetRow, fxPath);
    add(!refused.written && refused.error.find("already stale") != std::string::npos &&
            refused.error.find("survey --diff") != std::string::npos &&
            surveyReadFile(poisonPath) == poisoned &&
            !std::filesystem::exists(poisonPath + ".bak"),
        "save-triple: a store already stale before the save is refused, not blamed on it",
        refused.error);
  }

  // 5. The save's own row is what fails the gate (a marker naming another
  // fixture) on a store that was clean before: this one *is* the save's
  // failure, so the write is rolled back to the byte with its .bak intact.
  const std::string dirtyPath = (dir / "dirty.txt").string();
  const std::string clean = "# the store before the save\ntrack " + track + "\n";
  TripleSave rolled;
  if (!writeAll(dirtyPath, clean)) {
    add(false, "save-triple: the clean store can be written", dirtyPath);
  } else {
    const std::string wrongGeoRow =
        "triple " + track + "/wet/hard geo=0000000000000000 confidence=measured";
    rolled = saveMeasuredTriple(dirtyPath, track + "/wet/hard", wrongGeoRow, fxPath);
    add(!rolled.written && rolled.error.find("rewritten store failed") != std::string::npos &&
            surveyReadFile(dirtyPath) == clean &&
            surveyReadFile(dirtyPath + ".bak") == clean,
        "save-triple: a row that fails the gate is rolled back", rolled.error);
  }

  // 6. A path that cannot be written (its directory is absent): the save must
  // say so and leave no file behind, not report a drive that recorded nothing.
  const std::string noDir = (dir / "absent" / "store.txt").string();
  const TripleSave failed = saveMeasuredTriple(noDir, track + "/dry/soft", row, fxPath);
  add(!failed.written && failed.error.find("cannot write") != std::string::npos &&
          !std::filesystem::exists(noDir),
      "save-triple: an unwritable path is an error, not a silent success", failed.error);

  // 7. The baseline needs the fixture to tell a pre-existing stale row from the
  // save's own, so an unreadable fixture has to stop the save with its own
  // error rather than die inside the gate.
  const std::string beforeNoFx = surveyReadFile(storePath);
  const TripleSave noFx =
      saveMeasuredTriple(storePath, track + "/overcast/soft", row, (dir / "absent.bin").string());
  add(!noFx.written && noFx.error.find("before saving") != std::string::npos &&
          surveyReadFile(storePath) == beforeNoFx,
      "save-triple: an unreadable fixture stops the save before any write", noFx.error);

  // 8. A repeat lap whose row is already in the store writes nothing -- but it
  // must not report success on a stale store, which is why the check runs
  // before the no-op path.
  const std::string repeatPath = (dir / "repeat.txt").string();
  const std::string repeatStore =
      afterAddText + "triple " + track + "/overcast/hard geo=0000000000000000 confidence=measured\n";
  if (!writeAll(repeatPath, repeatStore)) {
    add(false, "save-triple: the repeat store can be written", repeatPath);
  } else {
    const TripleSave repeat = saveMeasuredTriple(repeatPath, track + "/wet/hard", wetRow, fxPath);
    add(!repeat.written && repeat.error.find("already stale") != std::string::npos &&
            surveyReadFile(repeatPath) == repeatStore,
        "save-triple: an unchanged row does not hide a store that was already stale", repeat.error);
  }

  cleanup();
  return out;
}

// ---------------------------------------------------- atomic-store faults
// writeAll promises that a failure at any step leaves the store exactly as it
// was -- never a truncated file, never a stray temp. Its syscalls sit in a
// table (StoreIo), so each one is failed in turn here and the real function is
// driven through it. A per-call counter proves the intended hook actually ran,
// so a case cannot pass because the injection was ignored.
struct StoreFaults {
  bool shortWrite = false, failSyncFile = false, failOpenDir = false;
  int failSyncDirAt = -1;  // 0-based call index; -1 = never
  int writeCalls = 0, syncFileCalls = 0, replaceCalls = 0, openCalls = 0, syncDirCalls = 0;
  // Fail a rename, picked by its destination so a store-level case can fail
  // the backup, the store write or the rollback specifically.
  // `failReplaceSkip` lets the first N matching calls through (a restore runs
  // after the store write it is undoing).
  std::string failReplaceTo;
  int failReplaceTimes = 0, failReplaceSkip = 0;
};

StoreFaults* gStoreFaults = nullptr;

size_t faultWrite(const void* buf, size_t size, size_t n, FILE* f) {
  if (!gStoreFaults) return storeIoWrite(buf, size, n, f);
  gStoreFaults->writeCalls++;
  if (gStoreFaults->shortWrite) return n > 0 ? n - 1 : 0;
  return storeIoWrite(buf, size, n, f);
}

int faultSyncFile(int fd) {
  if (!gStoreFaults) return storeIoSyncFile(fd);
  gStoreFaults->syncFileCalls++;
  if (gStoreFaults->failSyncFile) return -1;
  return storeIoSyncFile(fd);
}

int faultOpenDir(const char* dir) {
  if (!gStoreFaults) return storeIoOpenDir(dir);
  gStoreFaults->openCalls++;
  if (gStoreFaults->failOpenDir) return -1;
  return storeIoOpenDir(dir);
}

int faultSyncDir(int fd) {
  if (!gStoreFaults) return storeIoSyncDir(fd);
  const int i = gStoreFaults->syncDirCalls++;
  if (i == gStoreFaults->failSyncDirAt) return -1;
  return storeIoSyncDir(fd);
}

int faultReplace(const char* from, const char* to) {
  if (!gStoreFaults) return storeIoReplace(from, to);
  gStoreFaults->replaceCalls++;
  if (gStoreFaults->failReplaceTimes > 0 && gStoreFaults->failReplaceTo == to) {
    if (gStoreFaults->failReplaceSkip > 0)
      gStoreFaults->failReplaceSkip--;
    else {
      gStoreFaults->failReplaceTimes--;
      return -1;
    }
  }
  return storeIoReplace(from, to);
}

StoreIo faultIo() {
  StoreIo io = kStoreIo;
  io.write = faultWrite;
  io.syncFile = faultSyncFile;
  io.openDir = faultOpenDir;
  io.syncDir = faultSyncDir;
  io.replace = faultReplace;
  return io;
}

std::vector<SelftestCase> selftestStoreFaults() {
  std::vector<SelftestCase> out;
  auto add = [&](bool ok, std::string what, std::string detail) {
    out.push_back({ok, std::move(what), std::move(detail)});
  };
  std::error_code ec;
  std::filesystem::path dir;
  for (int i = 0; i < 8 && dir.empty(); i++) {
    const auto cand = std::filesystem::temp_directory_path() /
                      ("r2w-selftest-atomic-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                       "-" + std::to_string(i));
    if (!std::filesystem::exists(cand, ec) && std::filesystem::create_directories(cand, ec)) dir = cand;
  }
  if (dir.empty()) {
    add(false, "store: a throwaway directory can be created",
        std::filesystem::temp_directory_path().string());
    return out;
  }
  const std::string store = (dir / "store.txt").string();
  const std::string prev = "# the store before the write\ntriple t/dry/soft geo=0123456789abcdef\n";
  const std::string next = "# the store after the write\ntriple t/dry/soft geo=fedcba9876543210\n";

  auto readRaw = [&](const std::string& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream o;
    o << in.rdbuf();
    return o.str();
  };
  auto tempFiles = [&] {
    int n = 0;
    std::error_code e;
    for (const auto& ent : std::filesystem::directory_iterator(dir, e))
      if (ent.path().filename().string().find(".tmp.") != std::string::npos) n++;
    return n;
  };
  auto reset = [&] { return writeAll(store, prev); };

  // Installs the fault table for the duration of `run(io)`, so no case can
  // leave a fault armed for the next one.
  auto withFaults = [](StoreFaults& f, auto&& run) {
    StoreIo io = faultIo();
    gStoreFaults = &f;
    const auto r = run(io);
    gStoreFaults = nullptr;
    return r;
  };

  // One failing step: the write must report failure, the store must still hold
  // the old bytes, no temp may be left, and the intended hook must have run.
  auto failCase = [&](const std::string& what, StoreFaults faults, int StoreFaults::*ran) {
    if (!reset()) {
      add(false, what, "cannot restore the store before the case");
      return;
    }
    const bool wrote = withFaults(faults, [&](const StoreIo& io) {
      return writeAllWith(store, next, io);
    });
    const std::string raw = readRaw(store);
    const int temps = tempFiles();
    const bool ok = !wrote && raw == prev && temps == 0 && faults.*ran > 0;
    add(ok, what,
        ok ? "store=old (" + std::to_string(raw.size()) + " B), no temp left, hook ran"
           : "wrote=" + std::string(wrote ? "1" : "0") +
                 " bytes=" + std::to_string(raw.size()) +
                 " expect=" + std::to_string(prev.size()) +
                 " intact=" + (raw == prev ? "1" : "0") +
                 " temps=" + std::to_string(temps) +
                 " hook=" + std::to_string(faults.*ran));
  };

  // 1. A short fwrite: the temp is incomplete, so it must be dropped.
  {
    StoreFaults f;
    f.shortWrite = true;
    failCase("store: a short write leaves the old store byte-identical", f, &StoreFaults::writeCalls);
  }
  // 2. The file fsync failing after a complete fwrite is still a failure: the
  // bytes may be in page cache but not on disk.
  {
    StoreFaults f;
    f.failSyncFile = true;
    failCase("store: a failing file fsync leaves the old store byte-identical", f,
             &StoreFaults::syncFileCalls);
  }
#ifndef _WIN32
  // 3. The directory cannot be opened for the first fsync.
  {
    StoreFaults f;
    f.failOpenDir = true;
    failCase("store: a directory that cannot be opened leaves the old store byte-identical", f,
             &StoreFaults::openCalls);
  }
  // 4. The pre-rename directory fsync fails: the temp must not be renamed in.
  {
    StoreFaults f;
    f.failSyncDirAt = 0;
    failCase("store: a failing pre-rename directory fsync leaves the old store byte-identical", f,
             &StoreFaults::syncDirCalls);
  }
#endif
  // 5. The rename itself fails: the target was never touched, the temp goes.
  {
    StoreFaults f;
    f.failReplaceTo = store;
    f.failReplaceTimes = 1;
    failCase("store: a failing rename leaves the old store byte-identical", f,
             &StoreFaults::replaceCalls);
  }
#ifndef _WIN32
  // 6. The post-rename fsync fails. This is the one case where the target has
  // already been replaced, by design and in that order: the store must hold the
  // complete new text -- never a truncation -- and still no temp.
  if (!reset()) {
    add(false, "store: the post-rename fsync reports failure after a complete replace",
        "cannot restore the store before the case");
  } else {
    StoreFaults f;
    f.failSyncDirAt = 1;
    const bool wrote = withFaults(f, [&](const StoreIo& io) {
      return writeAllWith(store, next, io);
    });
    const std::string raw = readRaw(store);
    const int temps = tempFiles();
    const bool ok = !wrote && raw == next && temps == 0 && f.syncDirCalls >= 2;
    add(ok, "store: a failing post-rename fsync reports failure after a complete replace",
        ok ? std::string("store=new (") + std::to_string(raw.size()) + " B), no temp left"
           : "wrote=" + std::string(wrote ? "1" : "0") +
                 " new=" + (raw == next ? "1" : "0") +
                 " bytes=" + std::to_string(raw.size()) + " temps=" + std::to_string(temps) +
                 " syncDirCalls=" + std::to_string(f.syncDirCalls));
  }
#else
  add(true, "store: directory fsync faults are POSIX-only (write-through replace covers Windows)",
      "skipped on this platform");
#endif
  // 7. Control: with the table installed and no fault, the write goes through,
  // replaces the store with the complete new text and leaves no temp behind.
  if (!reset()) {
    add(false, "store: the fault table alone writes the new store", "cannot restore the store");
  } else {
    StoreFaults f;
    const bool wrote = withFaults(f, [&](const StoreIo& io) {
      return writeAllWith(store, next, io);
    });
    const std::string raw = readRaw(store);
    const int temps = tempFiles();
    const bool ok = wrote && raw == next && temps == 0;
    add(ok, "store: the fault table alone writes the new store and leaves no temp",
        ok ? std::string("store=new (") + std::to_string(raw.size()) + " B)"
           : "wrote=" + std::string(wrote ? "1" : "0") +
                 " new=" + (raw == next ? "1" : "0") +
                 " bytes=" + std::to_string(raw.size()) + " temps=" + std::to_string(temps));
  }

  // ------------------------------------- store-level writers
  // The same fault table, but the failure is aimed at one destination, so these
  // cases say which write failed: the backup, the store itself, or the rollback
  // that undoes a store the survey --diff gate rejected.
  const std::string fxPath = (dir / "ring.bin").string();
  bool haveFixture = false;
  std::string digest;
  try {
    haveFixture = writeAll(fxPath, selftestRingFixture());
    if (haveFixture) digest = r2w::loadFixture(fxPath).at(0).digest;
  } catch (const std::exception&) {
    haveFixture = false;
  }
  if (!haveFixture) {
    add(false, "store: the one-circuit fixture for the writer cases loads", fxPath);
  } else {
    const std::string track = "selftest-ring";
    const std::string base = "# the store before the save\ntrack " + track + "\n" +
                             "triple " + track + "/dry/soft geo=" + digest +
                             " confidence=measured\n";
    const std::string savePath = (dir / "save-write.txt").string();
    if (!writeAll(savePath, base)) {
      add(false, "store: the save fixture store can be written", savePath);
    }
    std::string src;
    const std::string wetRow = measuredTripleRow(
        resolvePreset(loadPresetStore(savePath, src), track, bandWetness("wet"), "hard", true),
        false);

    // 8. The store write fails after the backup: the backup must already hold
    // the old store, the store must still be the old bytes, no temp left.
    {
      StoreFaults f;
      f.failReplaceTo = savePath;
      f.failReplaceTimes = 1;
      const TripleSave r = withFaults(f, [&](const StoreIo& io) {
        return saveMeasuredTriple(savePath, track + "/wet/hard", wetRow, fxPath, &io);
      });
      const int temps = tempFiles();
      const bool ok = !r.written && r.error.find("cannot write") != std::string::npos &&
                      readRaw(savePath) == base && readRaw(savePath + ".bak") == base &&
                      temps == 0;
      add(ok, "store: a failing save leaves the store and its .bak byte-identical",
          ok ? "store=old, .bak=old, no temp left"
             : "written=" + std::string(r.written ? "1" : "0") +
                   " store_old=" + (readRaw(savePath) == base ? "1" : "0") +
                   " bak_old=" + (readRaw(savePath + ".bak") == base ? "1" : "0") +
                   " temps=" + std::to_string(temps) + " err=" + r.error);
    }
    // 9. The backup write fails: the store is untouched, and the backup it was
    // about to replace is rotated to .bak.1 rather than lost, with no temp left.
    {
      const std::string p = (dir / "save-backup.txt").string();
      const std::string oldBak = "# the previous backup\n";
      if (!writeAll(p, base) || !writeAll(p + ".bak", oldBak)) {
        add(false, "store: the backup case store can be written", p);
      } else {
        StoreFaults f;
        f.failReplaceTo = p + ".bak";
        f.failReplaceTimes = 1;
        const TripleSave r = withFaults(f, [&](const StoreIo& io) {
          return saveMeasuredTriple(p, track + "/wet/hard", wetRow, fxPath, &io);
        });
        const int temps = tempFiles();
        const bool ok = !r.written && r.error.find("cannot back up") != std::string::npos &&
                        readRaw(p) == base && !std::filesystem::exists(p + ".bak") &&
                        readRaw(p + ".bak.1") == oldBak && temps == 0;
        add(ok, "store: a failing backup keeps the store and rotates the old .bak to .bak.1",
            ok ? "store=old, .bak.1=previous, no temp left"
               : "written=" + std::string(r.written ? "1" : "0") +
                     " store_old=" + (readRaw(p) == base ? "1" : "0") +
                     " bak_gone=" + (std::filesystem::exists(p + ".bak") ? "0" : "1") +
                     " bak1_prev=" + (readRaw(p + ".bak.1") == oldBak ? "1" : "0") +
                     " temps=" + std::to_string(temps) + " err=" + r.error);
      }
    }
    // 10. The rollback itself fails: the store write went in, the gate rejected
    // it, and putting the old text back failed. The store then holds the
    // complete rejected text (never a truncation), .bak still holds the old
    // store, and the error says the restore failed.
    {
      const std::string p = (dir / "save-restore.txt").string();
      const std::string wrongRow =
          "triple " + track + "/wet/hard geo=0000000000000000 confidence=measured";
      bool replaced = false;
      const std::string attempted = tripleStoreText(base, track + "/wet/hard", wrongRow, replaced);
      if (!writeAll(p, base)) {
        add(false, "store: the rollback case store can be written", p);
      } else {
        StoreFaults f;
        f.failReplaceTo = p;
        f.failReplaceSkip = 1;  // the store write goes in; the rollback fails
        f.failReplaceTimes = 1;
        const TripleSave r = withFaults(f, [&](const StoreIo& io) {
          return saveMeasuredTriple(p, track + "/wet/hard", wrongRow, fxPath, &io);
        });
        const int temps = tempFiles();
        const bool ok = !r.written && r.error.find("URGENT") != std::string::npos &&
                        readRaw(p) == attempted && readRaw(p + ".bak") == base && temps == 0;
        add(ok, "store: a failing rollback keeps .bak byte-identical and the store complete",
            ok ? "store=rejected text (whole), .bak=old, no temp left"
               : "written=" + std::string(r.written ? "1" : "0") +
                     " store_rejected=" + (readRaw(p) == attempted ? "1" : "0") +
                     " bak_old=" + (readRaw(p + ".bak") == base ? "1" : "0") +
                     " temps=" + std::to_string(temps) + " err=" + r.error);
      }
    }

    // 11. survey --write's store write fails: it already took the backup, so
    // the store keeps the old bytes, the .bak holds them too, and no temp is
    // left.
    const std::string vPrev = "# survey store\ntriple t/dry/soft geo=0123456789abcdef\n";
    const std::string vNext =
        "# survey store\ntrack t util=1.00\ntriple t/dry/soft geo=0123456789abcdef\n";
    {
      const std::string p = (dir / "survey-write.txt").string();
      if (!writeAll(p, vPrev)) {
        add(false, "store: the survey case store can be written", p);
      } else {
        std::string err;
        StoreFaults f;
        f.failReplaceTo = p;
        f.failReplaceTimes = 1;
        const int rc = withFaults(f, [&](const StoreIo& io) {
          return writeSurveyStore(p, vNext, err, &io);
        });
        const int temps = tempFiles();
        const bool ok = rc == 2 && err.find("cannot write") != std::string::npos &&
                        readRaw(p) == vPrev && readRaw(p + ".bak") == vPrev && temps == 0;
        add(ok, "store: a failing survey write leaves the store and its .bak byte-identical",
            ok ? "store=old, .bak=old, no temp left"
               : "rc=" + std::to_string(rc) +
                     " store_old=" + (readRaw(p) == vPrev ? "1" : "0") +
                     " bak_old=" + (readRaw(p + ".bak") == vPrev ? "1" : "0") +
                     " temps=" + std::to_string(temps) + " err=" + err);
      }
    }
    // 12. survey --write's backup fails: nothing of the store changes and the
    // backup it would have replaced survives as .bak.1.
    {
      const std::string p = (dir / "survey-backup.txt").string();
      const std::string oldBak = "# older survey backup\n";
      if (!writeAll(p, vPrev) || !writeAll(p + ".bak", oldBak)) {
        add(false, "store: the survey backup case store can be written", p);
      } else {
        std::string err;
        StoreFaults f;
        f.failReplaceTo = p + ".bak";
        f.failReplaceTimes = 1;
        const int rc = withFaults(f, [&](const StoreIo& io) {
          return writeSurveyStore(p, vNext, err, &io);
        });
        const int temps = tempFiles();
        const bool ok = rc == 2 && err.find("cannot back up") != std::string::npos &&
                        readRaw(p) == vPrev && !std::filesystem::exists(p + ".bak") &&
                        readRaw(p + ".bak.1") == oldBak && temps == 0;
        add(ok, "store: a failing survey backup keeps the store and rotates the old .bak to .bak.1",
            ok ? "store=old, .bak.1=previous, no temp left"
               : "rc=" + std::to_string(rc) +
                     " store_old=" + (readRaw(p) == vPrev ? "1" : "0") +
                     " bak_gone=" + (std::filesystem::exists(p + ".bak") ? "0" : "1") +
                     " bak1_prev=" + (readRaw(p + ".bak.1") == oldBak ? "1" : "0") +
                     " temps=" + std::to_string(temps) + " err=" + err);
      }
    }
  }

  std::error_code e;
  std::filesystem::remove_all(dir, e);
  return out;
}

// `survey --diff` on the store a Windows checkout hands it. actions/checkout
// leaves core.autocrlf on, so presets/presets.txt is checked out CRLF while
// survey writes LF; comparing raw lines then reported every track row as
// changed with every field identical, which hid any real drift behind the
// noise. The case builds a store survey would write, copies it with CRLF
// endings, and requires both copies to diff as unchanged.
std::vector<SelftestCase> selftestSurveyDiffCrlf() {
  std::vector<SelftestCase> out;
  auto add = [&](bool ok, std::string what, std::string detail) {
    out.push_back({ok, std::move(what), std::move(detail)});
  };
  const std::string what =
      "survey --diff: a CRLF store reports the same unchanged rows as an LF one";

  std::error_code ec;
  std::filesystem::path dir;
  for (int i = 0; i < 8 && dir.empty(); i++) {
    const auto cand = std::filesystem::temp_directory_path() /
                      ("r2w-selftest-crlf-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                       "-" + std::to_string(i));
    if (!std::filesystem::exists(cand, ec) && std::filesystem::create_directories(cand, ec)) dir = cand;
  }
  if (dir.empty()) {
    add(false, what, "cannot create a throwaway directory for the two stores");
    return out;
  }

  // The two row shapes survey writes: one with an apex window, one without.
  SurveyRow flat;
  flat.id = "crlf-flat";
  flat.geo = "0123456789abcdef";
  flat.baseFly = 12.0;
  flat.flickStart = 40.0;
  flat.flickLen = 12.5;
  flat.windowed = true;
  flat.binds = true;
  SurveyRow apex = flat;
  apex.id = "crlf-apex";
  apex.geo = "fedcba9876543210";
  apex.hasApex = true;
  apex.apexReserve = 0.60;
  apex.apexStart = 38.5;
  apex.apexLen = 3.0;
  const std::vector<SurveyRow> rows = {flat, apex};

  const std::string lfText = "# a store survey wrote\n"
                             "weather dry utilMul=1.00 reserveAdd=0.00 flickMul=1.00\n"
                             "\n"
                             "triple crlf-flat/dry/soft geo=0123456789abcdef confidence=measured\n"
                             "\n" +
                             surveyRowText(flat) + "\n" + surveyRowText(apex) + "\n";
  std::string crlfText;
  crlfText.reserve(lfText.size() + 8);
  for (char ch : lfText) {
    if (ch == '\n') crlfText += '\r';
    crlfText += ch;
  }

  const std::string lfPath = (dir / "presets-lf.txt").string();
  const std::string crlfPath = (dir / "presets-crlf.txt").string();
  if (!writeAll(lfPath, lfText) || !writeAll(crlfPath, crlfText)) {
    add(false, what, "cannot write the LF and CRLF stores");
  } else {
    SurveyDiff lfDiff, crlfDiff;
    const int lfRc = runSurveyDiff(lfPath, rows, &lfDiff, true);
    const int crlfRc = runSurveyDiff(crlfPath, rows, &crlfDiff, true);
    const auto counts = [](const char* name, const SurveyDiff& d) {
      return std::string(name) + " " + std::to_string(d.unchanged) + " unchanged, " +
             std::to_string(d.changed) + " changed, " + std::to_string(d.added) + " added, " +
             std::to_string(d.removed) + " removed, " + std::to_string(d.triples) + " triple(s)";
    };
    // An unchanged row count alone would pass if the reader dropped the lines
    // and every row came back "removed", so the shape of both diffs is fixed.
    const bool ok = lfRc == 0 && crlfRc == 0 && lfDiff.unchanged == 2 && lfDiff.changed == 0 &&
                    lfDiff.added == 0 && lfDiff.removed == 0 && crlfDiff.unchanged == 2 &&
                    crlfDiff.changed == 0 && crlfDiff.added == 0 && crlfDiff.removed == 0 &&
                    crlfDiff.triples == 1;
    add(ok, what,
        ok ? counts("lf:", lfDiff) + "; " + counts("crlf:", crlfDiff)
           : "rc " + std::to_string(lfRc) + "/" + std::to_string(crlfRc) + "; " +
                 counts("lf:", lfDiff) + "; " + counts("crlf:", crlfDiff));
  }
  std::filesystem::remove_all(dir, ec);
  return out;
}

// Solves the live track, installs the in-page 60 Hz controller on the session's
// own driver hook, then supervises it at ~10 Hz: polls telemetry, prints
// progress, re-installs if the session is replaced, and re-solves the speed
// profile on the same line when the live grip drifts from the plan.
int cmdDrive(const BrowserArgs& a, r2w::JsonSink* sink) {
  auto refuse = [&](const std::string& what) {
    if (sink) sink->fail("drive: " + what);
    std::cerr << "drive: " << what << "\n";
    return 2;
  };
  if (!weatherBandOk(a.weather))
    return refuse("unknown weather band " + a.weather + " (dry | overcast | wet)");
  if (!tyreCompoundOk(a.tyre))
    return refuse("unknown compound " + a.tyre + " (soft | hard | wet)");
  // A live drive reads the session's own wetness and compound, so accepting
  // these would claim a preset the run never used.
  if (!a.plan && (!a.weather.empty() || !a.tyre.empty()))
    return refuse("--weather and --tyre only apply to --plan; a live drive uses the session's "
                  "own wetness and compound");
  if (a.plan && a.saveTriple)
    return refuse("--save-triple needs a live lap to measure; --plan resolves and solves offline only");
  if (a.plan) return drivePlan(a, sink);
  // The save gate is a `survey --diff`, which needs the fixture; refuse before
  // starting a browser rather than after the lap.
  if (a.saveTriple && a.fixture.empty() && !std::filesystem::exists("test/fixture/tracks.bin"))
    return refuse("--save-triple needs the fixture to run the survey --diff check against (--fixture)");
  std::string err;
  r2w::netInit(err);
  r2w::ChromeInstance inst;
  r2w::Cdp cdp;
  auto bail = [&](const std::string& what) {
    if (sink) sink->fail("drive: " + what);
    std::cerr << "drive: " << what << "\n";
    cdp.close();
    r2w::stopChrome(inst);
    return 1;
  };
  if (!startAndAttach(a, inst, cdp, err)) return bail(err);

  r2w::Json r;
  if (!a.url.empty()) {
    if (!cdp.call("Page.navigate", "{\"url\":" + r2w::jsonQuote(a.url) + "}", r, err)) return bail(err);
    std::cout << "navigated " << a.url << "\n";
  }
  if (!waitForAgent(cdp, 20000, err)) return bail(err);
  // --track pins the run to a fixed course through the game's own selection.
  if (!a.track.empty()) {
    std::string te;
    if (!pinTimeTrialTrack(cdp, a.track, te)) return bail(te);
  }
  // An attached page may predate this script, or carry an older controller
  // version: inject whenever the page is not already running this one.
  cdp.evaluate("String((window.__r2wDrive || {}).version || 0)", false, r, err, 4000);
  if (remoteString(r) != "15") {
    if (!cdp.evaluate(r2w::kDriveJs, false, r, err, 10000))
      return bail("cannot install the page controller (" + err + ")");
  }

  LiveWait live;
  waitForLive(a, cdp, "waiting for the live session to drive...", live);
  if (!live.found) {
    std::string why = "no live session after " + std::to_string(live.clicks) + " click(s)";
    if (!live.lastError.empty()) why += " (" + live.lastError + ")";
    return bail(why);
  }

  r2w::Track track;
  bool boost = false;
  std::string why;
  if (!parseDumpTrack(live.dump, track, boost, why)) return bail(why);
  std::printf("live track: %s  nodes %d  ds %.4f  length %.4f  boost %s\n", track.id.c_str(), track.n,
              track.ds, track.length, boost ? "on" : "off");

  // The car constants come from the live resolved spec, so no fixture is needed.
  GripState grip;
  if (!readGrip(live.dump, r2w::Car{}, boost, grip, why)) return bail(why);
  if (!grip.specSeen) return bail("the live session has no resolved car spec");

  // One preset per (track, weather, tyre); --reserve overrides only the cut.
  std::string presetSource;
  const PresetStore store =
      loadPresetStore(a.presets.empty() ? "presets/presets.txt" : a.presets, presetSource);
  std::printf("presets: %s\n", presetSource.c_str());
  DrivePreset preset = resolvePreset(store, track.id, grip.wetness, grip.compound);
  if (a.reserveSet) preset.reserve = a.reserve;
  std::printf(
      "preset %s / %s / %s [%s]: util %.2f, apex reserve %.2f m, flick %.0f-%.0f m at util %.2f, "
      "flick apex +%.2f m inside reserve at %.0f-%.0f m, hold %.0f+%.0f m, trim %.0f-%.0f m x %.2f%s\n",
      preset.track.c_str(), preset.weather.c_str(), preset.tyre.c_str(), preset.source.c_str(),
      preset.util, preset.reserve, preset.flickStart, preset.flickStart + preset.flickLen,
      preset.flickUtil, preset.apexReserve, preset.apexStart, preset.apexStart + preset.apexLen,
      preset.holdStart, preset.holdSpan, preset.trimFrom, preset.trimTo, preset.trimDepth,
      a.reserveSet ? " (--reserve)" : "");

  // A derived row or a measured triple with fixture provenance carries geometry
  // from one tracks.bin. Driving it against a different fixture would apply old
  // metres to new asphalt, so refuse rather than plan on a stale window. The
  // same fixture is the one `--save-triple` checks its rewrite against.
  std::string fxPath = a.fixture;
  if (fxPath.empty() && std::filesystem::exists("test/fixture/tracks.bin"))
    fxPath = "test/fixture/tracks.bin";
  if (preset.source == "derived" || !preset.geo.empty()) {
    if (fxPath.empty())
      return bail("the preset row for " + preset.track +
                  " carries fixture geometry, but no fixture is available to check it against (--fixture)");
    std::vector<r2w::TrackFixture> fx;
    try {
      fx = r2w::loadFixture(fxPath);
    } catch (const std::exception& ex) {
      return bail(std::string("cannot read the fixture to check the preset row: ") + ex.what());
    }
    const GeometryCheck geo = presetGeometryCheck(store, preset, fx);
    if (!geo.why.empty()) {
      return bail(geo.why + geometryFix(geo.layer, fxPath));
    }
  }

  LivePlan plan;
  if (!solveLivePlan(track, grip, boost, preset, plan, why)) return bail(why);
  reportReserveClamp(plan, preset);
  std::printf("\nplan on the live geometry (live car, live tyre and wetness):\n");
  std::printf("  centreline  %8.4f s\n", plan.centre.time);
  std::printf("  racing line %8.4f s   (flying)\n", plan.fly.time);
  std::printf("  standing    %8.4f s   (from rest, +%.4f s)\n", plan.stand.time,
              plan.stand.time - plan.fly.time);
  std::printf("  max v^2*kappa/g  flying %.4f  standing %.4f   inside corridor: %s   max offset %.1f%%\n",
              plan.fly.stats.maxVKappaOverG, plan.stand.stats.maxVKappaOverG,
              plan.audit.inside ? "yes" : "NO", 100 * plan.audit.maxOffsetFrac);
  {
    double narrow = 1e9, wide = 0, skew = 0;
    for (int i = 0; i < plan.line.n; i++) {
      narrow = std::min(narrow, plan.halfL[i] + plan.halfR[i]);
      wide = std::max(wide, plan.halfL[i] + plan.halfR[i]);
      skew = std::max(skew, std::fabs(plan.halfL[i] - plan.halfR[i]));
    }
    std::printf("  apex reserve %.2f m   asphalt %.2f-%.2f m wide, |halfL-halfR| max %.2f m\n", preset.reserve,
                narrow, wide, skew);
  }
  // The survey's flick-cap bind metric, re-run on this run's own geometry by
  // the same helper: one formula and one threshold, so a derived window can be
  // checked against the live plan with the numbers that wrote it.
  bool flickBinds = true;
  {
    if (preset.flickLen > 0) {
      const FlickBind fb = measureFlickBind(
          plan.line.kappa, plan.fly.v, plan.line.n, plan.line.ds, preset.flickStart,
          preset.flickStart + preset.flickLen, grip.grip, preset.util, preset.flickUtil,
          grip.car.maxSteerDeg, grip.car.topSpeed, grip.surf.topMul);
      flickBinds = fb.binds;
      std::printf("  flick cap %.2f-%.2f m: binds by %.2f m/s at s %.1f -- %s\n", preset.flickStart,
                  preset.flickStart + preset.flickLen, fb.peak, fb.at,
                  fb.binds ? "lift is used" : "LIFT UNUSED on this geometry");
    } else {
      std::printf("  flick cap: no window on this row\n");
    }
  }

  // Practice/time trial places the car on a run-up already at speed; a race
  // starts from the grid at rest and needs the standing profile first.
  const r2w::Json* config = live.dump.get("config");
  const r2w::Json* modeJ = config ? config->get("mode") : nullptr;
  const std::string mode = modeJ && modeJ->type == r2w::Json::STR ? modeJ->string : std::string();
  const std::string payload = buildPlanJson(plan, grip);
  std::printf("\ncontroller plan: %zu bytes, %d nodes (%s start)\n", payload.size(), plan.line.n,
              mode == "timeTrial" || mode == "practice" ? "rolling" : "grid");
  if (!cdp.evaluate("window.__r2wPlan = " + payload + "; 'ok'", false, r, err, 30000))
    return bail("cannot push the plan (" + err + ")");
  // Keep the plan next to the run's status: the per-node asphalt margins in the
  // status need the plan's line offsets and half-widths to be read back.
  if (!a.out.empty() && !writeAll(a.out + ".plan", payload))
    return bail("cannot write " + a.out + ".plan");

  std::string sceneId = live.sceneId;
  auto installNow = [&](std::string& textOut, std::string& ie) {
    r2w::Json out;
    const bool ok = sceneId.empty()
                        ? cdp.evaluate("JSON.stringify(__r2wDrive.installFromPage(window.__r2wPlan))",
                                       false, out, ie, 30000)
                        : callOn(cdp, sceneId,
                                 "function(){ return JSON.stringify(__r2wDrive.installScene(this, "
                                 "window.__r2wPlan)); }",
                                 true, out, ie);
    if (!ok) return false;
    textOut = remoteString(out);
    return !textOut.empty();
  };
  auto installed = [](const std::string& text, r2w::Json& js, std::string& whyNot) {
    if (text.empty()) {
      whyNot = "no status returned";
      return false;
    }
    js = r2w::parseJson(text);
    const r2w::Json* ok = js.get("installed");
    if (ok && ok->boolean) return true;
    const r2w::Json* e = js.get("error");
    whyNot = e && e->type == r2w::Json::STR ? e->string : "install refused";
    return false;
  };

  std::string text, ie;
  r2w::Json st;
  if (!installNow(text, ie) || !installed(text, st, why)) return bail("install failed: " + why);
  std::printf("driver installed on the %s session (live lat grip %.3f m/s^2)\n",
              sceneId.empty() ? "practice" : "race", grip.grip);
  if (a.laps > 0)
    std::printf("supervising at 10 Hz for %d lap(s) (%.0f s before the lap starts; a lap already "
                "under way is allowed to finish)\n", a.laps, a.seconds);
  else
    std::printf("supervising at 10 Hz for up to %.0f s\n", a.seconds);

  // The plan the run started from: a replay re-solves it and checks that it
  // reproduces these numbers before trusting its own comparison.
  const double planCentreAtStart = plan.centre.time;
  const double planFlyAtStart = plan.fly.time;
  const double planStandAtStart = plan.stand.time;

  const auto t0 = std::chrono::steady_clock::now();
  double lastReplan = -1e9, ran = 0;
  int tick = 0;
  bool failed = false;
  std::string stopReason = "time", lastText;
  r2w::Json last;
  // A car that reports speed but stops advancing is pinned against something
  // (practice walls, a barrier); surface that instead of timing out silently.
  double bestProg = -1e9, bestAt = 0, lastProgressAt = 0;
  // Practice freezes the car on the finish line instead of ending the session:
  // physics stops one step short of node 0, `lapTime` freezes and `lapsDone`
  // never leaves 0. Remember that frozen lap so it is still scored.
  double lapAtLine = 0;
  for (;;) {
    r2w::Json cur;
    std::string e2;
    if (cdp.evaluate("JSON.stringify(__r2wDrive.status())", false, cur, e2, 4000))
      lastText = remoteString(cur);
    else
      lastText.clear();
    if (lastText.empty()) {
      std::cerr << "drive: lost the page (" << e2 << ")\n";
      failed = true;
      break;
    }
    try {
      last = r2w::parseJson(lastText);
    } catch (const std::exception& ex) {
      std::cerr << "drive: bad status payload: " << ex.what() << "\n";
      failed = true;
      break;
    }

    const auto now = std::chrono::steady_clock::now();
    const double elapsed = std::chrono::duration<double>(now - t0).count();
    ran = elapsed;
    const auto num = [&](const char* k, double d) {
      const r2w::Json* v = last.get(k);
      return v && v->type == r2w::Json::NUM ? v->number : d;
    };
    const auto flag = [&](const char* k, bool d) {
      const r2w::Json* v = last.get(k);
      return v && v->type == r2w::Json::BOOL ? v->boolean : d;
    };
    const auto str = [&](const char* k) {
      const r2w::Json* v = last.get(k);
      return v && v->type == r2w::Json::STR ? v->string : std::string();
    };

    const std::string ctrlErr = str("error");
    if (!ctrlErr.empty()) {
      std::printf("drive: controller error: %s\n", ctrlErr.c_str());
      failed = true;
      break;
    }
    if (!flag("alive", false)) {
      if (!sceneId.empty()) {
        std::string sid2, se2;
        if (findPhaserScene(cdp, sid2, se2)) sceneId = sid2;
      }
      std::string t2, ie2;
      if (installNow(t2, ie2)) std::printf("  re-installed driver at %.1fs (session replaced)\n", elapsed);
    }
    if (tick % 10 == 0) {
      std::printf("  %5.1fs  %5.1f m/s  vt %5.1f  s %6.1f  lap %d  steer %+5.2f/%+5.2f  thr %.2f  "
                  "brk %.2f  %-7s  grip %.2f/%.2f  off %.2f/%.2f m  hit %.2f%s\n",
                  elapsed, num("speed", 0), num("vTarget", 0), num("s", 0),
                  static_cast<int>(num("lap", 0)) + 1, num("cmdSteer", 0), num("steer", 0),
                  num("throttle", 0), num("brake", 0), str("surface").c_str(),
                  num("gripLive", 0), num("gripPlan", 0), num("offset", 0), num("maxOffset", 0), num("hit", 0),
                  flag("offTrack", false) ? "  OFF-TRACK" : "");
      std::printf("         edge %5.2f m  closest %5.2f m  pinch %5.2f m%s\n", num("edge", 0),
                  num("edgeMin", 0), num("pinchMin", 0),
                  num("edgeIdx", -1) < 0 ? "  (not sampled yet)" : "");
    }
    const double len = num("length", 0);
    const double prog = num("lap", 0) * len + num("s", 0);
    // The lap clock stays at -1 until the car crosses the line, and Race Mode
    // holds the field on the grid for a while, creeping at about a metre a
    // second: a start, not a stall, so the progress clock restarts with it.
    const bool started = num("lapTime", 0) >= 0;
    // Only a car that is actually moving can be pinned.
    const bool rolling = num("steps", 0) > 300 && num("speed", 0) > 1.0;
    // Stopped dead within 2 m of the line with a lap on the clock is the page
    // holding the finished car at the line, not a crash.
    const bool atLine = len > 1.0 && num("s", 0) >= len - 2.0 && num("lapTime", 0) > 0.5;
    if (prog > bestProg + 0.5) {
      bestProg = prog;
      bestAt = elapsed;
      lastProgressAt = elapsed;
    } else if (!started) {
      bestAt = elapsed;
    } else if (rolling && atLine && elapsed - bestAt > 1.5) {
      lapAtLine = num("lapTime", 0);
      std::printf("  line at s %.1f: the page froze the car after the lap (%.3f s)\n",
                  num("s", 0), lapAtLine);
      stopReason = "line";
      break;
    } else if (rolling && elapsed - bestAt > 5.0) {
      std::printf("  stuck at s %.1f, %.1f m/s (no progress for %.1f s)\n", num("s", 0),
                  num("speed", 0), elapsed - bestAt);
      stopReason = "stuck";
      break;
    }
    if (a.laps > 0 && num("lapsDone", 0) >= a.laps) {
      stopReason = "laps";
      break;
    }
    if (flag("finished", false)) {
      stopReason = "finished";
      break;
    }
    // `--seconds` is the whole supervision budget when no lap was asked for,
    // but a rolling start spends part of it before the line: with `--laps` it
    // is only the budget to get the lap under way. Once the car is moving on a
    // lap, keep supervising until it completes, unless it stops progressing.
    if (elapsed >= a.seconds) {
      if (a.laps <= 0 || !started || elapsed - lastProgressAt > 10.0) break;
    }

    // Grip drifted from the plan: re-solve the speed profile on the same line
    // and push it. Only on the racing surface -- grass or gravel grip is not
    // the track's grip, and re-solving for it would slow the whole lap.
    const std::string surf = str("gripSurface");
    const bool onRoad = surf == "asphalt" || surf == "kerb" || surf == "pit";
    const double gp = num("gripPlan", 0), gl = num("gripLive", 0);
    if (onRoad && gp > 1e-6 && gl > 1e-6 && elapsed - lastReplan > 5.0 &&
        std::fabs(gl - gp) / gp > 0.02) {
      GripState g2 = grip;
      g2.surf.grip = grip.surf.grip * (gl / gp);
      g2.grip = gl;
      try {
        r2w::SolveOpts b;
        b.useBoost = boost;
        b.latUtil = plan.util;
        b.latUtilNodes = plan.utilAt.empty() ? nullptr : &plan.utilAt;
        r2w::Profile fly2 = r2w::solveLap(plan.line, g2.car, g2.surf, b);
        r2w::SolveOpts sb = b;
        sb.standing = true;
        r2w::Profile stand2 = r2w::solveLap(plan.line, g2.car, g2.surf, sb);
        LivePlan p2 = plan;
        p2.fly = fly2;
        p2.stand = stand2;
        const std::string payload2 = buildPlanJson(p2, g2);
        r2w::Json rr;
        std::string e3;
        if (cdp.evaluate("window.__r2wPlan = " + payload2 + "; 'ok'", false, rr, e3, 30000) &&
            cdp.evaluate("JSON.stringify(__r2wDrive.updatePlan(window.__r2wPlan))", false, rr, e3,
                         30000)) {
          plan = p2;
          grip = g2;
          lastReplan = elapsed;
          std::printf("  replanned at live grip %.3f (plan %.3f) after %.1f s\n", gl, gp, elapsed);
        }
      } catch (const std::exception& ex) {
        std::printf("  replan failed: %s\n", ex.what());
      }
    }
    r2w::sleepMs(100);
    tick++;
  }

  r2w::Json stopped;
  std::string se;
  cdp.evaluate("JSON.stringify(__r2wDrive.stop())", false, stopped, se, 4000);

  const auto fnum = [&](const char* k) {
    const r2w::Json* v = last.get(k);
    return v && v->type == r2w::Json::NUM ? v->number : 0.0;
  };
  const int lapsDone = std::max(static_cast<int>(fnum("lapsDone")), lapAtLine > 0.0 ? 1 : 0);
  const double lastLap = fnum("lastLap") > 0 ? fnum("lastLap") : lapAtLine;
  std::printf("\ndrive: %s after %.1f s, %d steps, lap %d, %d lap(s) done, top %.2f m/s\n",
              stopReason.c_str(), ran, static_cast<int>(fnum("steps")),
              static_cast<int>(fnum("lap")) + 1, lapsDone, fnum("speed"));
  std::printf("  max |offset from line| %.2f m, off-track steps %d, live grip %.3f, last lap %.3f s "
              "(current %.3f s)\n",
              fnum("maxOffset"), static_cast<int>(fnum("offTrackSteps")), fnum("gripLive"),
              lastLap, fnum("lapTime"));
  if (fnum("edgeIdx") >= 0) {
    const r2w::Json* atSurf = last.get("edgeSurface");
    const std::string atSurface =
        atSurf && atSurf->type == r2w::Json::STR ? atSurf->string : std::string("?");
    std::printf("  pinch: %.2f m to the asphalt edge at s %.1f (asphalt %.2f m, line %+.2f, "
                "drift %+.2f, kappa %+.3f, %s; kerb steps %d)\n",
                fnum("edgeMin"), fnum("edgeS"), fnum("edgeWidth"), fnum("edgeLoff"), fnum("edgeOff"),
                fnum("edgeK"), atSurface.c_str(), static_cast<int>(fnum("kerbSteps")));
  } else {
    std::printf("  pinch: never sampled\n");
  }
  // The exe can only see the page at 10 Hz, so the in-page loop times itself:
  // one sample per control step, around the controller callback only (the
  // game's physics step is not in the number). loopSteps == steps is the
  // consistency check -- a step that threw is still sampled, so a gap means
  // the sample and the step counter disagree, not that work went untimed.
  const double loopBudget = fnum("loopBudget");
  const int loopSteps = static_cast<int>(fnum("loopSteps"));
  std::printf("  control loop: %d steps, %.3f ms mean, %.3f p50, %.3f p95, %.3f max, %d over the "
              "%.1f ms frame\n",
              loopSteps, fnum("loopMsMean"), fnum("loopMsP50"), fnum("loopMsP95"),
              fnum("loopMsMax"), static_cast<int>(fnum("loopOver")), loopBudget);
  if (loopSteps != static_cast<int>(fnum("steps")))
    std::printf("  (timing covered %d of %d steps)\n", loopSteps, static_cast<int>(fnum("steps")));
  if (fnum("pinchNodeS") > 0) {
    const r2w::Json* pSurf = last.get("pinchSurface");
    const std::string pinchSurface = pSurf && pSurf->type == r2w::Json::STR ? pSurf->string : std::string("?");
    // The node index is the anchor's identity: two sessions resample the same
    // corner at slightly different ds (pebble-hill came back 345.0 m and 347.9 m
    // long), so the index matches while the distance along the track differs.
    std::printf("  pinch node %d at s %.1f (tightest plan curvature; plan clearance %.2f m): %.2f m to "
                "the asphalt edge, line %+.2f, drift %+.2f, %s\n",
                plan.pinch, fnum("pinchNodeS"), fnum("pinchClear"), fnum("pinchMin"),
                fnum("pinchLoff"), fnum("pinchOff"), pinchSurface.c_str());
  }
  // A clean lap is the evidence a measured marker is supposed to carry: print
  // the row it just proved so the store is written from the measurement instead
  // of hand-copied out of this log. The evidence is the lap that set the time,
  // not the run: an out-lap that clipped the grass does not disqualify a clean
  // flying lap, and a clean warm-up does not excuse the lap on the clock. A lap
  // that is not clean says why rather than offering evidence it does not have.
  // In a Race the director counts laps, so the count for the finished lap is
  // the one the controller snapshotted at the line; Practice never moves
  // lapsDone (it freezes the car on the line) and the per-lap count is then the
  // one covering the timed lap.
  const int offSteps = static_cast<int>(
      fnum(fnum("lapsDone") >= 1 ? "lastLapOffTrackSteps" : "lapOffTrackSteps"));
  TripleSave save;
  bool saveOk = false;
  std::string saveErr, saveRow;
  if (!failed && lapsDone >= 1 && lastLap > 0) {
    const std::string noRow = tripleRowRefusal(store, preset.track);
    if (!noRow.empty()) {
      std::printf("\nno measured triple: %s\n", noRow.c_str());
      saveErr = noRow;
    } else if (offSteps == 0 && flickBinds) {
      const std::string row = measuredTripleRow(preset, a.reserveSet);
      if (a.saveTriple) {
        save = saveMeasuredTriple(store.path,
                                  preset.track + "/" + preset.weather + "/" + preset.tyre, row,
                                  fxPath);
        saveOk = save.written;
        saveRow = saveOk ? row : std::string();
        if (saveOk) {
          std::printf("\ndrive: wrote the measured triple (%s s) to %s%s\n",
                      fmt("%.3f", lastLap).c_str(), store.path.c_str(),
                      save.unchanged ? " (already there)"
                                     : save.replaced ? " (replacing its row)" : " (new row)");
          if (!save.backup.empty())
            std::printf("  backed up %s -> %s\n", store.path.c_str(), save.backup.c_str());
          if (!save.unchanged)
            std::printf("  survey --diff: the rewritten store still matches %s\n", fxPath.c_str());
        } else {
          saveErr = save.error;
          std::printf("\ndrive: --save-triple failed: %s\n", save.error.c_str());
        }
      } else {
        std::printf("\n%s\n  %s\n",
                    measuredTripleNote(store, preset, store.path, lastLap).c_str(), row.c_str());
      }
    } else {
      const std::string whyNot =
          offSteps != 0 ? std::to_string(offSteps) + " step(s) off the track on the lap that set it"
                        : "the flick window never binds on this geometry";
      std::printf("\nno measured triple: the lap is not clean evidence (%s)\n", whyNot.c_str());
      saveErr = "the lap is not clean evidence (" + whyNot + ")";
    }
  }
  // An opt-in save that writes nothing is a failure of the requested mode: say
  // so and exit non-zero instead of reporting a successful drive that did not
  // record what it was asked to.
  if (a.saveTriple && !saveOk) {
    if (saveErr.empty())
      saveErr = failed ? "the drive failed before a clean lap" : "no completed timed lap to record";
    std::printf("drive: --save-triple: nothing written -- %s\n", saveErr.c_str());
    failed = true;
  }
  if (!a.out.empty()) {
    if (!writeAll(a.out, lastText)) return bail("cannot write " + a.out);
    std::printf("wrote %s (%zu bytes)\n", a.out.c_str(), lastText.size());
  }
  // A self-contained recording: the live geometry, the car/surface constants
  // and the resolved preset the solve used, plus the path the follower drove.
  // `replay` needs no browser and no fixture to re-solve it.
  if (!a.trace.empty()) {
    r2w::Json tr;
    std::string te, traceText;
    // trace() already returns JSON text; wrapping it in JSON.stringify would
    // store a string where `replay` expects the step arrays.
    if (cdp.evaluate("__r2wDrive.trace()", false, tr, te, 30000))
      traceText = remoteString(tr);
    if (traceText.empty() || traceText == "null") {
      std::printf("drive: no trace recorded (%s)\n", te.c_str());
    } else {
      std::ostringstream tf;
      tf << "{\"version\":1,\"track\":\"" << track.id << "\",\"boost\":" << (boost ? "true" : "false")
         << ",\"ds\":" << fmt("%.6f", track.ds) << ",\"n\":" << track.n
         << ",\"length\":" << fmt("%.4f", track.length)
         << ",\"wetness\":" << fmt("%.3f", grip.wetness) << ",\"compound\":\"" << grip.compound
         << "\",\"surfaceName\":\"" << grip.surface << "\",\"grip\":" << fmt("%.6f", grip.grip)
         << ",\"car\":{\"topSpeed\":" << fmt("%.6f", grip.car.topSpeed)
         << ",\"launchAccel\":" << fmt("%.6f", grip.car.launchAccel)
         << ",\"brakeDecel\":" << fmt("%.6f", grip.car.brakeDecel)
         << ",\"maxSteerDeg\":" << fmt("%.6f", grip.car.maxSteerDeg)
         << ",\"latGrip\":" << fmt("%.6f", grip.car.latGrip)
         << ",\"dirtGrip\":" << fmt("%.6f", grip.car.dirtGrip)
         << ",\"accelFadeStart\":" << fmt("%.6f", grip.car.accelFadeStart)
         << ",\"boostDuration\":" << fmt("%.6f", grip.car.boostDuration) << "}"
         << ",\"surface\":{\"grip\":" << fmt("%.6f", grip.surf.grip)
         << ",\"drag\":" << fmt("%.6f", grip.surf.drag)
         << ",\"topMul\":" << fmt("%.6f", grip.surf.topMul)
         << ",\"dirt\":" << (grip.surf.dirt ? "true" : "false") << "}"
         << ",\"geometry\":{\"x\":" << numArrayJson(track.x, "%.6f")
         << ",\"y\":" << numArrayJson(track.y, "%.6f")
         << ",\"width\":" << numArrayJson(track.width, "%.6f")
         << ",\"kappa\":" << numArrayJson(track.kappa, "%.6f") << "}"
         << ",\"preset\":{\"util\":" << fmt("%.6f", preset.util)
         << ",\"reserve\":" << fmt("%.6f", preset.reserve)
         << ",\"flickUtil\":" << fmt("%.6f", preset.flickUtil)
         << ",\"flickStart\":" << fmt("%.6f", preset.flickStart)
         << ",\"flickLen\":" << fmt("%.6f", preset.flickLen)
         << ",\"apexReserve\":" << fmt("%.6f", preset.apexReserve)
         << ",\"apexStart\":" << fmt("%.6f", preset.apexStart)
         << ",\"apexLen\":" << fmt("%.6f", preset.apexLen)
         << ",\"holdStart\":" << fmt("%.6f", preset.holdStart)
         << ",\"holdSpan\":" << fmt("%.6f", preset.holdSpan)
         << ",\"trimFrom\":" << fmt("%.6f", preset.trimFrom)
         << ",\"trimFull\":" << fmt("%.6f", preset.trimFull)
         << ",\"trimBack\":" << fmt("%.6f", preset.trimBack)
         << ",\"trimTo\":" << fmt("%.6f", preset.trimTo)
         << ",\"trimDepth\":" << fmt("%.6f", preset.trimDepth) << "}"
         << ",\"plan\":{\"centre\":" << fmt("%.6f", planCentreAtStart)
         << ",\"fly\":" << fmt("%.6f", planFlyAtStart)
         << ",\"stand\":" << fmt("%.6f", planStandAtStart) << "}"
         << ",\"steps\":" << traceText << "}\n";
      if (!writeAll(a.trace, tf.str())) {
        std::printf("drive: cannot write %s\n", a.trace.c_str());
        failed = true;
      } else {
        std::printf("wrote trace %s\n", a.trace.c_str());
      }
    }
  }
  if (sink) {
    std::ostringstream o;
    o << "{\"command\":\"drive\",\"plan\":false,\"track\":" << r2w::jsonQuote(track.id)
      << ",\"weather\":" << r2w::jsonQuote(preset.weather)
      << ",\"tyre\":" << r2w::jsonQuote(preset.tyre)
      << ",\"source\":" << r2w::jsonQuote(preset.source)
      << ",\"geo\":" << r2w::jsonQuote(preset.geo)
      << ",\"preset\":{\"util\":" << fmt("%.4f", preset.util)
      << ",\"reserve\":" << fmt("%.4f", preset.reserve)
      << ",\"flickUtil\":" << fmt("%.4f", preset.flickUtil)
      << ",\"flickStart\":" << fmt("%.4f", preset.flickStart)
      << ",\"flickLen\":" << fmt("%.4f", preset.flickLen)
      << ",\"apexStart\":" << fmt("%.4f", preset.apexStart)
      << ",\"apexLen\":" << fmt("%.4f", preset.apexLen)
      << ",\"apexReserve\":" << fmt("%.4f", preset.apexReserve) << "}"
      << ",\"stop\":" << r2w::jsonQuote(stopReason) << ",\"seconds\":" << fmt("%.2f", ran)
      << ",\"steps\":" << static_cast<int>(fnum("steps"))
      << ",\"lapsDone\":" << lapsDone << ",\"lastLap\":" << fmt("%.4f", lastLap)
      << ",\"lapTime\":" << fmt("%.4f", fnum("lapTime"))
      << ",\"maxOffset\":" << fmt("%.3f", fnum("maxOffset"))
      << ",\"offTrackSteps\":" << static_cast<int>(fnum("offTrackSteps"))
      << ",\"gripLive\":" << fmt("%.4f", fnum("gripLive"));
    if (a.saveTriple)
      o << ",\"saveTriple\":{\"saved\":" << (saveOk ? "true" : "false")
        << ",\"path\":" << r2w::jsonQuote(store.path)
        << ",\"replaced\":" << (save.replaced ? "true" : "false")
        << ",\"backup\":" << r2w::jsonQuote(save.backup)
        << ",\"row\":" << r2w::jsonQuote(saveRow)
        << ",\"error\":" << r2w::jsonQuote(saveOk ? "" : saveErr) << "}";
    o << ",\"ok\":" << (failed ? "false" : "true") << "}";
    sink->emit(o.str());
  }
  cdp.close();
  r2w::stopChrome(inst);
  return failed ? 1 : 0;
}

// --------------------------------------------------------------- replay
// Checks a recorded drive offline. The trace carries the live geometry, the
// car/surface constants and the preset the run solved with, so this needs no
// browser and no fixture: re-solve the recorded preset to prove the solve is
// deterministic, then re-solve the candidate (the preset the store resolves
// now, or an explicit --reserve) and project the path the car actually drove
// onto the new line. The margin to the asphalt is the number a line change is
// judged on; lap time comes from the solver and is reported beside it.
struct ReplayArgs {
  std::string trace;
  std::string presets;
  std::string out;
  double reserve = 0;
  bool reserveSet = false;
  bool json = false;
};

struct PathMargin {
  double minEdge = 1e9, atS = 0;
  double maxOffset = 0;
  int offSteps = 0;    // steps whose centre is past the asphalt edge
  int tightNodes = 0;  // distinct nodes whose worst margin is below the warning line
  int pinch = -1;
  double pinchMin = 1e9;
  std::vector<char> tight;  // per-node flag, folded into tightNodes once the path is measured
};

PathMargin measurePath(const std::vector<double>& xs, const std::vector<double>& ys,
                       const LivePlan& plan, double ds) {
  constexpr double kTight = 0.05;
  PathMargin m;
  const int n = plan.line.n;
  m.tight.assign(n, 0);
  int prev = 0;
  for (size_t step = 0; step < xs.size(); step++) {
    const double cx = xs[step], cy = ys[step];
    double best = 1e18;
    int bi = prev;
    auto scan = [&](int lo, int hi) {
      for (int k = lo; k < hi; k++) {
        const int i = ((k % n) + n) % n, j = (i + 1) % n;
        const double ax = plan.line.x[i], ay = plan.line.y[i];
        const double dx = plan.line.x[j] - ax, dy = plan.line.y[j] - ay;
        double l2 = dx * dx + dy * dy;
        if (l2 < 1e-12) l2 = 1e-12;
        double t = ((cx - ax) * dx + (cy - ay) * dy) / l2;
        t = t < 0 ? 0 : t > 1 ? 1 : t;
        const double ex = ax + dx * t - cx, ey = ay + dy * t - cy, d = ex * ex + ey * ey;
        if (d < best) {
          best = d;
          bi = i;
        }
      }
    };
    scan(prev - 40, prev + 41);
    if (best > 25) {
      best = 1e18;
      scan(0, n);
    }
    const int j = (bi + 1) % n;
    const double dx = plan.line.x[j] - plan.line.x[bi], dy = plan.line.y[j] - plan.line.y[bi];
    double len = std::hypot(dx, dy);
    if (len < 1e-9) len = 1e-9;
    const double off = (-dy * (cx - plan.line.x[bi]) + dx * (cy - plan.line.y[bi])) / len;
    const double u = plan.lineOff[bi] + off;
    const double edge = (u < 0 ? plan.halfL[bi] : plan.halfR[bi]) - std::fabs(u);
    if (edge < m.minEdge) {
      m.minEdge = edge;
      m.atS = bi * ds;
    }
    if (edge < 0) m.offSteps++;
    if (edge < kTight) m.tight[bi] = 1;
    if (std::fabs(off) > m.maxOffset) m.maxOffset = std::fabs(off);
    if (plan.pinch >= 0) {
      int di = bi - plan.pinch;
      if (di > n / 2) di -= n;
      else if (di < -n / 2) di += n;
      if (std::abs(di) <= 6 && edge < m.pinchMin) m.pinchMin = edge;
    }
    prev = bi;
  }
  for (const char t : m.tight) m.tightNodes += t ? 1 : 0;
  m.pinch = plan.pinch;
  return m;
}

bool selftestPathMargin(std::string& detail) {
  // A four-node straight line, 1.0 m of asphalt each side. Nine steps sit
  // 0.03 m inside the edge and all project onto node 0, so they are all tight
  // but name one node: counting steps would report 9 here.
  LivePlan plan;
  plan.line.n = 4;
  plan.line.x = {0, 1, 2, 3};
  plan.line.y = {0, 0, 0, 0};
  plan.halfL.assign(4, 1.0);
  plan.halfR.assign(4, 1.0);
  plan.lineOff.assign(4, 0.0);
  std::vector<double> xs, ys;
  for (int i = 1; i <= 9; i++) {
    xs.push_back(i * 0.1);
    ys.push_back(0.97);
  }
  const PathMargin m = measurePath(xs, ys, plan, 1.0);
  detail = std::to_string(m.tightNodes) + " node(s) from " + std::to_string(xs.size()) +
           " tight step(s), min edge " + fmt("%.2f", m.minEdge) + " m";
  return m.tightNodes == 1 && m.offSteps == 0;
}

int cmdReplay(const ReplayArgs& a, r2w::JsonSink* sink = nullptr) {
  auto fail = [&](const std::string& why) {
    if (sink) sink->fail(why);
    std::cerr << "replay: " << why << "\n";
    return 2;
  };
  std::ifstream tf(a.trace, std::ios::binary);
  if (!tf) return fail("cannot open " + a.trace);
  const std::string text((std::istreambuf_iterator<char>(tf)), std::istreambuf_iterator<char>());
  r2w::Json t;
  try {
    t = r2w::parseJson(text);
  } catch (const std::exception& e) {
    return fail(std::string("bad trace: ") + e.what());
  }
  auto str = [&](const char* k) {
    const r2w::Json* v = t.get(k);
    return v && v->type == r2w::Json::STR ? v->string : std::string();
  };
  auto num = [&](const char* k, double d) {
    const r2w::Json* v = t.get(k);
    return v ? v->numOr(d) : d;
  };
  auto arr = [](const r2w::Json* o, const char* k, std::vector<double>& out) {
    const r2w::Json* v = o ? o->get(k) : nullptr;
    if (!v || v->type != r2w::Json::ARR) return false;
    out.clear();
    out.reserve(v->array.size());
    for (const auto& e : v->array) {
      if (e.type != r2w::Json::NUM || !std::isfinite(e.number)) return false;
      out.push_back(e.number);
    }
    return true;
  };
  const auto inRange = [](double v, double lo, double hi) {
    return std::isfinite(v) && v >= lo && v <= hi;
  };

  const std::string trackId = str("track");
  if (trackId.empty()) return fail("trace has no track id");
  r2w::Track track;
  track.id = trackId;
  const r2w::Json* nJ = t.get("n");
  if (!nJ || nJ->type != r2w::Json::NUM || !std::isfinite(nJ->number) || nJ->number < 3 ||
      nJ->number > 1000000 || std::floor(nJ->number) != nJ->number)
    return fail("trace has no valid node count");
  track.n = static_cast<int>(nJ->number);
  track.ds = num("ds", 0);
  track.length = num("length", 0);
  if (!inRange(track.ds, 1e-6, 1e5) || !inRange(track.length, 1e-3, 1e7))
    return fail("trace geometry has no valid spacing or length");
  const r2w::Json* geo = t.get("geometry");
  if (!geo || geo->type != r2w::Json::OBJ)
    return fail("trace has no geometry (x/y/width/kappa)");
  if (!arr(geo, "x", track.x) || !arr(geo, "y", track.y) || !arr(geo, "width", track.width) ||
      !arr(geo, "kappa", track.kappa))
    return fail("trace has no geometry (x/y/width/kappa)");
  if (static_cast<int>(track.x.size()) != track.n ||
      static_cast<int>(track.y.size()) != track.n ||
      static_cast<int>(track.width.size()) != track.n ||
      static_cast<int>(track.kappa.size()) != track.n)
    return fail("trace geometry node count mismatch");
  for (int i = 0; i < track.n; i++) {
    if (!inRange(track.x[i], -1e7, 1e7) || !inRange(track.y[i], -1e7, 1e7) ||
        !inRange(track.width[i], 1e-6, 1e5) || !inRange(track.kappa[i], -1e4, 1e4))
      return fail("trace geometry value is out of range");
  }

  const r2w::Json* carJ = t.get("car");
  const r2w::Json* surfJ = t.get("surface");
  if (!carJ || carJ->type != r2w::Json::OBJ || !surfJ || surfJ->type != r2w::Json::OBJ)
    return fail("trace has no car/surface constants");
  GripState g;
  g.car.id = trackId;
  auto carNum = [&](const char* k, double& dst) {
    const r2w::Json* v = carJ->get(k);
    if (!v || v->type != r2w::Json::NUM || !std::isfinite(v->number)) return false;
    dst = v->number;
    return true;
  };
  if (!carNum("topSpeed", g.car.topSpeed) || !carNum("launchAccel", g.car.launchAccel) ||
      !carNum("brakeDecel", g.car.brakeDecel) || !carNum("maxSteerDeg", g.car.maxSteerDeg) ||
      !carNum("latGrip", g.car.latGrip) || !carNum("dirtGrip", g.car.dirtGrip) ||
      !carNum("accelFadeStart", g.car.accelFadeStart) ||
      !carNum("boostDuration", g.car.boostDuration))
    return fail("trace car constants are incomplete");
  if (!inRange(g.car.topSpeed, 1e-6, 1000) || !inRange(g.car.launchAccel, 1e-6, 1000) ||
      !inRange(g.car.brakeDecel, 1e-6, 1000) || !inRange(g.car.maxSteerDeg, 1e-6, 720) ||
      !inRange(g.car.latGrip, 1e-6, 1000) || !inRange(g.car.dirtGrip, 0, 1000) ||
      !(g.car.accelFadeStart >= 0 && g.car.accelFadeStart < 1) ||
      !inRange(g.car.boostDuration, 0, 1000))
    return fail("trace car constants are out of range");
  g.surf.name = str("surfaceName");
  auto surfNum = [&](const char* k, double& dst) {
    const r2w::Json* v = surfJ->get(k);
    if (!v || v->type != r2w::Json::NUM || !std::isfinite(v->number)) return false;
    dst = v->number;
    return true;
  };
  if (!surfNum("grip", g.surf.grip) || !surfNum("drag", g.surf.drag) ||
      !surfNum("topMul", g.surf.topMul))
    return fail("trace surface constants are incomplete");
  if (!inRange(g.surf.grip, 1e-6, 1000) || !inRange(g.surf.drag, 0, 1000) ||
      !inRange(g.surf.topMul, 1e-6, 100))
    return fail("trace surface constants are out of range");
  const r2w::Json* dirtJ = surfJ->get("dirt");
  if (dirtJ && dirtJ->type != r2w::Json::BOOL) return fail("trace surface dirt flag is not a boolean");
  g.surf.dirt = dirtJ && dirtJ->boolean;
  g.wetness = num("wetness", 0);
  if (!inRange(g.wetness, 0, 1)) return fail("trace wetness is out of range");
  g.compound = str("compound");
  if (g.compound.empty()) return fail("trace has no tyre compound");
  const r2w::Json* gripJ = t.get("grip");
  if (gripJ) {
    if (gripJ->type != r2w::Json::NUM || !inRange(gripJ->number, 1e-6, 1e6))
      return fail("trace grip is out of range");
    g.grip = gripJ->number;
  } else {
    g.grip = g.car.latGrip * g.surf.grip;
  }
  const r2w::Json* boostJ = t.get("boost");
  if (boostJ && boostJ->type != r2w::Json::BOOL) return fail("trace boost flag is not a boolean");
  const bool boost = boostJ && boostJ->boolean;

  // The preset the drive solved with, reconstructed field for field. The trace
  // records post-clamp numbers, which is exactly what `solveLivePlan` received.
  const r2w::Json* pj = t.get("preset");
  if (!pj || pj->type != r2w::Json::OBJ) return fail("trace has no preset");
  DrivePreset recorded;
  recorded.track = trackId;
  recorded.weather = weatherBand(g.wetness);
  recorded.tyre = g.compound;
  for (const char* f : kWitnessFields) {
    const r2w::Json* v = pj->get(f);
    if (!v || v->type != r2w::Json::NUM || !inRange(v->number, -1e6, 1e6))
      return fail(std::string("trace preset has no valid ") + f);
    *presetField(recorded, f) = v->number;
  }
  recorded.source = "recorded";

  std::string src;
  PresetStore store;
  try {
    store = loadPresetStore(a.presets.empty() ? "presets/presets.txt" : a.presets, src);
  } catch (const std::exception& e) {
    return fail(std::string("cannot load presets: ") + e.what());
  }
  DrivePreset candidate = resolvePreset(store, trackId, g.wetness, g.compound, true);
  if (a.reserveSet) candidate.reserve = a.reserve;
  clampPreset(candidate);

  std::string why;
  LivePlan basePlan, candPlan;
  if (!solveLivePlan(track, g, boost, recorded, basePlan, why, false))
    return fail("cannot re-solve the recorded preset: " + why);
  if (!solveLivePlan(track, g, boost, candidate, candPlan, why, false))
    return fail("cannot solve the candidate preset: " + why);

  const r2w::Json* planJ = t.get("plan");
  const r2w::Json* traceFlyJ = planJ ? planJ->get("fly") : nullptr;
  const double traceFly = traceFlyJ ? traceFlyJ->numOr(0) : 0;
  const r2w::Json* steps = t.get("steps");
  std::vector<double> xs, ys;
  if (!arr(steps, "x", xs) || !arr(steps, "y", ys)) return fail("trace has no per-step path");
  if (xs.empty() || xs.size() != ys.size()) return fail("trace path is empty or mismatched");

  std::printf("replay: %s\n", a.trace.c_str());
  std::printf("  track %s, %d nodes, %zu recorded steps\n", trackId.c_str(), track.n, xs.size());
  std::printf("  recorded preset [%s]: util %.2f reserve %.2f flick %.0f-%.0f m at %.2f, apex %.0f-%.0f m\n",
              recorded.source.c_str(), recorded.util, recorded.reserve, recorded.flickStart,
              recorded.flickStart + recorded.flickLen, recorded.flickUtil, recorded.apexStart,
              recorded.apexStart + recorded.apexLen);
  std::printf("  store preset [%s]: util %.2f reserve %.2f flick %.0f-%.0f m at %.2f, apex %.0f-%.0f m%s\n",
              candidate.source.c_str(), candidate.util, candidate.reserve, candidate.flickStart,
              candidate.flickStart + candidate.flickLen, candidate.flickUtil, candidate.apexStart,
              candidate.apexStart + candidate.apexLen, a.reserveSet ? " (--reserve)" : "");
  std::printf("\n  recorded plan: fly %.4f s\n", traceFly);
  std::printf("  re-solved recorded preset: fly %.4f s (%+.4f s vs the trace -- solve determinism)\n",
              basePlan.fly.time, basePlan.fly.time - traceFly);
  std::printf("  candidate plan: fly %.4f s (%+.4f s vs the recorded preset), standing %.4f s\n",
              candPlan.fly.time, candPlan.fly.time - basePlan.fly.time, candPlan.stand.time);

  const PathMargin m = measurePath(xs, ys, candPlan, track.ds);
  std::printf("\n  recorded path against the candidate line:\n");
  std::printf("    min asphalt margin %.2f m at s %.1f\n", m.minEdge, m.atS);
  if (m.pinch >= 0 && m.pinchMin < 1e8)
    std::printf("    pinch node %d: %.2f m to the asphalt edge\n", m.pinch, m.pinchMin);
  std::printf("    max |offset| %.2f m, %d step(s) past the asphalt edge, %d node(s) under 0.05 m\n",
              m.maxOffset, m.offSteps, m.tightNodes);
  const bool safe = m.offSteps == 0;
  std::printf("\n  (lap times are the solver's; the margin is the path the car actually drove)\n");
  std::printf("  verdict: %s\n",
              safe ? "the recorded path stays on the asphalt with this line"
                   : "the change puts the recorded path off the asphalt");

  if (!a.out.empty()) {
    std::ostringstream o;
    o << "{\"trace\": \"" << a.trace << "\", \"track\": \"" << trackId << "\", \"steps\": "
      << xs.size() << ", \"recorded_fly\": " << traceFly << ", \"resolved_fly\": " << basePlan.fly.time
      << ", \"candidate_fly\": " << candPlan.fly.time << ", \"min_edge\": " << m.minEdge
      << ", \"min_edge_s\": " << m.atS << ", \"pinch_min\": " << m.pinchMin
      << ", \"max_offset\": " << m.maxOffset << ", \"off_steps\": " << m.offSteps
      << ", \"tight_nodes\": " << m.tightNodes << ", \"safe\": " << (safe ? "true" : "false")
      << "}\n";
    if (!writeAll(a.out, o.str())) {
      std::cerr << "replay: cannot write " << a.out << "\n";
      return 1;
    }
    std::printf("wrote %s\n", a.out.c_str());
  }
    if (sink) {
    std::ostringstream j;
    j << "{\"command\":\"replay\",\"ok\":" << (safe ? "true" : "false")
      << ",\"trace\":" << r2w::jsonQuote(a.trace)
      << ",\"track\":" << r2w::jsonQuote(trackId)
      << ",\"steps\":" << xs.size()
      << ",\"recorded_fly\":" << traceFly
      << ",\"resolved_fly\":" << basePlan.fly.time
      << ",\"candidate_fly\":" << candPlan.fly.time
      << ",\"min_edge\":" << m.minEdge
      << ",\"off_steps\":" << m.offSteps
      << ",\"tight_nodes\":" << m.tightNodes
      << ",\"safe\":" << (safe ? "true" : "false") << "}";
    sink->emit(j.str());
  }
  return safe ? 0 : 1;


}

void usage() {
  std::cout << "r2w_pilot — race2win.xyz practice mapper / planner / pilot\n\n"
               "  r2w_pilot selftest\n"
               "  r2w_pilot verify --fixture <tracks.bin> --laps <perfect-laps.json> [--out report.json]\n"
               "                      [--summary <file.md>] [--jobs N] [--lat-util F]\n"
               "                   re-solve every circuit and compare lap times against the JS\n"
               "                   reference's perfect laps; --summary appends a max-delta table\n"
               "  r2w_pilot survey --fixture <tracks.bin> --out <presets.txt> [--jobs N] [--diff]\n"
               "                      [--json: one machine-readable document on stdout]\n"
               "                   derive one track row per circuit (offline geometry)\n"
               "                   --diff reports what overwriting the store would change and\n"
               "                   writes nothing; a write backs the store up to <out>.bak\n"
               "                   either mode fails when a marker no longer names this fixture\n"
               "  r2w_pilot presets [--presets <file>] [--fixture <tracks.bin>] [--json]\n"
               "                   show the (track, weather, tyre) store and its coverage\n"
               "                   <tracks.bin> defaults to test/fixture/tracks.bin, so a bare\n"
               "                   run still fails on a marker the fixture no longer matches\n"
               "  r2w_pilot fixture [--fixture <tracks.bin>] [--manifest <manifest.json>] [--json]\n"
               "                   validate the offline fixture against its manifest\n"
               "  r2w_pilot cdp-selftest [--chrome <path>] [--port N] [--headed] [--no-sandbox]\n"
               "                        [--chrome-log <file>]\n"
               "  r2w_pilot probe --url <url> [--chrome <path>] [--out probe.json] [--wait ms]\n"
               "                    [--click <text-regex>] [--port N] [--headed] [--no-sandbox]\n"
               "                    [--chrome-log <file>]\n"
               "  r2w_pilot map [--url <url>] [--click <text-regex>]... [--wait ms] [--out map.json]\n"
               "                [--fixture tracks.bin] [--presets <file>] [--port N] [--headed] [--no-sandbox]\n"
               "                [--chrome-log <file>] [--attach <port>]\n"
               "  r2w_pilot drive [--url <url>] [--click <text-regex>]... [--wait ms] [--seconds s]\n"
               "                   [--track <course-id-or-name>] [--reserve <metres>] [--laps N]\n"
               "                   [--plan: resolve + solve offline, no browser; needs --track]\n"
               "                   [--weather <band>] [--tyre <compound>]   (--plan only)\n"
               "                   [--save-triple: write a clean lap's row into the store itself]\n"
               "                     backs the store up to <path>.bak, then re-runs the\n"
               "                     survey --diff gate and restores the backup if it fails\n"
               "                   [--presets <file>] [--trace <recording.json>]\n"
               "                   [--out status.json]\n"
               "                   [--port N] [--headed] [--no-sandbox]\n"
               "                   [--chrome-log <file>] [--attach <port>]\n"
               "  r2w_pilot replay --trace <recording.json> [--presets <file>] [--reserve <metres>]\n"
               "                   [--out report.json]\n"
               "                   re-solve and check a recorded drive offline (no Chrome)\n";
}

// What each browser command reads, so parseBrowserArgs can reject a flag that a
// command would otherwise take and silently ignore. Flags every browser command
// shares (--chrome, --port, --attach, --chrome-log, --headed, --no-sandbox,
// --json) need no capability.
BrowserArgs parseBrowserArgs(int argc, char** argv, unsigned caps) {
  BrowserArgs a;
  const bool session = (caps & kCapsSession) != 0;
  const bool eval = (caps & kCapsEval) != 0;
  const bool solve = (caps & kCapsSolve) != 0;
  const bool drive = (caps & kCapsDrive) != 0;
  for (int i = 2; i < argc; i++) {
    const std::string k = argv[i];
    auto take = [&] {
      if (i + 1 >= argc) flagFail("missing value for " + k);
      return std::string(argv[++i]);
    };
    if (k == "--chrome") a.chrome = take();
    else if (k == "--url" && session) a.url = take();
    else if (k == "--out" && session) a.out = take();
    else if (k == "--click" && session) a.clicks.push_back(take());
    else if (k == "--eval" && eval) a.evals.push_back(take());
    else if (k == "--fixture" && solve) a.fixture = take();
    else if (k == "--track" && drive) a.track = take();
    else if (k == "--presets" && solve) a.presets = take();
    else if (k == "--trace" && drive) a.trace = take();
    else if (k == "--chrome-log") a.chromeLog = take();
    else if (k == "--port") intFlag(k, take(), 1, 65535, a.port);
    else if (k == "--attach") intFlag(k, take(), 1, 65535, a.attachPort);
    else if (k == "--wait" && session) {
      intFlag(k, take(), 0, 3600000, a.waitMs);
      a.waitSet = true;
    }     else if (k == "--seconds" && drive) realFlag(k, take(), 0.1, 86400.0, a.seconds);
    else if (k == "--reserve" && drive) {
      realFlag(k, take(), 0.0, 1000.0, a.reserve);
      a.reserveSet = true;
    } else if (k == "--laps" && drive) intFlag(k, take(), 0, 1000, a.laps);
    else if (k == "--weather" && drive) a.weather = take();
    else if (k == "--tyre" && drive) a.tyre = take();
    else if (k == "--plan" && drive) a.plan = true;
    else if (k == "--save-triple" && drive) a.saveTriple = true;
    else if (k == "--json") a.json = true;
    else if (k == "--headed") a.headless = false;
    else if (k == "--headless") a.headless = true;
    else if (k == "--no-sandbox") a.noSandbox = true;
    else flagFail("unknown option " + k);
  }
  return a;
}

}  // namespace

int main(int argc, char** argv) {
  // Progress must be visible even when stdout is a pipe or a log file.
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::cout << std::unitbuf;
  if (argc < 2) {
    usage();
    return 2;
  }
  const std::string cmd = argv[1];
  g_json = jsonRequested(argc, argv);
  try {
  if (cmd == "selftest") {
    for (int i = 2; i < argc; i++)
      if (std::string(argv[i]) != "--json") flagFail("unknown option " + std::string(argv[i]));
    r2w::JsonSink sink(g_json);
    return cmdSelftest(&sink);
  }
  if (cmd == "verify") {
    VerifyArgs a;
    for (int i = 2; i < argc; i++) {
      const std::string k = argv[i];
      auto take = [&] {
        if (i + 1 >= argc) flagFail("missing value for " + k);
        return std::string(argv[++i]);
      };
      if (k == "--fixture") a.fixture = take();
      else if (k == "--laps") a.laps = take();
      else if (k == "--out") a.out = take();
      else if (k == "--summary") a.summary = take();
      else if (k == "--jobs") intFlag(k, take(), 1, 1024, a.jobs);
      else if (k == "--lat-util") {
        const std::string v = take();
        try {
          a.latUtil = std::stod(v);
        } catch (const std::exception&) {
          flagFail("bad value for --lat-util: " + v);
        }
        if (!(a.latUtil > 0 && a.latUtil <= 2)) flagFail("--lat-util must be above 0 and at most 2");
      }
      else if (k == "--json") a.json = true;
      else flagFail("unknown option " + k);
    }
    if (a.fixture.empty() || a.laps.empty()) flagFail("verify needs --fixture and --laps");
    r2w::JsonSink sink(a.json);
    return cmdVerify(a, &sink);
  }
  if (cmd == "survey") {
    SurveyArgs a;
    for (int i = 2; i < argc; i++) {
      const std::string k = argv[i];
      auto take = [&] {
        if (i + 1 >= argc) flagFail("missing value for " + k);
        return std::string(argv[++i]);
      };
      if (k == "--fixture") a.fixture = take();
      else if (k == "--out") a.out = take();
      else if (k == "--diff") a.diff = true;
      else if (k == "--json") a.json = true;
      else if (k == "--jobs") intFlag(k, take(), 1, 1024, a.jobs);
      else flagFail("unknown option " + k);
    }
    if (a.fixture.empty() || a.out.empty()) flagFail("survey needs --fixture and --out");
    r2w::JsonSink sink(a.json);
    return cmdSurvey(a, &sink);
  }
  if (cmd == "presets") {
    PresetsArgs a;
    for (int i = 2; i < argc; i++) {
      const std::string k = argv[i];
      auto take = [&] {
        if (i + 1 >= argc) flagFail("missing value for " + k);
        return std::string(argv[++i]);
      };
      if (k == "--presets") a.file = take();
      else if (k == "--fixture") a.fixture = take();
      else if (k == "--json") a.json = true;
      else flagFail("unknown option " + k);
    }
    r2w::JsonSink sink(a.json);
    return cmdPresets(a, &sink);
  }
  if (cmd == "fixture") {
    FixtureArgs a;
    for (int i = 2; i < argc; i++) {
      const std::string k = argv[i];
      auto take = [&] {
        if (i + 1 >= argc) flagFail("missing value for " + k);
        return std::string(argv[++i]);
      };
      if (k == "--fixture") a.fixture = take();
      else if (k == "--manifest") { a.manifest = take(); a.manifestSet = true; }
      else if (k == "--json") a.json = true;
      else flagFail("unknown option " + k);
    }
    r2w::JsonSink sink(a.json);
    return cmdFixture(a, &sink);
  }
  if (cmd == "cdp-selftest") return cmdCdpSelftest(parseBrowserArgs(argc, argv, 0));
  if (cmd == "map") {
    BrowserArgs a = parseBrowserArgs(argc, argv, kCapsSession | kCapsSolve);
    if (a.url.empty() && a.attachPort == 0) a.url = "https://race2win.xyz/";
    if (a.clicks.empty()) a.clicks.push_back("PRACTICE");
    if (a.out.empty()) a.out = "map.json";
    if (!a.waitSet) a.waitMs = 30000;
    return cmdMap(a);
  }
  if (cmd == "drive") {
    BrowserArgs a = parseBrowserArgs(argc, argv, kCapsSession | kCapsSolve | kCapsDrive);
    if (a.url.empty() && a.attachPort == 0) a.url = "https://race2win.xyz/";
    if (a.clicks.empty()) a.clicks.push_back("PRACTICE");
    if (!a.waitSet) a.waitMs = 90000;
    r2w::JsonSink sink(a.json);
    return cmdDrive(a, &sink);
  }
  if (cmd == "replay") {
    ReplayArgs a;
    for (int i = 2; i < argc; i++) {
      const std::string k = argv[i];
      auto take = [&] {
        if (i + 1 >= argc) flagFail("missing value for " + k);
        return std::string(argv[++i]);
      };
      if (k == "--trace") a.trace = take();
      else if (k == "--presets") a.presets = take();
      else if (k == "--out") a.out = take();
      else if (k == "--reserve") {
        realFlag(k, take(), 0.0, 1000.0, a.reserve);
        a.reserveSet = true;
      } else if (k == "--json") a.json = true;
      else flagFail("unknown option " + k);
    }
    if (a.trace.empty()) flagFail("replay needs --trace");
    r2w::JsonSink sink(a.json);
    return cmdReplay(a, &sink);
  }
  if (cmd == "probe") {
    BrowserArgs a = parseBrowserArgs(argc, argv, kCapsSession | kCapsEval);
    if (a.url.empty() && a.attachPort == 0) flagFail("probe needs --url (or --attach <port>)");
    return cmdProbe(a);
  }
  if (g_json) {
    std::printf("{\"ok\":false,\"error\":\"unknown command: %s\"}\n", r2w::jsonEscape(cmd).c_str());
  } else {
    usage();
  }
    return 2;
  } catch (const CliError& e) {
    std::cerr << e.msg << "\n";
    if (g_json) std::printf("{\"ok\":false,\"error\":\"%s\"}\n", r2w::jsonEscape(e.msg).c_str());
    return 2;
  }
}
