# r2w_pilot

A zero-dependency C++17 port of the `rare2win` driving tooling for
[race2win.xyz](https://race2win.xyz/): it maps a circuit, solves a racing line
and speed profile against the game's own geometry and car grip, and can drive
the plan live through Chrome DevTools. The solver runs offline from a fixture;
only the browser commands touch the game.

## Build

Linux (g++, C++17, no dependencies):

```sh
./build.sh                 # -> build/r2w_pilot
```

Windows (MSVC x64, static CRT, no runtime dependencies):

```bat
build.bat                  :: -> build\r2w_pilot.exe
```

A CMake project is also provided (`cmake -B build-cmake && cmake --build build-cmake`).
`build.bat` and the CMake MSVC path are the only supported ways to produce the
shipped Windows binary. CI builds the CMake project on both platforms and runs
`selftest` from each CMake binary, plus the JSON contract, the plan-invariant
sweep, `verify` and `gate-drift.sh` on the Linux one, so its source list, flags
and gate cannot drift from the other builds without a red run. The
`cmake-linux` job also runs `test/tools/source-list.sh`, which fails when the
`src/*.cpp` list in `CMakeLists.txt` differs from the list in `build.sh`, so one
build path cannot compile a file the other misses. `build.bat` appends `%CXXFLAGS%` to the `cl` line (CI
sets it to `/WX`), and forces `/utf-8` plus `_CRT_SECURE_NO_WARNINGS`.

## Offline checks

Self-test — parses flags, runs the solver over synthetic cases, and exercises
the preset store and its failure paths, with no fixture and no browser:

```sh
./build/r2w_pilot selftest
```

JSON contract — every offline command that accepts `--json` must exit 0,
write exactly one parseable document to stdout, and report `"ok": true`. A
command that fails, or reports a problem, fails the contract, and a command
given bad input must exit non-zero and write one document with `"ok": false`
instead of a usage dump or a crash. The `fixture`
document must also report 58 tracks and the fixture digest
`c9fd976fac883c45` from the pinned manifest. This is what CI runs:

```sh
./test/tools/json-contract.sh
```

Reserve sweep — one `drive --plan` per circuit in the fixture, asserting that a
deliberately huge `--reserve` is clamped to a feasible offset instead of
throwing or collapsing the corridor:

```sh
./test/tools/reserve-sweep.sh          # human output, exit 0 on a full pass
./test/tools/reserve-sweep.sh --json   # one JSON document on stdout
```

Plan invariants — one `drive --plan` per circuit, asserting that the solved plan
stays inside the car's own limits: no non-finite value, no node above the
utilisation that node was solved at (checked per node, so a corner outside the
flick window cannot hide behind the lap's widened cap), no node above the speed
cap (1.3x top while boosting), no segment braking harder than `brakeDecel` plus
its scrub, the line inside the corridor, boost nodes that agree with the timed
boost uses, and a reported worst node that matches the lap's utilisation
fraction:

```sh
./test/tools/plan-invariants.sh          # human output, exit 0 on a full pass
./test/tools/plan-invariants.sh --json   # one JSON document on stdout
./test/tools/plan-invariants.sh --json --jobs 8   # up to 8 circuits at a time
```

Each `--json` result row carries the audit's worst-node numbers
(`worstNode`, `worstNodeUtil`, `worstNodeCap`, `maxUtilFrac`) and the standing
lap time (`lapTime`). It also carries the solved per-node arrays under `nodes`
(`v` speed, `offset` line offset, `steer`, `throttle`) and a `digest` of the
same values rounded to 1e-6. Because the Windows job runs the same sweep against
the MSVC binary that ships, CI compares the two reports:

```sh
./test/tools/plan-parity.sh --linux <linux.json> --windows <windows.json> [--tol 1e-4] [--lap-tol 1e-3] [--node-tol 1e-5] [--summary <file.md>]
```

This fails when a circuit's worst-node utilisation, that node's cap or the lap's
utilisation fraction differs by more than `--tol` (absolute, default 1e-4), or
its standing lap time by more than `--lap-tol` seconds (default 1e-3), so a
compiler or optimiser difference that changes the solved plan is a red run rather
than an assumption. The lap time matters because the grip fractions often sit
exactly at a cap, so a slow solver difference can leave them equal and still
change the plan. Every node of the speed, line-offset, steer and throttle arrays
must also agree within `--node-tol` (absolute, default 1e-5), so a difference in
the middle of the lap cannot hide behind matching lap totals. A different
worst-node index with the same numbers is allowed and counted, since many nodes
share a cap. A plan digest that differs while every node is inside the tolerance
is a rounding tie and is reported as a note, not a failure.
`--summary <file>` appends the max-delta table for every field, the tie count
and any digest mismatch to that file as markdown; CI passes
`$GITHUB_STEP_SUMMARY`, so drift inside the tolerance is visible on the run
page without opening the log. The `--json` output also carries each circuit's
two digests under `digests`.

Gate self-check — proves the `verify` gate fails on drift instead of only
passing a matching reference. It runs `verify` against the committed reference,
which must exit 0 and print `gate: PASS`. First it hashes the committed reference, fixture and manifest and compares them
with `test/fixture/checksums.sha256`, so a regenerated or edited file fails the
script until its hash is updated on purpose. Then it runs five changed copies: one
flying lap time moved by 50 ms, which trips the 1 ms max gate; every flying
lap time moved by 0.5 ms, which trips the 0.1 ms median gate while the worst
case stays under the max gate; one circuit removed, so the reference no longer
covers the fixture; one circuit added, so the reference names a circuit the
fixture does not have; and one circuit listed twice, with the same values, so
only a duplicate check can reject it. All of them must exit 1 and print
`gate: FAIL` plus the reason line for the gate that caught them, so a crash or
a usage error cannot count as a rejection. The median run also checks its
report, and the three coverage runs must name the circuit they could not match,
so a gate that stopped rejecting drift fails the script. Two more cases change the fixture instead of
the reference: the plan solved at 1.2 of the lateral grip (`--lat-util 1.2`),
which only the flying grip check must reject, and a copy whose tracks are
narrower than twice the clearance, which only the corridor check must reject.
Both build their reference from the same run, so the lap times match exactly and
only that one check can fail. Then it runs the meta-checks on the checker: one lap moved by 0.02 ms
must still pass, the same reference at `--jobs 1` and `--jobs 8` must report
identical medians and maxima, the plan-invariants report must be byte-identical
at `--jobs 1` and `--jobs 8` and on a second run at `--jobs 8`, the verify
report must match on a second run at `--jobs 8` in every field but the elapsed
seconds, the script itself, run with a fake binary that
always exits 0 and prints `gate: PASS`, must exit non-zero, the checksum check
must fail on a changed copy of the reference and of the fixture and name that
file, and the report must state the gate limits of 0.1 ms median and 1 ms max,
so a widened gate cannot pass. That proves the gate is not too tight, does not
depend on the thread count or on earlier runs, and that these checks can fail:

```sh
./test/tools/gate-drift.sh
```

Checker self-check — proves the two plan checkers can fail, the way the gate
self-check proves `verify`. It feeds `plan-invariants.sh` a stand-in binary whose
solved plan breaks one invariant at a time: grip over the limit, a node over its
own cap, a non-finite value, a line outside the corridor, speed or braking over
the limit, a missing audit block, a node count mismatch, `ok: false`, a non-zero
exit, a non-empty stderr, a document that is not JSON, and a circuit list that
does not match the coverage count. Each case must exit non-zero and print the
reason. A plan inside every limit must still pass, so a checker that rejects
everything fails too. It then feeds `plan-parity.sh` pairs of reports that
disagree in one field: worst-node utilisation, lap time, one node value, a
missing circuit, a duplicate row, `ok: false`, a node array of the wrong length,
a failed sweep, and a report that is not JSON. Each pair must exit 1 (2 for a
setup error) and print the matching message. A digest difference with every node
inside tolerance, a different worst-node index with the same numbers, and deltas
inside the tolerances must all pass, so the parity check is not too tight. A last case proves the harness itself flags a wrong exit code:

```sh
./test/tools/checker-drift.sh
./test/tools/checker-drift.sh --bin build/r2w_pilot   # pass case on a real build
```

With `--bin`, the passing case also runs on that binary: the plan it solves for
every circuit must pass the checker, so a build whose own plan the checker
cannot accept fails here. The stand-in cases need no build.

Malformed and fuzz inputs — compiles a harness with AddressSanitizer and
UndefinedBehaviorSanitizer against `json.cpp`, `fixture.cpp`, the line and lap
solver (`line.cpp`, `lap.cpp`) and the WebSocket/CDP layer. It feeds the readers
fixed malformed inputs, deterministic random byte strings and byte-mutated valid
documents. It fuzzes the solver with empty, collinear, zero-length and
non-finite geometry and with non-finite car, surface and option values. The
WebSocket and CDP clients talk to a loopback server that sends malformed frames
and CDP payloads.
The same script drives malformed and mutated replay traces, fixture files,
fixture manifests and preset stores through the binary passed with `--bin`, so
the sanitizer build is used in CI. With `--cli-only` it skips the compiler and
the module harness and runs only those CLI cases; the Windows job uses that
mode against the shipped MSVC exe. No Chrome, game or network are needed:

```sh
./test/tools/fuzz-inputs.sh --bin build/r2w_pilot
./test/tools/fuzz-inputs.sh --bin build/r2w_pilot.exe --cli-only
```

It exits 0 when every case is handled cleanly (accepted or rejected), and
non-zero when a case crashes, leaks, triggers a sanitizer report or emits a JSON
document that disagrees with its exit code.

Stub failure paths and trace round trip — uses Chrome against `test/stub/` to
prove two more things on the sanitizer build. `map` and `drive` run against the
broken sessions in `test/stub/failures.html` (no session, incomplete geometry,
no live car, no resolved car spec) and must fail cleanly: non-zero exit, the
expected diagnostic, one `ok: false` JSON document for `drive --json`, and no
crash or sanitizer report. Then `drive --trace` records a trace on the healthy
stub session, and `replay` must accept it, see the same step count, report the
recorded flying lap within 1 ms, re-solve it deterministically and keep the car
on the asphalt:

```sh
./test/tools/stub-failures.sh --bin build/r2w_pilot
```

Coverage — builds with `--coverage`, runs the offline checks, then uses `gcov`
to report which lines of every `src/*.cpp` file those checks never executed:

```sh
CXXFLAGS="--coverage -O1 -g -Werror" ./build.sh
./build/r2w_pilot selftest
./test/tools/json-contract.sh
./build/r2w_pilot survey --fixture test/fixture/tracks.bin --out presets/presets.txt --diff
./test/tools/reserve-sweep.sh
./test/tools/plan-invariants.sh
GATE_DRIFT_NO_META=1 ./test/tools/gate-drift.sh
./test/tools/coverage.sh --bin build/r2w_pilot --out coverage \
  --summary "$GITHUB_STEP_SUMMARY"
```

It prints the totals and the ranges of lines that never ran, writes an
annotated `coverage/<name>.cpp.gcov` for each source file, and appends the
same list to the job summary. It compares each file with
`test/coverage-baseline.txt` and fails when any file executes fewer lines than
its baseline row, when it has no row, or when the number of never-run lines in
it grows above the row. The last rule rejects a new untested line, while a new
line that a check runs still passes. After an intended change, rewrite the
baseline with `./test/tools/coverage.sh --update-baseline`. The uncovered lines
already in the baseline do not fail the run: the browser commands are expected
to be uncovered by the offline checks. It fails when there is no coverage data
at all. `./test/tools/coverage-drift.sh` feeds the gate fake gcov reports to
prove it rejects a new untested line and still accepts a new covered line.

Determinism check — runs the plan-invariant sweep twice with the same settings
and compares the per-circuit plan digests and standing lap times, failing when
any circuit differs between the two runs:

```sh
./test/tools/determinism.sh [--bin build/r2w_pilot] [--jobs N]
```

CI builds with `CXXFLAGS=-Werror ./build.sh`, runs `selftest`, the JSON
contract, `survey --diff` against `presets/presets.txt` (a stale store fails the
run) and the reserve and plan-invariant sweeps. A `sanitizers` job builds the same
sources with AddressSanitizer and UndefinedBehaviorSanitizer and runs `selftest`,
`test/tools/fuzz-inputs.sh --bin build/r2w_pilot` (malformed and fuzz inputs for
the JSON, fixture, replay, manifest, preset-store, WebSocket and CDP layers), the JSON contract, the reserve sweep, `survey --diff` against
`presets/presets.txt`, `verify`, the drift cases of `gate-drift.sh`, the
checker self-checks of `checker-drift.sh` (which also run the plan-invariant
sweep), `stub-smoke.sh` and `stub-failures.sh`, so a bad read or write, a leak,
undefined behaviour or a rejection path that only shows up under the sanitizers
fails the run instead of passing silently. The two sweeps, the preset survey and
the stub smoke are the paths that touch the most memory, so they run under the
sanitizers too. A `thread-sanitizer` job
builds the same sources with ThreadSanitizer and runs `selftest`, the JSON contract, the
plan-invariant sweep and `verify --jobs 8`, so a
data race between the solver's worker threads fails the run. The first job and
the `sanitizers` job both run `test/tools/checker-drift.sh`, so a plan checker
that accepts bad input fails the run in both places. The `sanitizers` job passes
`--bin build/r2w_pilot`, so the sanitizer build's own plans must pass the
checker too. The `reference-verify` job runs
`verify` against the committed `test/fixture/perfect-laps.json`, so the C++ port
is checked against the JS reference and not only g++ against MSVC; its
`--summary` max-delta table lands on the run page. The fixture carries a
provenance block with the JS commit, the source file hash and the branch, so a
regenerated copy can be traced. `verify` also fails when every flying, standing
and centre delta is exactly zero: the JS tool never agrees to the last bit, so a
perfect match means the reference came from the port, not from the JS one. The same job then runs
`test/tools/gate-drift.sh`, which builds a reference from the port's own solve
(every delta exactly zero), moves one reference lap time by 50 ms, moves every
reference lap time by 0.5 ms, removes one circuit, adds one circuit the fixture
does not have, and lists one circuit twice. It requires `verify` to exit 1 with
`gate: FAIL` and the reason line for each, so a crash cannot pass as a
rejection and the regenerated-reference check, the max gate, the median gate
and all three coverage checks are proven to catch drift. It then proves the
check itself: a 0.02 ms
change must still pass, `--jobs 1` and `--jobs 8` must give the same medians
and maxima, and a fake binary that always passes must make the script fail. The Windows job runs the same check against
`build\r2w_pilot.exe`, so the gate on the shipped binary is proven too. A
second `windows-latest` job
builds the shipped binary with `CXXFLAGS=/WX build.bat`, runs `selftest`, the
JSON contract, the malformed and fuzz CLI cases through
`test/tools/fuzz-inputs.sh --cli-only`, `survey --diff`, `verify` against the
same perfect laps with the same gate and job summary, `checker-drift.sh
--bin build\r2w_pilot.exe` and `determinism.sh --bin build\r2w_pilot.exe`, and
both sweeps against `build\r2w_pilot.exe`,
configures and builds the CMake project too so its MSVC flags are compiled
rather than only reviewed and runs `selftest` from that build, and uploads the exe as the `r2w-pilot-windows-x64`
artifact plus its invariant report as `plan-invariants-windows`. A third job,
`plan-parity`, fetches the Linux and Windows invariant reports and fails when
their worst-node numbers differ by more than 1e-4, their lap times by more than
1e-3 s or any plan node by more than 1e-5, so the shipped binary is audited and
compiler drift cannot hide. A fourth `ubuntu-latest` job runs
`test/tools/stub-smoke.sh`: `cdp-selftest`, `map` and a short `drive` against
`test/stub/index.html` on the runner's own Chrome, so the live layer is
compiled and exercised. A `cmake-linux` job configures the same CMake project with g++ and
`-Werror`, builds it and runs `selftest`, the JSON contract, the plan-invariant
sweep and `verify` from the CMake binary, then `gate-drift.sh --bin` on it, and
finally `stub-smoke.sh --bin` on it, so the Linux CMake branch is compiled,
tested, its gate proven and its browser path exercised too. A `coverage` job
builds with `--coverage`, runs those offline checks and runs
`test/tools/coverage.sh`, which reports the `src/*.cpp` lines those checks
never executed on the job summary, fails when coverage drops below
`test/coverage-baseline.txt` or a new untested line lands, runs
`test/tools/coverage-drift.sh` so the gate is proven to reject a new untested
line, and uploads the annotated `.gcov` files as the `coverage-report`
artifact. A `path-guard` job runs
`test/tools/tracked-paths.sh`,
which fails when `.browsers/` (the ~400 MB Chrome download) or `rare2win/` (the
untracked JS reference) is tracked anywhere in the tree, so those files cannot
land in a commit. That script first proves it can fail: it commits each
forbidden path in a throwaway repo and requires the check to reject it, and a
clean throwaway repo must still pass. These need
`build/r2w_pilot` and `test/fixture/tracks.bin` (both built or committed here);
they need no Chrome and no game session. Expect roughly 58 circuits at about a
second each for each sweep.

## Commands

Everything below runs offline and needs no game session. All of them accept
`--json`, which writes exactly one machine-readable document to stdout and
sends diagnostics to stderr.

| Command | What it does |
| --- | --- |
| `selftest` | Solver and preset-store self-test. |
| `fixture [--fixture <tracks.bin>] [--manifest <manifest.json>]` | Validate the offline fixture against its manifest. |
| `verify --fixture <tracks.bin> --laps <perfect-laps.json>` | Re-solve every circuit and compare lap times against the JS reference's perfect laps. Use the committed `test/fixture/perfect-laps.json` (a reduced copy: the per-track `centreTime`, `time` and `standing` that `verify` reads) or point `--laps` at `../rare2win/sim/perfect-laps.json` when the untracked JS reference is present. `--summary <file>` appends a markdown max-delta table (flying, standing and centre laps, plus the five worst flying circuits) and the gate to that file; CI passes `$GITHUB_STEP_SUMMARY`. The flying lap must match the reference within 0.1 ms median and 1 ms worst case; the port currently matches to floating-point rounding. |
| `survey --fixture <tracks.bin> --out <presets.txt>` | Derive one track preset row per circuit from fixture geometry; `--diff` reports what a write would change and writes nothing. |
| `presets [--presets <file>] [--fixture <tracks.bin>]` | Show the (track, weather, tyre) preset store and its coverage. |
| `drive --plan --track <id> [--reserve m] [--presets <file>]` | Resolve the preset and solve the line and speed profile without launching a browser. |
| `replay --trace <recording.json>` | Re-solve and check a previously recorded drive offline. |

These launch Chrome and talk to the game in a browser. The default URL is
`https://race2win.xyz/` and the default first click is `PRACTICE`, so each one
needs a reachable game session (a real one, or a local page that exposes the
game's session object):

| Command | What it does |
| --- | --- |
| `cdp-selftest` | Check that Chrome starts and the DevTools connection works. |
| `probe --url <url>` | Evaluate expressions in a loaded page and dump what it finds. |
| `map [--url <url>]` | Map the current practice circuit and export the fixture geometry. |
| `drive [--url <url>] [--track <id>] [--laps N] [--weather band] [--tyre compound]` | Solve and drive the plan live; prints lap times, edge/closest/pinch margins, and a measured `triple` row to paste into the preset store. `--save-triple` writes that row itself. |

`drive` without `--plan` uses Chrome and needs the game; `drive --plan` is the
same solve with no browser at all.

On a cloud VM with no root, `test/tools/chrome-env.sh` fetches Chrome's shared
libraries into a private prefix and exports `R2W_CHROME`, `LD_LIBRARY_PATH` and
`FONTCONFIG_FILE` for the browser commands:

```sh
source test/tools/chrome-env.sh
```

`test/tools/stub-smoke.sh` exercises the whole live path against
`test/stub/index.html` -- Chrome launch, CDP attach, `map`, then a 3 s `drive`
whose controller must take steps -- and is what CI runs. It needs Chrome but no
game and no network.

## Layout

- `src/` — solver (`line.cpp`, `lap.cpp`), fixture reader, JSON, the preset
  store (`presets.h`, `presets.cpp`), and the Chrome/CDP/agent plumbing.
- `test/fixture/` — committed `tracks.bin` plus its `manifest.json`.
- `test/tools/` — the contract and sweep scripts (including `plan-parity.sh`)
  and the Chrome environment setup.
- `test/stub/` — a synthetic practice session for exercising the browser path
  without the real game.
- `presets/` — the shipped preset store (`presets.txt`).
- `sim/export-fixture.mjs` — the JS side that exports `tracks.bin` and the
  perfect-lap reference from the game.
