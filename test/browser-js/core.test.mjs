import test from 'node:test';
import assert from 'node:assert/strict';
import {
  CAR_SPECS,
  SURFACES,
  CarPhysics
} from '../../js/physics.js';
import {
  RADIUS_PRESETS,
  TRACK_DEFINITIONS,
  buildTrack,
  parseCorner,
  parseCustomTrack
} from '../../js/tracks.js';
import { optimizeRacingLine } from '../../js/racing_line.js';
import { AutopilotController } from '../../js/autopilot.js';
import { USERSCRIPT_CODE, generateBookmarklet } from '../../js/userscript.js';

test('track parser reads corner strings and falls back on bad input', () => {
  assert.deepEqual(parseCorner('R74x2:7.5'), { dir: 'R', deg: 74, r: 7.5, apexes: 2 });
  assert.deepEqual(parseCorner('L147:4.5~3'), { dir: 'L', deg: 147, r: 4.5, apexes: 1 });
  assert.deepEqual(parseCorner('R90:hairpin'), {
    dir: 'R', deg: 90, r: RADIUS_PRESETS.hairpin, apexes: 1
  });
  assert.deepEqual(parseCorner('not a corner'), { dir: 'R', deg: 90, r: 8.6, apexes: 1 });
});

test('every published track builds a finite, closed circuit', () => {
  for (const [id, def] of Object.entries(TRACK_DEFINITIONS)) {
    const track = buildTrack(def);
    assert.ok(track.points.length > 100, `${id}: too few points`);
    assert.ok(Number.isFinite(track.length) && track.length > 0, `${id}: bad length`);
    assert.ok(Number.isFinite(track.bounds.width) && track.bounds.width > 0, `${id}: bad width`);
    assert.ok(Number.isFinite(track.bounds.height) && track.bounds.height > 0, `${id}: bad height`);

    for (const p of track.points) {
      for (const key of ['x', 'y', 'nx', 'ny', 'leftX', 'leftY', 'rightX', 'rightY', 'heading', 'curvature']) {
        assert.ok(Number.isFinite(p[key]), `${id}: non-finite ${key}`);
      }
      assert.ok(Math.abs(p.nx * p.nx + p.ny * p.ny - 1) < 1e-6, `${id}: normal is not unit length`);
    }

    const first = track.points[0];
    const last = track.points[track.points.length - 1];
    assert.ok(Math.hypot(first.x - last.x, first.y - last.y) < 2, `${id}: loop is not closed`);

    assert.equal(track.sectors.length, 3);
    assert.equal(track.sectors[0].startIndex, 0);
    assert.equal(track.sectors[2].endIndex, track.points.length - 1);
    assert.ok(track.sectors[0].endIndex < track.sectors[1].endIndex);
    assert.ok(track.sectors[1].endIndex < track.sectors[2].endIndex);
  }
});

test('custom tracks parse JSON, quoted arrays and comma-separated input', () => {
  const json = parseCustomTrack('{"name":"Test","width":4,"items":[10,"R90:8",10]}');
  assert.equal(json.id, 'custom-circuit');
  assert.equal(json.name, 'Test');
  assert.equal(json.width, 4);
  assert.deepEqual(json.items, [10, 'R90:8', 10]);

  const list = parseCustomTrack('[10, "R90:8", 10]', 'Imported');
  assert.equal(list.name, 'Imported');
  assert.deepEqual(list.items, [10, 'R90:8', 10]);

  const csv = parseCustomTrack("10, 'R90:8', 10");
  assert.deepEqual(csv.items, [10, 'R90:8', 10]);

  assert.throws(() => parseCustomTrack('10, 20'), /at least 3 segments/);
});

test('car physics accelerates, brakes and classifies surfaces', () => {
  const track = buildTrack(TRACK_DEFINITIONS['solana-circuit']);
  const start = track.points[0];
  const car = new CarPhysics('formula-a');
  car.reset(start.x, start.y, start.heading);

  const x0 = car.x;
  const first = car.step({ throttle: 1 }, 1 / 60, track);
  assert.ok(car.speed > 0, 'throttle must add speed');
  assert.ok(car.x > x0, 'car must move forward');
  assert.equal(first.onTrack, true);
  assert.equal(first.surface, 'asphalt');
  assert.equal(SURFACES.asphalt.onTrack, true);

  for (let i = 0; i < 30; i++) car.step({ throttle: 1 }, 1 / 60, track);
  const beforeBrake = car.speed;
  car.step({ brake: 1 }, 1 / 60, track);
  assert.ok(car.speed < beforeBrake, 'brake must reduce speed');

  const onAsphalt = car.getTrackSurface(start.x + start.nx * (track.width / 2 - 0.01),
    start.y + start.ny * (track.width / 2 - 0.01), track);
  assert.equal(onAsphalt.surface, 'asphalt');
  assert.equal(onAsphalt.onTrack, true);

  const onKerb = car.getTrackSurface(start.x + start.nx * (track.width / 2 + 0.3),
    start.y + start.ny * (track.width / 2 + 0.3), track);
  assert.equal(onKerb.surface, 'kerb');
  assert.equal(onKerb.onTrack, true);

  const onGrass = car.getTrackSurface(start.x + start.nx * (track.width / 2 + 1.0),
    start.y + start.ny * (track.width / 2 + 1.0), track);
  assert.equal(onGrass.surface, 'grass');
  assert.equal(onGrass.onTrack, false);
});

test('boost activates, drains and is capped by the car top speed', () => {
  const track = buildTrack(TRACK_DEFINITIONS['solana-circuit']);
  const start = track.points[0];
  const car = new CarPhysics('formula-a');
  car.reset(start.x, start.y, start.heading);

  assert.equal(car.boost.active, false);
  assert.equal(car.boost.charge, 1);

  car.step({ throttle: 1, boost: true }, 1 / 60, track);
  assert.equal(car.boost.active, true);
  assert.ok(car.boost.charge < 1);

  for (let i = 0; i < 60 * 10; i++) car.step({ throttle: 1 }, 1 / 60, track);
  assert.equal(car.boost.active, false);
  assert.ok(car.speed <= CAR_SPECS['formula-a'].topSpeed + 0.01);
});

test('racing line stays inside the corridor and within speed limits for every car', () => {
  for (const [trackId, def] of Object.entries(TRACK_DEFINITIONS)) {
    const track = buildTrack(def);
    for (const [carId, spec] of Object.entries(CAR_SPECS)) {
      const line = optimizeRacingLine(track, spec);
      const halfW = (track.width / 2) * 0.75;
      assert.equal(line.linePoints.length, track.points.length);
      assert.ok(Number.isFinite(line.theoreticalLapTime) && line.theoreticalLapTime > 0);
      assert.ok(line.optimalBoostIndex >= 0 && line.optimalBoostIndex < line.linePoints.length);
      assert.ok(line.apexCount >= 0);

      for (const pt of line.linePoints) {
        assert.ok(Number.isFinite(pt.x) && Number.isFinite(pt.y), `${trackId}/${carId}: bad point`);
        assert.ok(Number.isFinite(pt.offset) && Math.abs(pt.offset) <= halfW + 1e-9,
          `${trackId}/${carId}: line leaves corridor`);
        assert.ok(Number.isFinite(pt.targetSpeed) && pt.targetSpeed > 0 && pt.targetSpeed <= spec.topSpeed + 1e-9,
          `${trackId}/${carId}: speed out of range`);
        assert.ok(['accel', 'brake', 'apex'].includes(pt.state));
      }
    }
  }
});

test('autopilot completes a clean lap on every published track', () => {
  const dt = 1 / 60;
  for (const [id, def] of Object.entries(TRACK_DEFINITIONS)) {
    const track = buildTrack(def);
    const spec = CAR_SPECS['formula-a'];
    const line = optimizeRacingLine(track, spec);
    const car = new CarPhysics('formula-a');
    const autopilot = new AutopilotController(line);
    const start = track.points[0];
    car.reset(start.x, start.y, start.heading);

    let crossedStart = false;
    let lapTime = null;
    let lastIdx = 0;
    const n = track.points.length;

    for (let step = 0; step < 60 * 120; step++) {
      const input = autopilot.computeControls(car);
      assert.ok(input.steer >= -1 && input.steer <= 1, `${id}: steer out of range`);
      assert.ok(input.throttle >= 0 && input.throttle <= 1, `${id}: throttle out of range`);
      assert.ok(input.brake >= 0 && input.brake <= 1, `${id}: brake out of range`);
      assert.equal(typeof input.boost, 'boolean');

      car.step(input, dt, track);
      assert.equal(car.onTrack, true, `${id}: car left the track at step ${step}`);
      assert.ok(car.speed <= spec.topSpeed * spec.boostSpeedMul + 0.01, `${id}: speed cap exceeded`);

      const idx = car.currentTrackIndex;
      if (lastIdx > n * 0.8 && idx < n * 0.2) {
        if (crossedStart) {
          lapTime = (step + 1) * dt;
          break;
        }
        crossedStart = true;
      }
      lastIdx = idx;
    }

    assert.ok(lapTime !== null, `${id}: autopilot did not finish a lap in 120 s`);
    assert.ok(lapTime > line.theoreticalLapTime, `${id}: lap time below theoretical minimum`);
  }
});

test('userscript exports a valid header and a decodable bookmarklet', () => {
  assert.match(USERSCRIPT_CODE, /\/\/ ==UserScript==/);
  assert.match(USERSCRIPT_CODE, /@match\s+https:\/\/race2win\.xyz\/\*/);
  assert.match(USERSCRIPT_CODE, /window\.__APEX_PRO_LOADED__/);

  const bookmarklet = generateBookmarklet();
  const match = /^javascript:eval\(decodeURIComponent\('(.*)'\)\);$/s.exec(bookmarklet);
  assert.ok(match, 'bookmarklet must use the javascript: eval wrapper');

  const decoded = decodeURIComponent(match[1]);
  assert.ok(!decoded.includes('==UserScript=='), 'metadata must be stripped');
  assert.ok(!decoded.includes('==/UserScript=='), 'metadata must be stripped');
  assert.ok(decoded.includes('window.__APEX_PRO_LOADED__'));
  assert.equal(decoded, USERSCRIPT_CODE.replace(/\/\/ ==UserScript==[\s\S]*?\/\/ ==\/UserScript==/, '').trim());
});
