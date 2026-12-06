#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "model.h"

namespace r2w {

// One compiled track plus the car/surface the JS report used for it.
struct TrackFixture {
  Track track;
  Car car;
  Surface surface;
  // FNV-1a 64 over this track's record bytes in tracks.bin, as written by
  // sim/export-fixture.mjs. A derived preset row records it as `geo=`, so a row
  // whose geometry changed can be recognised as stale instead of trusted.
  std::string digest;
};

std::vector<TrackFixture> loadFixture(const std::string& path);

// FNV-1a 64 as 16 lowercase hex digits; exposed for the self-test.
std::string digest64(const unsigned char* data, size_t n);

}  // namespace r2w
