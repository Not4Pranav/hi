// Preset store for the live follower: one row per (track, weather, tyre).
//
// Split out of main.cpp. Everything here is pure data and file handling: it
// does not touch Chrome, the network or the solver.
#pragma once

#include <map>
#include <string>
#include <vector>

#include "fixture.h"

namespace r2w::pilot {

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

// The follower caps its corner speed at this fraction of the lateral grip
// (control.h, UTIL) to keep some steering authority. The profile is solved at
// the same fraction: solving at the full limit puts the plan's corner speeds
// above the cap, so the follower has to brake *inside* the corner to reach it,
// and the game cuts yaw exactly while the pedal is down -- the car runs wide in
// the corners the line needs rotation. At the cap, the plan's own backward brake
// pass prepares the entry instead. Carried to the page as plan.util.
constexpr double LATERAL_UTIL = 0.85;  // measured starting point, see kTrackPresets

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

struct WeatherPreset {
  const char* name;
  double utilMul;
  double reserveAdd;
  double flickMul;
};

struct TyrePreset {
  const char* compound;
  double utilMul;
  double reserveAdd;
  double flickMul;
};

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

// Measured rows only. A row exists when that circuit has been driven; any
// circuit without a row falls back to the global row and says so at run time.
// Measured so far: pebble-hill-kart / dry / soft -- the two Race drives at 0.15
// (`fixline-r015`), the 16-lap alternating trim decision (`ab-t02`/`ab-t03`),
// plus the flick window below.
inline const std::vector<TrackPreset> kMeasuredTracks = {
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
inline constexpr WeatherPreset kWeatherPresets[] = {
    {"dry", 1.00, 0.00, 1.00}, {"overcast", 0.99, 0.01, 0.99}, {"wet", 0.97, 0.03, 0.97}};
inline constexpr TyrePreset kTyrePresets[] = {
    {"soft", 1.00, 0.00, 1.00}, {"hard", 0.99, 0.01, 0.99}, {"wet", 0.98, 0.02, 0.98}};

// Weather and tyre names, and the numbers a store row may carry.
const char* weatherBand(double wetness);
double bandWetness(const std::string& band);
bool presetNumber(const std::string& s, double& out);
bool weatherBandOk(const std::string& band);
bool tyreCompoundOk(const std::string& compound);

// The values a measured marker records, in the order they are printed: every
// field the resolved preset hands the planner, so retuning a constant or a
// weather/tyre multiplier invalidates the row instead of slipping past a
// window-only witness.
inline constexpr const char* const kWitnessFields[] = {"util",      "reserve",  "flickUtil", "flickStart",
                                     "flickLen",   "apexReserve", "apexStart", "apexLen",
                                     "holdStart",  "holdSpan", "trimFrom",   "trimFull",
                                     "trimBack",   "trimTo",    "trimDepth"};

// Store rows and markers: load, resolve, clamp and write back.
TrackPreset fallbackTrack();
bool setTrackField(TrackPreset& t, const std::string& key, const std::string& val, std::string& why);
double* presetField(DrivePreset& p, const std::string& k);
void applyTriple(DrivePreset& p, const std::map<std::string, double>& v);
void clampPreset(DrivePreset& p);
std::string measuredTripleRow(const DrivePreset& p, bool pinReserve);
std::string tripleStoreText(const std::string& prev, const std::string& key, const std::string& row,
                            bool& replaced);
bool confidenceWord(const std::string& w);
void addTriple(PresetStore& s, const TriplePreset& tri, const std::string& path, int ln);
void validateTripleKeys(const PresetStore& s, const std::string& path);
PresetStore loadPresetStore(const std::string& path, std::string& source);
const TriplePreset* tripleFor(const PresetStore& s, const std::string& track, const std::string& weather,
                              const std::string& tyre);
std::string measuredTripleNote(const PresetStore& store, const DrivePreset& p, const std::string& path,
                               double lapTime);
std::string tripleRowRefusal(const PresetStore& store, const std::string& trackId);
DrivePreset resolvePreset(const PresetStore& store, const std::string& trackId, double wetness,
                          const std::string& compound, bool quiet = false);

// Staleness checks: witness values, derived rows and measured triples against
// the fixture they claim to come from.
int reportStaleWitnesses(const PresetStore& store, const char* prefix,
                         std::vector<std::string>* collected = nullptr);
std::string derivedGeometryNote(const TrackPreset& row, const std::vector<r2w::TrackFixture>& fx);
std::string tripleGeometryNote(const TriplePreset& tri, const std::vector<r2w::TrackFixture>& fx);
int reportStaleGeometry(const PresetStore& store, const std::vector<r2w::TrackFixture>& fx, const char* prefix,
                        std::vector<std::string>* collected = nullptr);
int reportStaleTripleGeometry(const PresetStore& store, const std::vector<r2w::TrackFixture>& fx,
                              const char* prefix, std::vector<std::string>* collected = nullptr);
std::string surveyStaleReport(const std::string& out, const std::vector<r2w::TrackFixture>& fx, int& count,
                              std::vector<std::string>& msgs);
const char* geometryLayerName(GeometryLayer l);
GeometryCheck presetGeometryCheck(const PresetStore& store, const DrivePreset& preset,
                                  const std::vector<r2w::TrackFixture>& fx);
std::string geometryFix(GeometryLayer layer, const std::string& fixture);
std::vector<std::string> presetLint(const PresetStore& store);

// Small shared helpers.
double medianOf(std::vector<double> a);
std::string fmt(const char* spec, double v);

}  // namespace r2w::pilot
