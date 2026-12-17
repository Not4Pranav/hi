// Preset store implementation; declarations live in presets.h.
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "presets.h"

namespace r2w::pilot {

// The global row: the measured dry-soft figures with no flick or apex window
// (an unmeasured geometry has no known sweep or drift, so the cap stays
// everywhere and the reserve is uniform).
TrackPreset fallbackTrack() {
  TrackPreset p;
  p.id = "*";
  return p;
}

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
                          const std::string& compound, bool quiet) {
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
                         std::vector<std::string>* collected) {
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
                        const char* prefix, std::vector<std::string>* collected) {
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
                              const char* prefix, std::vector<std::string>* collected) {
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

}  // namespace r2w::pilot
