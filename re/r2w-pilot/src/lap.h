#pragma once

#include <vector>

#include "model.h"

namespace r2w {

// Signed curvature of a closed polyline (+ = left-hand turn, dtheta/ds).
std::vector<double> curvature(const std::vector<double>& x, const std::vector<double>& y, int span = 2,
                              double minRadius = 1.2);

// Greedy boost schedule laid over a reference speed profile.
std::vector<unsigned char> scheduleBoost(const std::vector<double>& vref, const std::vector<double>& seg,
                                         double boostDur, double recharge, double top);

Profile solveLap(const Line& line, const Car& car, const Surface& surf, const SolveOpts& opts = {});

}  // namespace r2w
