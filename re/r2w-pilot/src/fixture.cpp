#include "fixture.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>

namespace r2w {
namespace {

constexpr int64_t HEADER = 12;
constexpr int64_t PER_TRACK = 64 + 4 + 8 + 8 + 8 * 8 + 4 * 8;

uint32_t rdU32(const unsigned char* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

int32_t rdI32(const unsigned char* p) { return static_cast<int32_t>(rdU32(p)); }

double rdF64(const unsigned char* p) {
  uint64_t bits = 0;
  for (int i = 0; i < 8; i++) bits |= static_cast<uint64_t>(p[i]) << (8 * i);
  double d;
  std::memcpy(&d, &bits, sizeof(d));
  return d;
}

}  // namespace

std::string digest64(const unsigned char* data, size_t n) {
  uint64_t h = 14695981039346656037ULL;
  for (size_t i = 0; i < n; i++) {
    h ^= static_cast<uint64_t>(data[i]);
    h *= 1099511628211ULL;
  }
  char buf[17];
  std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
  return buf;
}

std::vector<TrackFixture> loadFixture(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot open fixture: " + path);
  const std::vector<unsigned char> buf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  if (buf.size() < static_cast<size_t>(HEADER)) throw std::runtime_error("fixture too short");
  if (std::memcmp(buf.data(), "R2WTRK1\0", 8) != 0) throw std::runtime_error("bad fixture magic");

  const int32_t count = rdI32(buf.data() + 8);
  if (count < 0) throw std::runtime_error("bad fixture count");
  // Every record needs at least its fixed header. Check the count against the
  // bytes actually present before reserve(), so a forged count cannot ask for
  // gigabytes from a small file.
  const int64_t avail = static_cast<int64_t>(buf.size()) - HEADER;
  if (static_cast<int64_t>(count) > avail / PER_TRACK)
    throw std::runtime_error("fixture truncated (header)");

  std::vector<TrackFixture> out;
  out.reserve(static_cast<size_t>(count));
  int64_t off = HEADER;
  for (int t = 0; t < count; t++) {
    if (off + PER_TRACK > static_cast<int64_t>(buf.size())) throw std::runtime_error("fixture truncated (header)");
    const unsigned char* p = buf.data() + off;
    const unsigned char* recordStart = p;
    TrackFixture rec;

    char id[65];
    std::memcpy(id, p, 64);
    id[64] = 0;
    rec.track.id = id;
    p += 64;

    rec.track.n = rdI32(p);
    p += 4;
    rec.track.ds = rdF64(p);
    p += 8;
    rec.track.length = rdF64(p);
    p += 8;

    Car& c = rec.car;
    c.topSpeed = rdF64(p); p += 8;
    c.launchAccel = rdF64(p); p += 8;
    c.brakeDecel = rdF64(p); p += 8;
    c.maxSteerDeg = rdF64(p); p += 8;
    c.latGrip = rdF64(p); p += 8;
    c.dirtGrip = rdF64(p); p += 8;
    c.accelFadeStart = rdF64(p); p += 8;
    c.boostDuration = rdF64(p); p += 8;

    rec.surface.grip = rdF64(p); p += 8;
    rec.surface.drag = rdF64(p); p += 8;
    rec.surface.topMul = rdF64(p); p += 8;
    rec.surface.dirt = rdF64(p) != 0; p += 8;

    const int n = rec.track.n;
    if (n <= 0) throw std::runtime_error("bad node count in fixture");
    const int64_t need = PER_TRACK + static_cast<int64_t>(n) * 8 * 4;
    if (off + need > static_cast<int64_t>(buf.size())) throw std::runtime_error("fixture truncated (arrays)");

    rec.track.x.resize(n);
    rec.track.y.resize(n);
    rec.track.width.resize(n);
    rec.track.kappa.resize(n);
    for (int i = 0; i < n; i++) { rec.track.x[i] = rdF64(p); p += 8; }
    for (int i = 0; i < n; i++) { rec.track.y[i] = rdF64(p); p += 8; }
    for (int i = 0; i < n; i++) { rec.track.width[i] = rdF64(p); p += 8; }
    for (int i = 0; i < n; i++) { rec.track.kappa[i] = rdF64(p); p += 8; }

    rec.digest = digest64(recordStart, static_cast<size_t>(need));
    off += need;
    out.push_back(std::move(rec));
  }
  return out;
}

}  // namespace r2w
