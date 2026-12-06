// Minimal JSON reader: enough to load sim/perfect-laps.json without pulling in
// a dependency (the shipped binary must stay self-contained under /MT).
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace r2w {

struct Json {
  enum Type { NUL, BOOL, NUM, STR, ARR, OBJ } type = NUL;
  bool boolean = false;
  double number = 0;
  std::string string;
  std::vector<Json> array;
  std::vector<std::pair<std::string, Json>> object;

  const Json* get(const std::string& key) const;
  bool isNum() const { return type == NUM; }
  double numOr(double fallback) const { return type == NUM ? number : fallback; }
};

Json parseJson(const std::string& text);

}  // namespace r2w
