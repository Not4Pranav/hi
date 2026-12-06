// Core data types shared by the offline solver and (later) the live pilot.
//
// The offline solver is a straight port of re/rare2win/sim/{line,lap}.mjs.
// Field names and defaults mirror the JavaScript so the port can be compared
// number-for-number against sim/perfect-laps.json.
#pragma once

#include <string>
#include <vector>

namespace r2w {

struct Track {
  std::string id, name, family;
  int n = 0;
  double ds = 0, length = 0;
  std::vector<double> x, y, width, kappa;  // kappa as compiled by walkCircuit()
  // The live dump carries the asphalt half-width per side; width is what the
  // solver's corridor uses and is still 2*halfL, so adding these changes no
  // plan. Empty for offline fixtures, which have only width.
  std::vector<double> halfL, halfR;
};

struct Car {
  std::string id;
  double topSpeed = 0;
  double launchAccel = 0;
  double brakeDecel = 0;
  double maxSteerDeg = 0;
  double latGrip = 0;
  double dirtGrip = 1;
  double accelFadeStart = 0.7;  // cars.json has no such field -> default
  double boostDuration = 5;     // cars.json has no such field -> default
};

struct Surface {
  std::string name = "asphalt";
  double grip = 1, drag = 0, topMul = 1;
  bool dirt = false;
};

struct Line {
  int n = 0;
  double ds = 0, length = 0;
  std::vector<double> x, y, z, seg, lim, lo, hi;
  std::vector<double> kappa;  // optional: set by the caller after optimisation
  bool hasKappa = false;
  double objectiveTime = 0;
};

struct ProfileStats {
  int lapMs = 0;
  double avgSpeed = 0, topSpeed = 0, peakLatG = 0;
  double fullThrottlePct = 0, brakingPct = 0, fullSteerPct = 0, atTopPct = 0;
  double minSpeed = 0, boostSeconds = 0, maxVKappaOverG = 0;
  int brakeZones = 0, boostUses = 0;
};

struct Profile {
  double time = 0;
  std::vector<double> v, steer, throttle, brake;
  std::vector<unsigned char> boost;
  ProfileStats stats;
};

struct SolveOpts {
  const std::vector<unsigned char>* fixedBoost = nullptr;  // objective during line search
  bool useBoost = true;
  bool standing = false;
  // Fraction of the lateral grip the corner limit is solved at. 1.0 is the
  // grip limit; the live follower holds less than that to keep steering
  // authority, and solving at the same figure makes the plan's corner speeds
  // the ones it will actually run.
  double latUtil = 1.0;
  // Per-node override of latUtil, one entry per line node. The flick window is
  // solved at a higher utilisation than the rest of the lap: there the car
  // needs the rotation, and the cap's mid-corner dip is what made it arrive at
  // the sweep without it.
  const std::vector<double>* latUtilNodes = nullptr;
};

}  // namespace r2w
