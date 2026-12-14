# CI hardening list

One item per change. Each change gets its own commit, and CI must pass before
the next item starts.

## Done

1. `cmake-linux` job: configure, build, run `selftest` on the CMake binary
   (`3ca5d5f`).
2. Run the JSON contract and the plan-invariant sweep on the CMake binary
   (`e004a3c`).
3. Run `verify` against the JS reference laps on the CMake binary (`95a638d`).
4. Run `gate-drift.sh` on the CMake binary, so its gate is proven (`4affe55`).
5. ThreadSanitizer job: run the JSON contract and the plan-invariant sweep
   (`fd36351`). The job ran only `selftest` and `verify --jobs 8` before.
6. Sanitizers job: run `reserve-sweep.sh` and `survey --diff` (`7e7ba03`).
   Neither ran under ASan or UBSan before.
7. Sanitizers job: run `checker-drift.sh --bin build/r2w_pilot` (this
   commit). The plan checkers are proven to reject bad input in that job, and
   the sanitizer build's own plans must still pass them.

## Open, in order

1. Guard the CMake source list: add a check that fails when the file list in
   `CMakeLists.txt` differs from the list in `build.sh`, so a new source file
   cannot be built by one path and missed by the other.
2. Run `stub-smoke.sh --bin build-cmake/r2w_pilot` in the `cmake-linux` job, so
   the browser path is exercised on the CMake binary too.
