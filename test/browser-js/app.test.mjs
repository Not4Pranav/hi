import test from 'node:test';
import assert from 'node:assert/strict';
import { TRACK_DEFINITIONS } from '../../js/tracks.js';
import { installDom } from './dom-harness.mjs';

const dom = installDom();
const { TelemetryManager } = await import('../../js/telemetry.js');
const { SoundEngine } = await import('../../js/sound.js');
await import('../../js/app.js');

test('app starts on DOMContentLoaded, loads the default track and drives the bot', () => {
  dom.fireDomReady();
  const app = dom.window.app;
  assert.ok(app, 'DOMContentLoaded must create window.app');
  assert.equal(app.currentTrackId, 'solana-circuit');
  assert.ok(app.track.points.length > 0);
  assert.ok(app.racingLineData.theoreticalLapTime > 0);
  assert.match(dom.element('ui-track-name').innerText, /Solana Circuit/);
  assert.ok(dom.element('bookmarklet-link').href.startsWith('javascript:'));
  assert.ok(dom.element('userscript-code-display').value.includes('__APEX_PRO_LOADED__'));
  assert.ok(dom.frames.length > 0, 'the animation loop must be scheduled');

  const x0 = app.car.x;
  app.update(1 / 60);
  assert.ok(app.car.speed > 0, 'bot throttle must move the car');
  assert.ok(app.car.x !== x0, 'car position must change after one update');

  app.render();
  app.updateUI();
  assert.equal(Number(dom.element('ui-speed-kmh').innerText), Math.round(app.car.speed * 3.6));
  assert.ok(dom.element('ui-speed-ms').innerText.endsWith('m/s'));
  assert.equal(dom.element('ui-current-lap').innerText, '0.000s');
});

test('app loads every published track and updates the UI', () => {
  const app = dom.window.app;
  for (const [id, def] of Object.entries(TRACK_DEFINITIONS)) {
    app.loadTrack(id);
    assert.equal(app.currentTrackId, id);
    assert.ok(app.track.points.length > 0);
    assert.equal(dom.element('ui-track-name').innerText, def.name);
    assert.match(dom.element('ui-track-length').innerText, /^\d+m$/);
    assert.match(dom.element('ui-theoretical-lap').innerText, /^\d+\.\d{3}s$/);
  }
});

test('car selector rebuilds the car and racing line', () => {
  const app = dom.window.app;
  app.loadTrack('solana-circuit');
  const select = dom.element('car-select');
  select.value = 'go-kart';
  select.dispatch('change');

  assert.equal(app.currentCarClass, 'go-kart');
  assert.equal(app.car.spec.name, 'Go-Kart');
  assert.equal(app.ghostCar.spec.name, 'Go-Kart');
  assert.equal(app.autopilot.linePoints.length, app.racingLineData.linePoints.length);
  assert.match(dom.element('ui-theoretical-lap').innerText, /^\d+\.\d{3}s$/);
});

test('telemetry records ticks and draws without a real canvas', () => {
  const telemetry = new TelemetryManager('telemetry-canvas');
  const car = {
    speed: 10,
    throttle: 1,
    brake: 0,
    steer: 0.5,
    scrubPenalty: 0.2,
    lateralG: 1.5,
    spec: { launchAccel: 6, brakeDecel: 8 }
  };

  telemetry.recordTick(car, {}, 1 / 60);
  assert.equal(telemetry.historyIdx, 1);
  assert.ok(Math.abs(telemetry.speedHistory[0] - 36) < 1e-4);
  assert.equal(telemetry.throttleHistory[0], 1);
  assert.equal(telemetry.steerHistory[0], 0.5);

  for (let i = 0; i < telemetry.historyLength + 3; i++) telemetry.recordTick(car, {}, 1 / 60);
  assert.equal(telemetry.historyIdx, telemetry.historyLength + 4);

  telemetry.drawGraphs();
  telemetry.drawGGDiagram('gg-canvas', car);
});

test('sound engine toggles, updates and plays a lap chime with a stubbed AudioContext', () => {
  const sound = new SoundEngine();
  assert.equal(sound.enabled, false);
  assert.equal(sound.toggle(), true);
  assert.ok(sound.ctx, 'toggle on must create the audio context');
  assert.equal(sound.enabled, true);

  sound.update({
    speed: 10,
    throttle: 1,
    scrubPenalty: 0.6,
    surface: 'kerb',
    spec: { topSpeed: 14.6 }
  });
  sound.playLapChime();

  assert.equal(sound.toggle(), false);
  sound.update({
    speed: 10,
    throttle: 0,
    scrubPenalty: 0,
    surface: 'asphalt',
    spec: { topSpeed: 14.6 }
  });
  sound.silenceAll();
});
