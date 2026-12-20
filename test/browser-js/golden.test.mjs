// Golden-value tests for the root physics step and racing line solver.
// These values are fixed snapshots. A change in the physics constants, the
// integration order or the solver passes must update them on purpose.

import test from 'node:test';
import assert from 'node:assert/strict';
import { CAR_SPECS, CarPhysics } from '../../js/physics.js';
import { TRACK_DEFINITIONS, buildTrack } from '../../js/tracks.js';
import { optimizeRacingLine } from '../../js/racing_line.js';
import { AutopilotController } from '../../js/autopilot.js';

const DT = 1 / 60;

function close(actual, expected, label, eps = 1e-5) {
  assert.ok(Math.abs(actual - expected) <= eps,
    `${label}: expected ${expected}, got ${actual}`);
}

function newCar(track) {
  const start = track.points[0];
  const car = new CarPhysics('formula-a');
  car.reset(start.x, start.y, start.heading);
  return car;
}

test('physics step produces the fixed speed, heading and position', () => {
  const track = buildTrack(TRACK_DEFINITIONS['solana-circuit']);

  // 60 steps of full throttle on the start straight.
  const straight = newCar(track);
  for (let i = 0; i < 60; i++) straight.step({ throttle: 1 }, DT, track);
  close(straight.x, 3.232984, 'straight x');
  close(straight.y, -0.010131, 'straight y');
  close(straight.heading, -0.003134, 'straight heading');
  close(straight.speed, 6.36, 'straight speed');
  close(straight.scrubPenalty, 0, 'straight scrub');
  close(straight.lateralG, 0, 'straight lateralG');

  // 60 more steps with full right steer. The car leaves the track.
  for (let i = 0; i < 60; i++) straight.step({ throttle: 1, steer: 1 }, DT, track);
  close(straight.x, 7.722623, 'turn x');
  close(straight.y, 5.450279, 'turn y');
  close(straight.heading, 1.774232, 'turn heading');
  close(straight.speed, 6.531848, 'turn speed');
  close(straight.steer, 0.999996, 'turn steer');
  close(straight.scrubPenalty, 0.999996, 'turn scrub');
  close(straight.lateralG, 1.342136, 'turn lateralG');
  assert.equal(straight.surface, 'grass');
  assert.equal(straight.onTrack, false);
});

test('boost step produces the fixed speed, charge and position', () => {
  const track = buildTrack(TRACK_DEFINITIONS['solana-circuit']);
  const car = newCar(track);

  for (let i = 0; i < 30; i++) car.step({ throttle: 1, boost: true }, DT, track);
  assert.equal(car.boost.active, true);
  close(car.speed, 4.77, 'boost speed');
  close(car.boost.charge, 0.895833, 'boost charge');
  close(car.x, 1.232244, 'boost x');
});

test('racing line solver produces the fixed lap time, boost index and points', () => {
  const track = buildTrack(TRACK_DEFINITIONS['solana-circuit']);
  const line = optimizeRacingLine(track, CAR_SPECS['formula-a']);

  assert.equal(line.linePoints.length, 635);
  assert.equal(line.optimalBoostIndex, 8);
  assert.equal(line.apexCount, 167);
  close(line.theoreticalLapTime, 30.331, 'theoretical lap', 0.001);

  const expected = [
    { index: 0, x: 0.003358, y: 1.071518, offset: 1.071523, targetSpeed: 9.982764, state: 'apex' },
    { index: 10, x: 6.71478, y: 0.316001, offset: 0.337045, targetSpeed: 13.005375, state: 'accel' },
    { index: 25, x: 16.784409, y: -0.020739, offset: 0.031868, targetSpeed: 14.550049, state: 'accel' },
    { index: 40, x: 26.854888, y: -0.086346, offset: -0.002175, targetSpeed: 14.6, state: 'accel' },
    { index: 60, x: 40.282057, y: -0.217424, offset: -0.091168, targetSpeed: 14.6, state: 'accel' },
    { index: 90, x: 59.786135, y: 2.129983, offset: 0.573468, targetSpeed: 10.139163, state: 'brake' },
    { index: 120, x: 70.410997, y: 15.466005, offset: 0.055753, targetSpeed: 14.017679, state: 'accel' }
  ];
  for (const want of expected) {
    const pt = line.linePoints[want.index];
    close(pt.x, want.x, `point ${want.index} x`);
    close(pt.y, want.y, `point ${want.index} y`);
    close(pt.offset, want.offset, `point ${want.index} offset`);
    close(pt.targetSpeed, want.targetSpeed, `point ${want.index} targetSpeed`);
    assert.equal(pt.state, want.state, `point ${want.index} state`);
  }
});

test('racing line solver produces fixed lap times for each car', () => {
  const track = buildTrack(TRACK_DEFINITIONS['solana-circuit']);
  const expected = {
    'formula-a': { lap: 30.331, boost: 8, apex: 167 },
    'go-kart': { lap: 32.353, boost: 8, apex: 165 },
    'gt-class-a': { lap: 32.877, boost: 8, apex: 155 }
  };
  for (const [carId, want] of Object.entries(expected)) {
    const line = optimizeRacingLine(track, CAR_SPECS[carId]);
    close(line.theoreticalLapTime, want.lap, `${carId} lap`, 0.001);
    assert.equal(line.optimalBoostIndex, want.boost, `${carId} boost index`);
    assert.equal(line.apexCount, want.apex, `${carId} apex count`);
  }
});

test('autopilot lap finishes on the fixed step', () => {
  const track = buildTrack(TRACK_DEFINITIONS['solana-circuit']);
  const line = optimizeRacingLine(track, CAR_SPECS['formula-a']);
  const car = newCar(track);
  const autopilot = new AutopilotController(line);
  const n = track.points.length;

  let crossedStart = false;
  let lastIdx = 0;
  let steps = null;
  for (let step = 0; step < 60 * 120; step++) {
    const input = autopilot.computeControls(car);
    car.step(input, DT, track);
    const idx = car.currentTrackIndex;
    if (lastIdx > n * 0.8 && idx < n * 0.2) {
      if (crossedStart) {
        steps = step + 1;
        break;
      }
      crossedStart = true;
    }
    lastIdx = idx;
  }
  assert.equal(steps, 4265, 'autopilot lap step count');
});
