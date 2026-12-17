// The in-page driver: a 60 Hz controller that follows a solved profile by
// feeding the game's own per-step driver callback.
//
// RaceSession.step() reads player control from `this.driver(control, session)`
// when a driver is installed, else from the keyboard input. That callback is
// part of the game's own model (the practice/replay path supplies one), so the
// controller needs no key synthesis, no requestAnimationFrame patch and no
// minified names: it attaches one function to the live session object.
//
// The plan arrives as node arrays sampled on the live geometry (ds ~ 0.5 m):
// the racing line and its curvature, the corridor limit, and the solved speed
// profile. Steering is the solved line's curvature fed forward as a yaw-rate
// command (with a short preview to cover the 0.08 s actuator lag), corrected by
// two measured errors: cross-track distance and heading relative to the line.
// The pedals follow the solved speed target, and the profile itself is solved at
// the same fraction of lateral grip the follower caps at, so the plan's brake
// pass prepares every corner (see plan.util and the per-node plan.utilAt that
// lifts the cap over the track's flick window). Grip is re-read from the live car
// every 30 steps (0.5 s), not once at dump time; the exe can push a re-solved
// profile when it drifts.
#pragma once

namespace r2w {

inline constexpr const char* kDriveJs = R"R2WJS(
(() => {
  if (window.__r2wDrive && window.__r2wDrive.version >= 15) return;

  // Surface table from the client bundle (uU): grip and wet loss per surface.
  const SURF = {
    asphalt: { grip: 1.00, wetLoss: 0.10 },
    pit: { grip: 1.00, wetLoss: 0.10 },
    kerb: { grip: 1.00, wetLoss: 0.10 },
    grass: { grip: 0.55, wetLoss: 0.30 },
    sand: { grip: 0.45, wetLoss: 0.10 },
    gravel: { grip: 0.40, wetLoss: 0.10 },
    dirt: { grip: 1.00, wetLoss: 0.35 },
    ice: { grip: 0.35, wetLoss: 0.00 },
  };
  const clamp = (x, a, b) => (x < a ? a : x > b ? b : x);
  const wrap = (a) => Math.atan2(Math.sin(a), Math.cos(a));
  const kFrameMs = 16.7; // one 60 Hz frame: the per-step budget the report uses

  let session = null, prevDriver, driveFn = null, plan = null;
  let prevIdx = -1, lapNo = 0, lapSeen = 0, stats = {};
  // The car positions the follower actually drove, one entry per game step.
  // `drive --trace` writes them out; `replay` projects the same path onto a
  // re-solved line, so a preset change can be checked without a browser.
  let trace = { x: [], y: [], v: [], steer: [], on: [] };
  // Per-step cost of this controller, measured around drive() only: the game's
  // physics step is not in the number, so a slow page (long tasks, GC) and a
  // slow plan are told apart. `drive` reports the percentiles.
  let timing = [];


  function reset() {
    trace = { x: [], y: [], v: [], steer: [], on: [] };
    timing = [];
    stats = {
      installed: false, alive: false, error: '', steps: 0, lap: 0, s: 0, idx: 0,
      speed: 0, steer: 0, cmdSteer: 0, throttle: 0, brake: 0, vTarget: 0, hit: 0,
      kappa: 0, psi: 0, yawCmd: 0, trim: 0, offset: 0,
      gripLive: 0, gripPlan: 0, scale: 1, wetness: 0, surface: '', offTrack: false, slowSteps: 0,
      gripSurface: '',
      edge: 0, edgeMin: 1e9, edgeS: 0, edgeIdx: -1, edgeWidth: 0,
      edgeLoff: 0, edgeOff: 0, edgeK: 0, edgeSteps: 0, edgeSurface: '', kerbSteps: 0,
      pinchMin: 1e9, pinchS: 0, pinchOff: 0, pinchLoff: 0, pinchSurface: '', pinchSteps: 0,
      nodeMin: [],
      offTrackSteps: 0, lapOffTrackSteps: 0, lastLapOffTrackSteps: 0, maxOffset: 0,
      lapsDone: 0, lapTime: 0,
      lastLap: 0, finished: false,
    };
  }

  function sessionOf(root) {
    return (root && root.practice && root.practice.session) || (root && root.session) || null;
  }

  function physOf(s) {
    const p = s && s.physics;
    if (!p) return null;
    return { cars: p.cars, inner: p.inner || p };
  }

  function playerIndex(s) {
    const i = s && s.setup && s.setup.playerIndex;
    return typeof i === 'number' && i >= 0 ? i : 0;
  }

  // a_lat_grip = latGrip * surface * (1 - wetLoss*wetness) * tyre.grip * dirt
  function gripOf(s, car, inner) {
    const it = inner && inner.internal && inner.internal[0];
    const spec = it && it.spec;
    if (!spec || !car) return 0;
    const h = SURF[car.surface] || SURF.asphalt;
    const wet = (s.conditions && s.conditions.wetness) || 0;
    let g = spec.latGrip * h.grip * (1 - h.wetLoss * wet) * (car.tyre ? car.tyre.grip : 1);
    if (car.surface === 'dirt') g *= (it.dirtGrip != null ? it.dirtGrip : 1);
    return g;
  }

  // Nearest point on the racing line, searched locally from the last fix so a
  // 700+ node loop costs nothing per step; a global scan recovers from a large
  // excursion (off-track, reset, replay).
  function project(car) {
    const n = plan.n, px = plan.x, py = plan.y;
    let best = 1e9, bi = prevIdx < 0 ? 0 : prevIdx, bt = 0;
    const scan = (a, b) => {
      for (let k = a; k < b; k++) {
        const i = ((k % n) + n) % n, j = (i + 1) % n;
        const ax = px[i], ay = py[i], dx = px[j] - ax, dy = py[j] - ay;
        const L2 = dx * dx + dy * dy || 1;
        let t = ((car.x - ax) * dx + (car.y - ay) * dy) / L2;
        t = t < 0 ? 0 : t > 1 ? 1 : t;
        const ex = ax + dx * t - car.x, ey = ay + dy * t - car.y, d = ex * ex + ey * ey;
        if (d < best) { best = d; bi = i; bt = t; }
      }
    };
    scan(bi - 40, bi + 41);
    if (best > 25) { best = 1e9; scan(0, n); }
    const j = (bi + 1) % n;
    const dx = px[j] - px[bi], dy = py[j] - py[bi];
    const L = Math.hypot(dx, dy) || 1;
    // Signed distance along the left normal (-dy, dx): positive = left of line.
    const off = (-dy * (car.x - px[bi]) + dx * (car.y - py[bi])) / L;
    return { idx: bi, offset: off, heading: Math.atan2(dy, dx) };
  }

  function drive(ctrl, s) {
    if (!plan) return;
    // The clock covers the whole control computation below. A step that never
    // reaches the car (no session, no physics) is not a control step and is
    // not sampled, so one sample exists per `stats.steps` increment.
    const t0 = performance.now();
    let counted = false;
    try {
      const phys = physOf(s);
      if (!phys || !phys.cars || !phys.cars.length) return;
      const pi = Math.min(playerIndex(s), phys.cars.length - 1);
      const car = phys.cars[pi];
      if (!car) return;
      counted = true;
      const p = project(car);
      const n = plan.n;

      // One lap = crossing the line backwards through the index space.
      if (prevIdx >= 0) {
        if (p.idx < n * 0.2 && prevIdx > n * 0.8) lapNo++;
        else if (p.idx > n * 0.8 && prevIdx < n * 0.2 && lapNo > 0) lapNo--;
      }
      prevIdx = p.idx;
      stats.lap = lapNo;
      // One profile drives both starts. The standing profile is parameterised
      // from the line rather than from the grid, so in index space it would
      // slow the car to its launch speed just after the grid has crossed the
      // line; and from rest the pedal law already holds full throttle, which is
      // all this launch model rewards.
      const set = plan.sets.fly;

      // Live grip, every 30 steps (0.5 s of game time) rather than at dump time.
      if ((stats.steps % 30) === 0) {
        const g = gripOf(s, car, phys.inner);
        if (g > 0) {
          stats.gripLive = g;
          stats.gripSurface = car.surface;
          stats.gripPlan = set.grip;
          // Only slow down against a degraded track; a grippier one keeps the plan.
          stats.scale = set.grip > 0 ? Math.min(1, Math.sqrt(g / set.grip)) : 1;
        }
        stats.wetness = (s.conditions && s.conditions.wetness) || 0;
      }

      const v = car.speed || 0;
      const av = Math.abs(v);
      const ds = plan.ds;
      const i = p.idx;

      // ---- live margin to the asphalt edge ---------------------------------
      // loff is the racing line's own offset from the centreline (left positive,
      // exact: buildLine places the node there) and offset is the car's measured
      // drift from the line, so u = loff+offset is where the car sits on the
      // track's normal. The game bounds lateral by a different half-width per
      // side (positive lateral by halfR, negative by halfL: the same rule its
      // onRoad uses), so the margin is that side's half minus |u|. Negative means
      // the car's centre is past the asphalt, i.e. on the inside kerb. The line
      // offset, drift, curvature and surface are kept with the minimum so the
      // number can be checked.
      const hl = plan.hl && plan.hl[i] != null ? plan.hl[i] : 0;
      const hr = plan.hr && plan.hr[i] != null ? plan.hr[i] : hl;
      if (hl > 0 && plan.loff && plan.loff[i] != null) {
        const u = plan.loff[i] + p.offset;
        const edge = (u < 0 ? hl : hr) - Math.abs(u);
        // Per-node minimum: the margin at every corner of the lap, so a run can
        // be compared corner by corner instead of by one global minimum.
        const prev = stats.nodeMin[i];
        if (prev === undefined || edge < prev) stats.nodeMin[i] = Math.round(edge * 100) / 100;
        if (car.surface === 'kerb') stats.kerbSteps++;
        stats.edge = edge;
        if (edge < stats.edgeMin) {
          stats.edgeMin = edge;
          stats.edgeS = i * ds;
          stats.edgeIdx = i;
          stats.edgeWidth = hl + hr;
          stats.edgeLoff = plan.loff[i];
          stats.edgeOff = p.offset;
          stats.edgeK = plan.kappa ? plan.kappa[i] : 0;
          stats.edgeSteps = stats.steps;
          stats.edgeSurface = car.surface;
        }
        // The plan's tightest corner (its maximum-curvature node): a fixed node,
        // so its margin is the number to compare across reserve settings. +-6
        // nodes is +-3 m of the apex.
        if (plan.pinch >= 0) {
          let di = i - plan.pinch;
          if (di > n / 2) di -= n;
          else if (di < -n / 2) di += n;
          if (Math.abs(di) <= 6 && edge < stats.pinchMin) {
            stats.pinchMin = edge;
            stats.pinchS = i * ds;
            stats.pinchOff = p.offset;
            stats.pinchLoff = plan.loff[i];
            stats.pinchSurface = car.surface;
            stats.pinchSteps = stats.steps;
          }
        }
      }

      // ---- steering: curvature feedforward + error feedback -------------
      // The yaw rate the physics can actually deliver at this speed and grip
      // (same expression as the solver's yaw_max); steering is the ratio of a
      // demanded yaw rate to it.
      const gripNow = stats.gripLive > 0 ? stats.gripLive : set.grip;
      const yawMax = Math.min(plan.maxRate, gripNow / Math.max(1e-3, av)) * Math.min(1, av / 1.5);

      // Feedforward: the line's own curvature asks for yaw rate v*kappa. The
      // sample is taken a preview ahead so the corner is already being turned
      // when it arrives, instead of being chased by feedback afterwards. The
      // preview has to cover the whole response chain, not just the steering:
      // steer response 0.08 s + yaw lag 0.045 s + slip-angle lag ~0.11 s, i.e.
      // about 0.24 s, and the slip lag is why a short preview alone leaves the
      // car a metre wide in the tight corners and then oscillating back.
      const kp = plan.kappa;
      const preview = Math.max(1, Math.round((0.05 + 0.26 * av) / ds));
      const kff = kp && kp[(i + preview) % n] ? kp[(i + preview) % n] : 0;

      // Cross-track: ask for the course that walks the lateral offset e back
      // to the line in 1/kE seconds (a lateral velocity target of -kE*e),
      // which at speed v is a course of atan(-kE*e/v). Course: ask for the
      // yaw rate that turns the car onto that course in 1/kPSI seconds. Both
      // errors are measured every step, so this closes out actuator lag and
      // grip changes without any gain tuning against lap outcomes.
      //
      // The error must be taken on the direction of travel, not the body:
      // the physics lets the heading get ahead of the velocity course by a
      // slip angle of about slipTau (~0.11 s) of yaw rate, so a car whose nose
      // is exactly on the line still runs wide by v*sin(yawRate*slipTau). At
      // the hairpin that is a metre. Steering the course instead makes the car
      // crab slightly through the corner while its path stays on the line.
      const kE = 0.9, kPSI = 2.5;
      const psiTarget = clamp((v < 0 ? -1 : 1) * Math.atan2(-kE * p.offset, Math.max(av, 2.0)),
                              -0.55, 0.55);
      const slipNow = typeof car.slip === 'number' ? car.slip : 0;
      const course = typeof car.vx === 'number' && typeof car.vy === 'number' && av > 0.5
        ? Math.atan2(car.vy, car.vx)
        : car.heading - slipNow;
      const psi = wrap(course - p.heading);
      const yawCmd = av * kff + kPSI * (psiTarget - psi);
      const steer = yawMax > 1e-3 ? clamp(yawCmd / yawMax, -1, 1) : 0;
      const cur = typeof car.steer === 'number' ? car.steer : 0;
      const saturated = Math.abs(steer) >= 0.999;

      // ---- pedals: speed target from the solved profile, with authority --
      // Two things the plan alone does not say. First, braking distance: the
      // target is not the plan's speed at one lookahead point but the lowest
      // speed the profile allows anywhere within the distance the car needs to
      // slow down, or the entry of a corner arrives far too fast. Second,
      // steering authority: the solved profile rides the grip limit, where the
      // wheel is already at full lock and no correction is possible; the
      // target is capped at UTIL of the lateral grip (live grip, so tyre wear
      // tightens it) to keep the wheel some headroom. 0.90 was tried against
      // the live lap and gave nothing (27.418/27.410 s vs 27.421/27.388 s at
      // 0.85) with a wider excursion (|offset| 1.05/1.13 vs 1.03 m), so 0.85
      // keeps the headroom.
      //
      // The value comes from the exe (LATERAL_UTIL), which solves the profile at
      // the same fraction, so a corner the plan enters is one the follower is
      // allowed to enter at that speed and needs no pedal inside the corner.
      const UTIL = plan.util > 0 ? plan.util : 0.85;
      // Per-node utilisation: plan.utilAt is the preset's cap on every node
      // except the track's flick window, where it is the full-grip figure the
      // plan is solved at there (see the preset table in presets.h). Capping at
      // the global UTIL would put the mid-corner dip straight back.
      const utilAt = (k) => (plan.utilAt && plan.utilAt[k] != null ? plan.utilAt[k] : UTIL);
      const brakeA = plan.brakeDecel > 0 ? plan.brakeDecel : 6;
      const horizon = Math.min(50, (av * av) / (2 * brakeA) + 8);
      const lim = plan.lim && plan.lim[i] != null ? plan.lim[i] : 2;
      const off = Math.abs(p.offset);
      const speedAt = (k) => (set.v[k] || 0) * stats.scale;
      const capAt = (k) => {
        const kk = plan.kappa ? Math.abs(plan.kappa[k]) : 0;
        return kk > 1e-4 ? Math.sqrt((utilAt(k) * gripNow) / kk) : 1e9;
      };
      let vTarget = Math.min(speedAt(i), capAt(i));
      for (let d = ds, k = (i + 1) % n; d <= horizon; d += ds, k = (k + 1) % n) {
        // Both the profile speed and the steering cap are limits *at* that
        // node, so each is relaxed by what the brakes can take off over d.
        const vk = Math.min(speedAt(k), capAt(k));
        const allow = Math.sqrt(vk * vk + 2 * brakeA * d);
        if (allow < vTarget) vTarget = allow;
      }

      // A wheel held at full lock is a car that cannot be turned any tighter:
      // the only authority left is speed, so lift while the demand stays
      // saturated (bounded, and given back as soon as the wheel frees up).
      stats.trim = saturated ? Math.min(stats.trim + 0.004, 0.15) : Math.max(stats.trim - 0.002, 0);
      let vScale = 1 - stats.trim;
      // Running wide of the corridor trims the speed target before the car
      // leaves the asphalt.
      if (off > Math.max(0.6, lim * 0.85)) vScale *= 0.85;
      vTarget *= vScale;

      // ---- pedals: proportional on the speed error --------------------------
      // A distance-sized pedal was tried here (the decel that puts the car
      // exactly on the binding node's limit when its node arrives) and it did
      // reach the target: the s 143 flick arrived on its 12.1 m/s cap instead of
      // 1 m/s over it. It measured worse. Reaching the cap there cost 0.2 m of
      // edge margin at that flick (0.33/0.37 m against 0.51-0.53 m) and turned
      // 0-9 kerb steps into 24/25, at the same lap time, because the game cuts
      // yaw while the pedal is down (yaw *= 1 - 0.2*cut, cut ~ brake) and the
      // flick needs that rotation for the line's 1.07 m offset sweep. So the
      // pedal stays reactive; the entry speed is the plan's job -- the profile
      // is solved at the same UTIL this loop caps at, so its backward brake
      // pass already brings each corner down to the cap. Braking into a corner
      // is how the car ends up wider, not how it ends up on line.
      const dv = v - vTarget;
      let throttle = 0, brake = 0;
      if (v > vTarget + 0.05) {
        brake = clamp(dv * 0.30, 0, 0.9);
      } else {
        throttle = clamp(0.55 + (vTarget - v) * 1.5, 0, 1);
      }
      // Off the track: roll gently back toward the line rather than parking in
      // the grass. A car that has been pinned for over a second backs away.
      const recovering = !car.onTrack || off > lim + 0.25;
      if (recovering) {
        throttle = av < 3 ? 0.45 : Math.min(throttle, 0.25);
        brake = av > 6 ? Math.max(brake, 0.3) : 0;
      }
      if (av < 0.3) stats.slowSteps++;
      else stats.slowSteps = 0;
      if (recovering && stats.slowSteps > 90) {
        throttle = 0;
        brake = 0.9;  // brake with no throttle reverses the car off the wall
      }

      ctrl.steer = steer;
      ctrl.throttle = clamp(throttle, 0, 1);
      ctrl.brake = clamp(brake, 0, 1);
      ctrl.boost = !!(set.boost[i] && car.onTrack && s.conditions && s.conditions.boostEnabled);
      ctrl.limiter = false;

      stats.steps++;
      stats.idx = i; stats.s = i * ds; stats.speed = v; stats.offset = p.offset;
      stats.steer = cur; stats.cmdSteer = steer;
      stats.throttle = ctrl.throttle; stats.brake = ctrl.brake;
      stats.vTarget = vTarget; stats.kappa = kff; stats.psi = psi; stats.yawCmd = yawCmd;
      stats.hit = typeof car.hit === 'number' ? car.hit : 0;
      stats.surface = car.surface; stats.offTrack = !car.onTrack;
      trace.x.push(Math.round(car.x * 1000) / 1000);
      trace.y.push(Math.round(car.y * 1000) / 1000);
      trace.v.push(Math.round(v * 1000) / 1000);
      trace.steer.push(Math.round(cur * 1000) / 1000);
      trace.on.push(car.onTrack ? 1 : 0);
      if (!car.onTrack) stats.offTrackSteps++;
      if (Math.abs(p.offset) > stats.maxOffset) stats.maxOffset = Math.abs(p.offset);
      const dir = s.director && s.director.state;
      if (dir && dir.cars && dir.cars[pi]) {
        stats.lapsDone = dir.cars[pi].lapsDone || 0;
        stats.lapTime = dir.cars[pi].lapTime || 0;
        const laps = dir.cars[pi].laps;
        if (laps && laps.length) stats.lastLap = laps[laps.length - 1].time || 0;
      }
      // The clean-lap evidence belongs to the lap that set the time: count
      // off-track steps per lap and, when the director's lap count moves, keep
      // the count the finished lap ended with before restarting. Clearing it
      // without the snapshot would leave the exe reading the *next* lap -- 0 as
      // soon as the line is crossed -- so a dirty flying lap would look clean.
      if (stats.lapsDone !== lapSeen) {
        stats.lastLapOffTrackSteps = stats.lapOffTrackSteps;
        lapSeen = stats.lapsDone;
        stats.lapOffTrackSteps = 0;
      }
      if (!car.onTrack) stats.lapOffTrackSteps++;
      stats.finished = !!(s.finished || (dir && dir.phase === 'finished'));
      stats.alive = s.driver === driveFn;
    } catch (e) {
      stats.error = String((e && e.message) || e).slice(0, 200);
    } finally {
      // A step that threw still spent the time, so it is sampled too: the
      // error is reported separately, and loopSteps can then exceed steps by
      // the failed step, which the report calls out.
      if (counted) timing.push(performance.now() - t0);
    }
  }

  function status() {
    const o = {};
    for (const k in stats) o[k] = stats[k];
    // Not sampled: report 0 (pinchIdx stays -1) rather than the sentinel.
    if (o.edgeMin > 1e8) o.edgeMin = 0;
    if (o.pinchMin > 1e8) { o.pinchMin = 0; o.pinchS = 0; }
    o.pinchNodeS = plan && plan.pinch != null && plan.pinch >= 0 ? plan.pinch * plan.ds : 0;
    o.pinchClear = plan && plan.pinchClear != null ? plan.pinchClear : 0;
    // Controller cost: every step's duration, exact percentiles. loopSteps
    // should equal steps; the exe checks that and says when it does not.
    const nd = timing.length;
    if (nd) {
      const srt = timing.slice().sort((a, b) => a - b);
      const r3 = (x) => Math.round(x * 1000) / 1000;
      let sum = 0, over = 0;
      for (const ms of timing) {
        sum += ms;
        if (ms > kFrameMs) over++;
      }
      o.loopSteps = nd;
      o.loopMsMean = r3(sum / nd);
      o.loopMsP50 = r3(srt[Math.floor((nd - 1) * 0.5)]);
      o.loopMsP95 = r3(srt[Math.floor((nd - 1) * 0.95)]);
      o.loopMsMax = r3(srt[nd - 1]);
      o.loopOver = over;
    } else {
      o.loopSteps = 0; o.loopMsMean = 0; o.loopMsP50 = 0; o.loopMsP95 = 0; o.loopMsMax = 0; o.loopOver = 0;
    }
    o.loopBudget = kFrameMs;
    o.version = 15;

    o.n = plan && plan.n;
    o.length = plan && plan.length;
    return o;
  }

  function install(s, p) {
    if (session && driveFn && session.driver === driveFn) session.driver = prevDriver;
    session = null; driveFn = null; plan = null;
    reset();
    if (!p || !p.n || !p.sets || !p.sets.fly || !p.x || !p.y) {
      stats.error = 'no plan';
      return status();
    }
    if (!s) {
      stats.error = 'no live session';
      return status();
    }
    plan = p;
    session = s;
    prevIdx = -1; lapNo = 0; lapSeen = 0;
    prevDriver = s.driver;
    driveFn = drive;
    s.driver = driveFn;
    stats.installed = true;
    stats.alive = s.driver === driveFn;
    stats.gripPlan = p.sets.fly.grip;
    return status();
  }

  // Practice is a React page whose session the fiber walk already finds. Race
  // Mode is a Phaser scene, handed in by the native side.
  function installFromPage(p) {
    const sys = window.__r2w && window.__r2w.findSystem ? window.__r2w.findSystem() : null;
    return install(sessionOf(sys), p);
  }
  function installScene(scene, p) { return install(sessionOf(scene), p); }

  function updatePlan(p) {
    if (!plan) { stats.error = 'updatePlan without an install'; return status(); }
    if (!p || !p.n || !p.sets || !p.sets.fly || p.n !== plan.n) {
      stats.error = 'updatePlan rejected: shape mismatch';
      return status();
    }
    plan = p;
    stats.gripPlan = p.sets.fly.grip;
    return status();
  }

  function stop() {
    if (session && driveFn && session.driver === driveFn) session.driver = prevDriver;
    driveFn = null;
    stats.installed = false;
    stats.alive = false;
    return status();
  }

  function traceOut() { return JSON.stringify(trace); }

  window.__r2wDrive = {
    version: 15, install, installFromPage, installScene, updatePlan, stop, status, trace: traceOut,
  };
})();
)R2WJS";

}  // namespace r2w
