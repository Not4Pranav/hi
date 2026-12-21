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

test('custom track option imports a track through the page panel', () => {
  const app = dom.window.app;
  const select = dom.element('track-select');
  const panel = dom.element('custom-track-panel');
  const input = dom.element('custom-track-input');
  const loadBtn = dom.element('btn-load-custom');
  const error = dom.element('custom-track-error');

  const before = app.currentTrackId;
  select.value = 'custom';
  select.dispatch('change');
  assert.equal(panel.hidden, false, 'selecting custom must show the panel');
  assert.equal(app.currentTrackId, before, 'selecting custom must keep the current track');

  input.value = '10, 20';
  loadBtn.dispatch('click');
  assert.match(error.innerText, /at least 3 segments/);
  assert.equal(app.currentTrackId, before, 'bad input must keep the current track');

  input.value = '{"name":"Test Circuit","width":4,"items":[20,"R90:8",20,"L90:8",20,"R90:8",20,"L90:8"]}';
  loadBtn.dispatch('click');
  assert.equal(error.innerText, '');
  assert.equal(app.currentTrackId, 'custom-circuit');
  assert.equal(dom.element('ui-track-name').innerText, 'Test Circuit');
  assert.ok(app.track.points.length > 0);
  assert.ok(app.racingLineData.theoreticalLapTime > 0);

  app.update(1 / 60);
  assert.ok(app.car.speed > 0, 'the bot must drive on the custom track');

  select.value = 'solana-circuit';
  select.dispatch('change');
  assert.equal(panel.hidden, true);
  assert.equal(app.currentTrackId, 'solana-circuit');
});

test('audio toggle button turns the sound engine on and off through the page', () => {
  const app = dom.window.app;
  const btn = dom.element('btn-audio-toggle');
  assert.equal(app.sound.enabled, false);

  btn.dispatch('click');
  assert.equal(app.sound.enabled, true);
  assert.ok(app.sound.ctx, 'toggle on must create the audio context');
  assert.equal(btn.innerText, '🔊 Audio: ON');

  app.update(1 / 60);
  assert.ok(app.car.speed > 0);
  assert.ok(app.sound.osc1.frequency.value > 50, 'engine pitch must follow the car');

  btn.dispatch('click');
  assert.equal(app.sound.enabled, false);
  assert.equal(btn.innerText, '🔇 Audio: OFF');
  assert.equal(app.sound.engineGain.gain.value, 0);
});

test('best lap plays the chime through the page loop', () => {
  const app = dom.window.app;
  const carSelect = dom.element('car-select');
  carSelect.value = 'formula-a';
  carSelect.dispatch('change');
  app.loadTrack('solana-circuit');

  const btn = dom.element('btn-audio-toggle');
  btn.dispatch('click');
  assert.equal(app.sound.enabled, true);

  let chimes = 0;
  app.sound.playLapChime = () => { chimes += 1; };
  for (let step = 0; step < 60 * 120 && app.bestLapTime === null; step++) {
    app.update(1 / 60);
  }
  assert.ok(app.bestLapTime > 0, 'the bot must set a best lap');
  assert.equal(chimes, 1, 'the best lap must play the chime once');

  btn.dispatch('click');
  assert.equal(app.sound.enabled, false);
});

test('manual driving mode takes keyboard input and reset puts the car on the grid', () => {
  const app = dom.window.app;
  app.loadTrack('solana-circuit');

  const manualBtn = dom.modeBtns.find(b => b.dataset.mode === 'manual');
  const botBtn = dom.modeBtns.find(b => b.dataset.mode === 'bot');
  botBtn.classList.add('active');
  manualBtn.dispatch('click');
  assert.equal(app.drivingMode, 'manual');
  assert.equal(manualBtn.classList.contains('active'), true);
  assert.equal(botBtn.classList.contains('active'), false);

  dom.window.fire('keydown', { code: 'ArrowUp' });
  dom.window.fire('keydown', { code: 'ArrowRight' });
  assert.equal(app.keys.up, true);
  assert.equal(app.keys.right, true);
  for (let i = 0; i < 30; i++) app.update(1 / 60);
  assert.ok(app.car.speed > 0, 'throttle key must move the car');
  assert.ok(app.car.steer > 0, 'steer key must turn the wheel');

  dom.window.fire('keyup', { code: 'ArrowUp' });
  dom.window.fire('keyup', { code: 'ArrowRight' });
  assert.equal(app.keys.up, false);
  assert.equal(app.keys.right, false);

  dom.window.fire('keydown', { code: 'Space' });
  app.update(1 / 60);
  assert.equal(app.car.boost.active, true, 'space key must fire the boost');
  dom.window.fire('keyup', { code: 'Space' });

  const start = app.track.points[0];
  assert.ok(Math.hypot(app.car.x - start.x, app.car.y - start.y) > 0.1, 'car must leave the grid');
  dom.element('btn-reset').dispatch('click');
  assert.ok(Math.hypot(app.car.x - start.x, app.car.y - start.y) < 1e-6, 'reset must return the car to the grid');
  assert.equal(app.hasCrossedStart, false);

  botBtn.dispatch('click');
  assert.equal(app.drivingMode, 'bot');
});

test('versus mode moves the ghost car and overlay toggles change what renders', () => {
  const app = dom.window.app;
  app.loadTrack('solana-circuit');

  const versusBtn = dom.modeBtns.find(b => b.dataset.mode === 'versus');
  versusBtn.dispatch('click');
  assert.equal(app.drivingMode, 'versus');
  for (let i = 0; i < 30; i++) app.update(1 / 60);
  assert.ok(app.ghostCar.speed > 0, 'versus mode must drive the ghost car');

  const cam = dom.element('btn-cam-toggle');
  cam.dispatch('click');
  assert.equal(app.cameraMode, 'overview');
  assert.equal(cam.innerText, 'Camera: Full Track');

  dom.element('chk-racing-line').checked = false;
  dom.element('chk-racing-line').dispatch('change');
  dom.element('chk-braking-zones').checked = false;
  dom.element('chk-braking-zones').dispatch('change');
  dom.element('chk-apex-markers').checked = false;
  dom.element('chk-apex-markers').dispatch('change');
  assert.equal(app.showRacingLine, false);
  assert.equal(app.showBrakingZones, false);
  assert.equal(app.showApexMarkers, false);
  app.render();

  for (const id of ['chk-racing-line', 'chk-braking-zones', 'chk-apex-markers']) {
    dom.element(id).checked = true;
    dom.element(id).dispatch('change');
  }
  assert.equal(app.showRacingLine, true);
  assert.equal(app.showBrakingZones, true);
  assert.equal(app.showApexMarkers, true);

  cam.dispatch('click');
  assert.equal(app.cameraMode, 'follow');
  assert.equal(cam.innerText, 'Camera: Follow Car');
  app.render();

  dom.modeBtns.find(b => b.dataset.mode === 'bot').dispatch('click');
  assert.equal(app.drivingMode, 'bot');
});

test('tab buttons switch panes and resize keeps the canvas at its container size', () => {
  const app = dom.window.app;
  const intelBtn = dom.tabBtns.find(b => b.dataset.tab === 'tab-track-intel');
  const physicsBtn = dom.tabBtns.find(b => b.dataset.tab === 'tab-physics-secrets');

  intelBtn.dispatch('click');
  assert.equal(dom.element('tab-track-intel').classList.contains('active'), true);
  assert.equal(dom.element('tab-userscript').classList.contains('active'), false);
  assert.equal(intelBtn.classList.contains('active'), true);

  physicsBtn.dispatch('click');
  assert.equal(dom.element('tab-physics-secrets').classList.contains('active'), true);
  assert.equal(dom.element('tab-track-intel').classList.contains('active'), false);

  const parent = app.canvas.parentElement;
  parent.width = 1000;
  parent.height = 500;
  dom.window.fire('resize');
  assert.equal(app.canvas.width, 1000);
  assert.equal(app.canvas.height, 500);
  assert.equal(app.canvas.style.width, '1000px');
  assert.equal(app.canvas.style.height, '500px');
});

test('copy buttons put the bookmarklet and userscript on the clipboard', async () => {
  const tick = () => new Promise(resolve => setImmediate(resolve));

  dom.clipboard.text = null;
  const bmBtn = dom.element('btn-copy-bookmarklet');
  bmBtn.dispatch('click');
  await tick();
  assert.ok(dom.clipboard.text.startsWith('javascript:eval'));
  assert.equal(bmBtn.innerText, 'Copied Code to Clipboard!');

  dom.clipboard.text = null;
  const usBtn = dom.element('btn-copy-userscript');
  usBtn.dispatch('click');
  await tick();
  assert.match(dom.clipboard.text, /==UserScript==/);
  assert.equal(usBtn.innerText, 'Copied to Clipboard!');
});

test('lap timing fills best lap, sectors, delta and bars during a run', () => {
  const app = dom.window.app;
  app.loadTrack('solana-circuit');
  app.bestLapTime = null;
  dom.modeBtns.find(b => b.dataset.mode === 'bot').dispatch('click');

  let s1Filled = false;
  let s2Filled = false;
  for (let step = 0; step < 60 * 120 && app.bestLapTime === null; step++) {
    app.update(1 / 60);
    app.updateUI();
    if (app.sectorTimes[0] !== null) s1Filled = true;
    if (app.sectorTimes[1] !== null) s2Filled = true;
  }
  assert.ok(s1Filled, 'sector 1 split must be recorded');
  assert.ok(s2Filled, 'sector 2 split must be recorded');
  assert.ok(app.bestLapTime > 0, 'the bot must set a best lap');

  app.updateUI();
  assert.match(dom.element('ui-best-lap').innerText, /^\d+\.\d{3}s$/);
  assert.match(dom.element('ui-s1-time').innerText, /^\d+\.\d{3}s$/);
  assert.match(dom.element('ui-s2-time').innerText, /^\d+\.\d{3}s$/);
  assert.equal(dom.element('ui-sector-box-1').classList.contains('sector-pb'), true);
  assert.equal(dom.element('ui-sector-box-2').classList.contains('sector-pb'), true);
  assert.match(dom.element('ui-lap-delta').innerText, / vs Theo$/);
  assert.ok(dom.element('ui-speed-bar').style.width.endsWith('%'));
  assert.ok(dom.element('ui-boost-bar').style.width.endsWith('%'));
  assert.match(dom.element('ui-scrub-pct').innerText, /^\d+%$/);
  assert.match(dom.element('ui-lateral-g').innerText, /G$/);
});

test('best lap clears on reset, car change and track change', () => {
  const app = dom.window.app;
  const runToBestLap = () => {
    dom.modeBtns.find(b => b.dataset.mode === 'bot').dispatch('click');
    for (let step = 0; step < 60 * 120 && app.bestLapTime === null; step++) {
      app.update(1 / 60);
    }
    app.updateUI();
    assert.ok(app.bestLapTime > 0, 'the bot must set a best lap');
    assert.match(dom.element('ui-best-lap').innerText, /^\d+\.\d{3}s$/);
  };

  const carSelect = dom.element('car-select');
  carSelect.value = 'formula-a';
  carSelect.dispatch('change');
  app.loadTrack('solana-circuit');

  runToBestLap();
  dom.element('btn-reset').dispatch('click');
  assert.equal(app.bestLapTime, null, 'reset must clear the best lap');
  assert.equal(dom.element('ui-best-lap').innerText, '--.---s');

  runToBestLap();
  carSelect.value = 'go-kart';
  carSelect.dispatch('change');
  assert.equal(app.bestLapTime, null, 'a car change must clear the best lap');
  assert.equal(dom.element('ui-best-lap').innerText, '--.---s');

  carSelect.value = 'formula-a';
  carSelect.dispatch('change');
  runToBestLap();
  app.loadTrack('mirrormere');
  assert.equal(app.bestLapTime, null, 'a track change must clear the best lap');
  assert.equal(dom.element('ui-best-lap').innerText, '--.---s');
});

test('sector timing shows all three splits after a full lap', () => {
  const app = dom.window.app;
  app.loadTrack('solana-circuit');
  app.bestLapTime = null;
  dom.modeBtns.find(b => b.dataset.mode === 'bot').dispatch('click');

  const seen = [false, false, false];
  for (let step = 0; step < 60 * 120 && app.bestLapTime === null; step++) {
    app.update(1 / 60);
    app.updateUI();
    for (let s = 0; s < 3; s++) {
      if (app.sectorTimes[s] !== null) seen[s] = true;
    }
  }
  assert.ok(app.bestLapTime > 0, 'the bot must set a best lap');
  assert.deepEqual(seen, [true, true, true], 'all three sector splits must be recorded');

  assert.match(dom.element('ui-s1-time').innerText, /^\d+\.\d{3}s$/);
  assert.match(dom.element('ui-s2-time').innerText, /^\d+\.\d{3}s$/);
  assert.match(dom.element('ui-s3-time').innerText, /^\d+\.\d{3}s$/);
  assert.notEqual(dom.element('ui-s3-time').innerText, '--.---s', 'sector 3 must show its time');
  assert.equal(dom.element('ui-sector-box-3').classList.contains('sector-pb'), true);

  const [s1, s2, s3] = app.sectorTimes;
  assert.ok(Math.abs(s1 + s2 + s3 - app.bestLapTime) < 1e-9, 'splits must add up to the lap time');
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
