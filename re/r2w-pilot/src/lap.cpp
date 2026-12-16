#include "lap.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace r2w {
namespace {

constexpr double PI = 3.14159265358979323846;
constexpr double G_ACC = 9.81;

double clampd(double v, double lo, double hi) {
  if (std::isnan(v)) return 0.0;
  return v < lo ? lo : v > hi ? hi : v;
}

}  // namespace

std::vector<double> curvature(const std::vector<double>& x, const std::vector<double>& y, int span,
                              double minRadius) {
  const int N = static_cast<int>(std::min(x.size(), y.size()));
  std::vector<double> k(N, 0.0);
  for (int i = 0; i < N; i++) {
    const int a = static_cast<int>(((static_cast<long long>(i) - span) % N + N) % N);
    const int b = i;
    const int c = static_cast<int>(((static_cast<long long>(i) + span) % N + N) % N);
    const double ax = x[a], ay = y[a];
    const double bx = x[b], by = y[b];
    const double cx = x[c], cy = y[c];
    const double d = 2 * (ax * (by - cy) + bx * (cy - ay) + cx * (ay - by));
    if (std::fabs(d) < 1e-12) continue;
    const double ux =
        ((ax * ax + ay * ay) * (by - cy) + (bx * bx + by * by) * (cy - ay) + (cx * cx + cy * cy) * (ay - by)) / d;
    const double uy =
        ((ax * ax + ay * ay) * (cx - bx) + (bx * bx + by * by) * (ax - cx) + (cx * cx + cy * cy) * (bx - ax)) / d;
    const double R = std::hypot(ax - ux, ay - uy);
    const double cross = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
    k[i] = (cross > 0 ? 1.0 : -1.0) / std::max(minRadius, R);
  }
  return k;
}

std::vector<unsigned char> scheduleBoost(const std::vector<double>& vref, const std::vector<double>& seg,
                                         double boostDur, double recharge, double top) {
  if (vref.size() != seg.size()) throw std::invalid_argument("scheduleBoost: vref and seg sizes differ");
  const int N = static_cast<int>(vref.size());
  double charge = 1;
  double active = 0;
  std::vector<unsigned char> mask(N, 0);
  for (int i = 0; i < N; i++) {
    const double dt = seg[i] / std::max(0.5, vref[i]);
    if (active > 0) {
      mask[i] = 1;
      active -= dt;
      continue;
    }
    bool flat = true;
    double look = 0;
    int j = i;
    while (look < 1.2) {
      const int jn = (j + 1) % N;
      if (vref[jn] < vref[j] - 0.25) {
        flat = false;
        break;
      }
      look += seg[j] / std::max(1.0, vref[j]);
      j = jn;
      if (j == i) break;
    }
    if (charge >= 0.999 && flat && vref[i] > 0.75 * top) {
      mask[i] = 1;
      active = boostDur;
      charge = 0;
    } else {
      charge = std::min(1.0, charge + dt / recharge);
    }
  }
  return mask;
}

Profile solveLap(const Line& line, const Car& car, const Surface& surf, const SolveOpts& opts) {
  const int N = line.n;
  if (N < 0) throw std::invalid_argument("solveLap: negative node count");
  if (N == 0) return Profile{};
  if (line.x.size() < static_cast<size_t>(N) || line.y.size() < static_cast<size_t>(N))
    throw std::invalid_argument("solveLap: line geometry is shorter than n");
  std::vector<double> seg = line.seg;
  if (static_cast<int>(seg.size()) != N) seg.assign(N, line.ds);

  std::vector<double> tmpKappa;
  if (line.hasKappa && static_cast<int>(line.kappa.size()) == N) {
    tmpKappa = line.kappa;
  } else {
    tmpKappa = curvature(line.x, line.y);
  }
  const std::vector<double>& kappa = tmpKappa;

  const double gripMul = surf.grip * (surf.dirt ? car.dirtGrip : 1.0);
  const double g = car.latGrip * gripMul;
  // The corner limit can be solved below the grip the car has: the live
  // follower caps its speed at UTIL of the lateral grip so the wheel keeps
  // some headroom, and a plan that corners at the full limit asks it to brake
  // *inside* those corners to reach the cap. Solving at the same fraction
  // moves that shedding into the plan's own backward pass. The scrub term stays
  // on the full g -- that is what the tyres do, not a limit we chose to leave
  // on the table. `latUtilNodes` lets the plan lift that fraction over one
  // stretch (the flick window) while every other node keeps it.
  const double omega = car.maxSteerDeg * PI / 180.0;
  const double top = car.topSpeed * surf.topMul;
  const double fade = car.accelFadeStart;
  const double boostDur = car.boostDuration;
  const double recharge = 20;
  const bool standing = opts.standing;

  auto drive = [&](double v, bool boost) {
    const double t = std::min(1.0, v / (top * (boost ? 1.3 : 1.0)));
    const double r = t < fade ? 1.0 : std::pow(std::max(0.0, (1 - t) / (1 - fade)), 0.55);
    return car.launchAccel * (boost ? 1.5 : 1.0) * r;
  };
  auto scrub = [&](double v, double k) {
    const double u = std::min(1.0, (v * v * std::fabs(k)) / g);
    return u * u;
  };

  std::vector<double> vLat(N, 0.0);
  const bool utilByNode = opts.latUtilNodes && static_cast<int>(opts.latUtilNodes->size()) == N;
  for (int i = 0; i < N; i++) {
    const double util = utilByNode ? (*opts.latUtilNodes)[i] : opts.latUtil;
    const double k = std::max(std::fabs(kappa[i]), 1e-6);
    const double v = std::min(omega / k, std::sqrt(g * util / k));
    vLat[i] = std::max(1.5, std::min(v, top * 1.3));
  }

  std::vector<unsigned char> boost(N, 0);
  if (opts.fixedBoost) {
    const auto& fb = *opts.fixedBoost;
    for (int i = 0; i < N; i++) boost[i] = i < static_cast<int>(fb.size()) ? fb[i] : 0;
  }
  std::vector<double> v(N, 0.0);

  const int outerMax = opts.useBoost ? 4 : 1;
  for (int outer = 0; outer < outerMax; outer++) {
    v = vLat;
    for (int i = 0; i < N; i++) v[i] = std::min(v[i], boost[i] ? top * 1.3 : top);
    for (int iter = 0; iter < 60; iter++) {
      bool changed = false;
      for (int i = N - 1; i >= 0; i--) {
        const int j = (i + 1) % N;
        const double cap = std::sqrt(std::max(
            0.0, v[j] * v[j] + 2 * seg[i] * (car.brakeDecel + scrub(v[j], kappa[j]))));
        if (cap < v[i] - 1e-9) {
          v[i] = cap;
          changed = true;
        }
      }
      for (int i = 0; i < N; i++) {
        const int j = (i + 1) % N;
        const double acc = std::max(0.0, drive(v[i], boost[i] != 0) - scrub(v[i], kappa[i]));
        const double cap = std::sqrt(v[i] * v[i] + 2 * seg[i] * acc);
        if (cap < v[j] - 1e-9) {
          v[j] = cap;
          changed = true;
        }
      }
      if (!changed) break;
    }

    if (!opts.useBoost || opts.fixedBoost) break;

    const std::vector<unsigned char> next = scheduleBoost(v, seg, boostDur, recharge, top);
    bool same = true;
    for (int i = 0; i < N; i++) {
      if (next[i] != boost[i]) same = false;
    }
    boost = next;
    if (same && outer > 0) break;
  }

  // ---- standing start: traverse the lap once from rest ------------------
  // The reference JavaScript runs a single forward pass which only charges the
  // lateral limit through the scrub term, so a standing lap can ask for more
  // grip than the car has in a corner (and beat its own flying lap there). A
  // live run genuinely starts from rest, so this is a deliberate divergence
  // from sim/lap.mjs: the forward pass is intersected with vLat, and a backward
  // brake pass — which never constrains the start line — makes every corner
  // ahead reachable. Both passes only ever lower a speed, so the iteration is
  // monotone and settles at the fastest lap that is actually drivable.
  if (standing) {
    // A standing plan has to honour the same boost switch as the flying one:
    // with boost disabled the run gets no boost window and no 1.3x top cap.
    const std::vector<unsigned char> standBoost =
        opts.useBoost ? scheduleBoost(vLat, seg, boostDur, recharge, top) : std::vector<unsigned char>(N, 0);
    boost = standBoost;
    std::vector<double> cap(N, 0.0);
    for (int i = 0; i < N; i++) cap[i] = std::min(vLat[i], standBoost[i] ? top * 1.3 : top);
    std::vector<double> vs = cap;
    vs[0] = 0;
    for (int iter = 0; iter < 200; iter++) {
      bool changed = false;
      // forward: what the drive force reaches from rest, capped by the corner
      for (int i = 0; i < N - 1; i++) {
        const double acc = std::max(0.0, drive(vs[i], standBoost[i] != 0) - scrub(vs[i], kappa[i]));
        const double reach = std::min(std::sqrt(vs[i] * vs[i] + 2 * seg[i] * acc), cap[i + 1]);
        if (reach < vs[i + 1] - 1e-9) {
          vs[i + 1] = reach;
          changed = true;
        }
      }
      // backward: brake early enough for the corner ahead. Segment N-1 crosses
      // the finish line at speed, so it is not bound by vs[0] = 0.
      for (int i = N - 2; i >= 1; i--) {
        const double vn = vs[i + 1];
        const double brakeCap = std::sqrt(
            std::max(0.0, vn * vn + 2 * seg[i] * (car.brakeDecel + scrub(vn, kappa[i + 1]))));
        if (brakeCap < vs[i] - 1e-9) {
          vs[i] = brakeCap;
          changed = true;
        }
      }
      if (!changed) break;
    }
    v = vs;
  }

  auto vmAt = [&](int i) {
    const int j = (i + 1) % N;
    if (standing && i == N - 1) return std::max(0.5, v[N - 1]);
    return std::max(0.5, 0.5 * (v[i] + v[j]));
  };

  Profile p;
  p.v = v;
  p.boost = boost;
  p.steer.assign(N, 0);
  p.throttle.assign(N, 0);
  p.brake.assign(N, 0);

  double time = 0;
  double peakLat = 0;
  double topReached = 0;
  for (int i = 0; i < N; i++) {
    const double vm = vmAt(i);
    time += seg[i] / vm;
    topReached = std::max(topReached, v[i]);
    peakLat = std::max(peakLat, (v[i] * v[i] * std::fabs(kappa[i])) / G_ACC);
    const double yawMax = std::min(omega, g / std::max(v[i], 1e-3)) * std::min(1.0, v[i] / 1.5);
    p.steer[i] = yawMax < 1e-6 ? 0 : clampd((v[i] * kappa[i]) / yawMax, -1, 1);
    // The pedal is a step, and a node where the solver holds speed has a == 0
    // exactly: the last bits of this subtraction can then put it either side of
    // zero on another compiler, which flipped the throttle at one node per
    // circuit between g++ and MSVC while every speed matched. Treat an
    // acceleration inside the rounding noise as throttle, so the solved arrays
    // are identical across builds instead of differing at a boundary.
    const double a = seg[i] > 0.0 ? (vm * vm - v[i] * v[i]) / (2 * seg[i]) : 0.0;
    const double aNoise =
        seg[i] > 0.0 ? 1e-6 * std::max(1.0, (vm * vm + v[i] * v[i]) / (2 * seg[i])) : 1.0;
    if (a >= -aNoise) {
      p.throttle[i] = 1;
      p.brake[i] = 0;
    } else {
      p.throttle[i] = 0;
      p.brake[i] = clampd((-a - scrub(v[i], kappa[i])) / car.brakeDecel, 0, 1);
    }
  }

  double fullThrottle = 0;
  double braking = 0;
  double fullSteer = 0;
  double atTop = 0;
  double minSpeed = 1e300;
  int brakeZones = 0;
  int boostUses = 0;
  double boostTime = 0;
  bool inBrake = false;
  double brakeSpan = 0;
  bool inBoost = false;
  for (int i = 0; i < N; i++) {
    const double dt = seg[i] / vmAt(i);
    if (p.throttle[i] > 0.99) fullThrottle += dt;
    if (v[i] >= 0.97 * top) atTop += dt;
    minSpeed = std::min(minSpeed, v[i]);
    if (p.brake[i] > 0.05) {
      braking += dt;
      brakeSpan += dt;
      inBrake = true;
    } else if (inBrake) {
      if (brakeSpan > 0.12) brakeZones++;
      inBrake = false;
      brakeSpan = 0;
    }
    if (std::fabs(p.steer[i]) > 0.98) fullSteer += dt;
    if (boost[i]) {
      boostTime += dt;
      if (!inBoost) boostUses++;
      inBoost = true;
    } else {
      inBoost = false;
    }
  }
  if (inBrake && brakeSpan > 0.12) brakeZones++;

  double maxVK = 0;
  if (g > 0.0) {
    for (int i = 0; i < N; i++) maxVK = std::max(maxVK, (v[i] * v[i] * std::fabs(kappa[i])) / g);
  }

  p.time = time;
  const double ms = time * 1000.0;
  if (std::isfinite(ms)) {
    const double clamped = std::max(-2147483647.0, std::min(2147483647.0, ms));
    p.stats.lapMs = static_cast<int>(std::lround(clamped));
  } else {
    p.stats.lapMs = 0;
  }
  const bool timed = time > 0.0 && std::isfinite(time);
  p.stats.avgSpeed = timed ? line.length / time : 0.0;
  p.stats.topSpeed = topReached;
  p.stats.peakLatG = peakLat;
  p.stats.fullThrottlePct = timed ? (100 * fullThrottle) / time : 0.0;
  p.stats.brakingPct = timed ? (100 * braking) / time : 0.0;
  p.stats.fullSteerPct = timed ? (100 * fullSteer) / time : 0.0;
  p.stats.atTopPct = timed ? (100 * atTop) / time : 0.0;
  p.stats.minSpeed = minSpeed;
  p.stats.brakeZones = brakeZones;
  p.stats.boostUses = boostUses;
  p.stats.boostSeconds = boostTime;
  p.stats.maxVKappaOverG = maxVK;
  return p;
}

}  // namespace r2w
