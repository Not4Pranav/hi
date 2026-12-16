#include "line.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace r2w {
namespace {

constexpr double CLEAR = 0.55;

std::vector<double> thomas(int n, const std::vector<double>& diag, double off, const std::vector<double>& r) {
  std::vector<double> cp(n), dp(n), x(n);
  cp[0] = off / diag[0];
  dp[0] = r[0] / diag[0];
  for (int i = 1; i < n; i++) {
    const double m = diag[i] - off * cp[i - 1];
    cp[i] = off / m;
    dp[i] = (r[i] - off * dp[i - 1]) / m;
  }
  x[n - 1] = dp[n - 1];
  for (int i = n - 2; i >= 0; i--) x[i] = dp[i] - cp[i] * x[i + 1];
  return x;
}

}  // namespace

LinePrepared prepare(const Track& track, double clearance, const std::vector<double>* insideReserve) {
  const int N = track.n;
  if (N < 0 || track.x.size() < static_cast<size_t>(N) || track.y.size() < static_cast<size_t>(N) ||
      track.width.size() < static_cast<size_t>(N) || track.kappa.size() < static_cast<size_t>(N))
    throw std::runtime_error("prepare: track arrays are shorter than n");
  LinePrepared g;
  g.N = N;
  g.nx.assign(N, 0);
  g.ny.assign(N, 0);
  g.lim.assign(N, 0);
  g.lo.assign(N, 0);
  g.hi.assign(N, 0);
  for (int i = 0; i < N; i++) {
    const int a = (i - 1 + N) % N;
    const int b = (i + 1) % N;
    const double dx = track.x[b] - track.x[a];
    const double dy = track.y[b] - track.y[a];
    double len = std::hypot(dx, dy);
    if (len == 0) len = 1;
    g.nx[i] = -dy / len;  // unit left normal
    g.ny[i] = dx / len;
  }
  for (int i = 0; i < N; i++) {
    const double l = std::max(0.05, track.width[i] / 2 - clearance);
    g.lim[i] = l;
    const double k = track.kappa[i];
    g.hi[i] = k > 1e-3 ? std::min(l, 0.7 / k) : l;
    g.lo[i] = k < -1e-3 ? -std::min(l, 0.7 / -k) : -l;
  }
  // Extra room on the inside of a corner (left = +z, right = -z). The far side
  // keeps its full limit: a follower's cut turns the corner, it does not widen
  // the exit, so only the apex has to give way. The reserve is clipped to the
  // room that keeps the centreline feasible (see insideReserveRoom) so a caller
  // that asks for more than the corridor has still gets a solvable corridor
  // instead of an optimizeLine throw.
  if (insideReserve && static_cast<int>(insideReserve->size()) == N) {
    const std::vector<double> room = insideReserveRoom(track, clearance);
    for (int i = 0; i < N; i++) {
      const double m = std::min((*insideReserve)[i], room[i]);
      if (m <= 0) continue;
      if (track.kappa[i] > 1e-3) g.hi[i] = std::max(g.lo[i] + 0.05, g.hi[i] - m);
      else if (track.kappa[i] < -1e-3) g.lo[i] = std::min(g.hi[i] - 0.05, g.lo[i] + m);
    }
  }
  return g;
}

std::vector<double> insideReserveRoom(const Track& track, double clearance, double margin) {
  const int N = track.n;
  if (N < 0 || track.x.size() < static_cast<size_t>(N) || track.y.size() < static_cast<size_t>(N) ||
      track.width.size() < static_cast<size_t>(N) || track.kappa.size() < static_cast<size_t>(N))
    throw std::runtime_error("insideReserveRoom: track arrays are shorter than n");
  std::vector<double> room(N, 0.0);
  for (int i = 0; i < N; i++) {
    const double lim = std::max(0.05, track.width[i] / 2 - clearance);
    const double k = track.kappa[i];
    double r = 0.0;
    if (k > 1e-3) r = std::min(lim, 0.7 / k) - margin;
    else if (k < -1e-3) r = std::min(lim, 0.7 / -k) - margin;
    room[i] = std::max(0.0, r);
  }
  return room;
}

Line buildLine(const Track& track, const std::vector<double>& z, const LinePrepared& g) {
  const int N = g.N;
  if (N < 0 || track.x.size() < static_cast<size_t>(N) || track.y.size() < static_cast<size_t>(N) ||
      z.size() < static_cast<size_t>(N) || g.nx.size() < static_cast<size_t>(N) ||
      g.ny.size() < static_cast<size_t>(N))
    throw std::runtime_error("buildLine: arrays are shorter than n");
  Line ln;
  ln.n = N;
  ln.z = z;
  ln.x.assign(N, 0);
  ln.y.assign(N, 0);
  ln.seg.assign(N, 0);
  for (int i = 0; i < N; i++) {
    ln.x[i] = track.x[i] + z[i] * g.nx[i];
    ln.y[i] = track.y[i] + z[i] * g.ny[i];
  }
  double L = 0;
  for (int i = 0; i < N; i++) {
    const int j = (i + 1) % N;
    ln.seg[i] = std::hypot(ln.x[j] - ln.x[i], ln.y[j] - ln.y[i]);
    L += ln.seg[i];
  }
  ln.length = L;
  ln.ds = N > 0 ? L / N : 0.0;
  ln.lim = g.lim;
  ln.lo = g.lo;
  ln.hi = g.hi;
  return ln;
}

Line centreLine(const Track& track, double clearance) {
  const LinePrepared g = prepare(track, clearance);
  return buildLine(track, std::vector<double>(g.N, 0.0), g);
}

// M[k-1] + 4 M[k] + M[k+1] = 6 (z[k+1] - 2 z[k] + z[k-1]), periodic; h = 1.
std::vector<double> secondDerivs(const std::vector<double>& zc) {
  const int n = static_cast<int>(zc.size());
  if (n == 0) return {};
  std::vector<double> r(n, 0.0);
  for (int k = 0; k < n; k++) {
    r[k] = 6 * (zc[(k + 1) % n] - 2 * zc[k] + zc[(k - 1 + n) % n]);
  }
  const double b = 4;
  const double alpha = 1;
  const double beta = 1;
  const double gamma = -b;
  std::vector<double> diag(n, b);
  diag[0] = b - gamma;
  diag[n - 1] = b - (alpha * beta) / gamma;

  std::vector<double> x = thomas(n, diag, 1, r);
  std::vector<double> u(n, 0.0);
  u[0] = gamma;
  u[n - 1] = alpha;
  const std::vector<double> y = thomas(n, diag, 1, u);
  const double fact = (x[0] + (beta * x[n - 1]) / gamma) / (1 + y[0] + (beta * y[n - 1]) / gamma);
  for (int i = 0; i < n; i++) x[i] -= fact * y[i];
  return x;
}

double splineAt(const std::vector<double>& zc, const std::vector<double>& M, double u) {
  const int n = static_cast<int>(zc.size());
  if (n <= 0 || M.size() < static_cast<size_t>(n) || !std::isfinite(u)) return 0.0;
  const double fl = std::floor(u);
  const double rem = std::fmod(fl, static_cast<double>(n));
  int k = static_cast<int>(rem);
  if (k < 0) k += n;
  const int k1 = (k + 1) % n;
  const double f = u - fl;
  const double a = 1 - f;
  return (M[k] * a * a * a) / 6 + (M[k1] * f * f * f) / 6 + (zc[k] - M[k] / 6) * a + (zc[k1] - M[k1] / 6) * f;
}

Line optimizeLine(const Track& track, const std::function<double(const Line&)>& objective, double clearance,
                  const std::vector<std::pair<double, int>>& stages,
                  const std::function<void(double, int, double, double, int)>& onSweep,
                  const std::vector<double>* insideReserve) {
  const LinePrepared g = prepare(track, clearance, insideReserve);
  const int N = g.N;
  auto controlCount = [](double length, double spacing) {
    const double kd = length / spacing;
    if (!(kd > 0.0) || !std::isfinite(kd) || kd > 100000.0) return 12;
    return std::max(12, static_cast<int>(std::lround(kd)));
  };
  const double firstSpacing = stages.empty() ? 12.0 : stages.front().first;
  int K = controlCount(track.length, firstSpacing);

  auto sample = [&](const std::vector<double>& zc, const std::vector<double>& M) -> std::optional<std::vector<double>> {
    std::vector<double> z(N, 0.0);
    for (int i = 0; i < N; i++) {
      const double u = static_cast<double>(static_cast<long long>(i) * K) / static_cast<double>(N);
      const double v = splineAt(zc, M, u);
      if (v < g.lo[i] - 1e-9 || v > g.hi[i] + 1e-9) return std::nullopt;
      z[i] = v;
    }
    return z;
  };

  std::vector<double> zc(K, 0.0);
  std::vector<double> M = secondDerivs(zc);
  std::optional<std::vector<double>> z = sample(zc, M);
  if (!z) throw std::runtime_error("optimizeLine: zero offset failed feasibility");
  double best = objective(buildLine(track, *z, g));
  std::vector<double> bestZ = *z;
  double maxLim = 0;
  for (double v : g.lim) maxLim = std::max(maxLim, v);

  for (const auto& stage : stages) {
    const double spacing = stage.first;
    const int sweeps = stage.second;
    const int nextK = controlCount(track.length, spacing);
    if (nextK != K) {
      std::vector<double> finer(nextK, 0.0);
      for (int j = 0; j < nextK; j++) {
        finer[j] = splineAt(zc, M, static_cast<double>(static_cast<long long>(j) * K) / static_cast<double>(nextK));
      }
      zc = finer;
      K = nextK;
      M = secondDerivs(zc);
    }
    double step = std::min(1.8, 0.6 * maxLim);
    for (int sweep = 0; sweep < sweeps; sweep++) {
      int improved = 0;
      for (int k = 0; k < K; k++) {
        for (int d = 0; d < 2; d++) {
          const double dir = d == 0 ? 1.0 : -1.0;
          zc[k] += dir * step;
          M = secondDerivs(zc);
          z = sample(zc, M);
          if (z) {
            const double t = objective(buildLine(track, *z, g));
            if (t < best - 1e-4) {
              best = t;
              bestZ = *z;
              improved++;
              continue;
            }
          }
          zc[k] -= dir * step;
          M = secondDerivs(zc);
        }
      }
      if (onSweep) onSweep(spacing, sweep, best, step, improved);
      if (improved == 0 && step < 0.05) break;
      step *= 0.55;
    }
  }

  Line line = buildLine(track, bestZ, g);
  line.objectiveTime = best;
  return line;
}

LineAudit lineAudit(const Line& line) {
  LineAudit a;
  if (line.n < 0 || line.z.size() < static_cast<size_t>(line.n) ||
      line.lim.size() < static_cast<size_t>(line.n)) {
    a.inside = false;
    return a;
  }
  for (int i = 0; i < line.n; i++) {
    const double f = std::fabs(line.z[i]) / std::max(1e-6, line.lim[i]);
    if (f > a.maxOffsetFrac) a.maxOffsetFrac = f;
    if (std::fabs(line.z[i]) > line.lim[i] + 1e-6) a.inside = false;
  }
  return a;
}

}  // namespace r2w
