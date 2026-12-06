#pragma once

#include <functional>
#include <optional>
#include <utility>
#include <vector>

#include "model.h"

namespace r2w {

struct LinePrepared {
  int N = 0;
  std::vector<double> nx, ny, lim, lo, hi;
};

// `insideReserve` (one value per node) is extra room kept on the *inside* of a
// corner, on top of `clearance`. The time-optimal line otherwise sits on the
// corridor edge, which is fine for the plan and not for a follower that cuts
// the apex; the reserve is how that cut is paid for. Zero on a straight.
LinePrepared prepare(const Track& track, double clearance = 0.55,
                     const std::vector<double>* insideReserve = nullptr);

// Per node: the widest inside reserve (metres) that still leaves the corridor a
// zero-offset solution, i.e. the inside limit with `margin` kept short of the
// centreline. Zero on a straight. A reserve wider than this at any node would
// push the corridor off the centreline and make optimizeLine throw.
std::vector<double> insideReserveRoom(const Track& track, double clearance = 0.55,
                                      double margin = 0.02);
Line buildLine(const Track& track, const std::vector<double>& z, const LinePrepared& g);
Line centreLine(const Track& track, double clearance = 0.55);

std::vector<double> secondDerivs(const std::vector<double>& zc);
double splineAt(const std::vector<double>& zc, const std::vector<double>& M, double u);

Line optimizeLine(
    const Track& track,
    const std::function<double(const Line&)>& objective,
    double clearance = 0.55,
    const std::vector<std::pair<double, int>>& stages = {{12.0, 3}, {6.0, 3}, {3.0, 4}},
    const std::function<void(double spacing, int sweep, double best, double step, int improved)>& onSweep = {},
    const std::vector<double>* insideReserve = nullptr);

struct LineAudit {
  bool inside = true;
  double maxOffsetFrac = 0;
};
LineAudit lineAudit(const Line& line);

}  // namespace r2w
