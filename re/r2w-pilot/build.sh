#!/usr/bin/env bash
# Local Linux build for validating the solver port. The shipped Windows binary
# is built with build.bat (MSVC x64, /MT, static CRT).
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p build
# CI passes CXXFLAGS=-Werror to turn any warning into a build failure, and
# CXX=clang++ to build with a second compiler.
cxx=${CXX:-g++}
"$cxx" -std=c++17 -O2 -pthread -Wall -Wextra ${CXXFLAGS:-} -o build/r2w_pilot \
  src/main.cpp src/presets.cpp src/line.cpp src/lap.cpp src/json.cpp src/fixture.cpp \
  src/net.cpp src/ws.cpp src/cdp.cpp src/chrome.cpp
echo "built build/r2w_pilot"
