import test from 'node:test';
import assert from 'node:assert/strict';
import { installDom } from './dom-harness.mjs';
import { USERSCRIPT_CODE } from '../../js/userscript.js';

const dom = installDom();

// Record timers instead of scheduling real ones, so the test controls every
// tick the userscript sets up.
const intervals = [];
const timeouts = [];
let nextTimerId = 1;
globalThis.setInterval = (fn, ms) => {
  intervals.push({ fn, ms });
  return nextTimerId++;
};
globalThis.setTimeout = (fn, ms) => {
  timeouts.push({ fn, ms });
  return nextTimerId++;
};
const opened = [];
dom.window.open = (url) => {
  opened.push(url);
  return null;
};

const runUserscript = () => (0, eval)(USERSCRIPT_CODE);
const nextFrame = () => {
  const frame = dom.frames.pop();
  assert.ok(frame, 'the userscript must schedule an animation frame');
  frame();
};

test('userscript mounts the HUD, toggles on a second injection and follows hotkeys', () => {
  runUserscript();

  assert.equal(dom.window.__APEX_PRO_LOADED__, true);
  const hud = dom.element('apex-pro-hud');
  assert.ok(hud, 'the userscript must create the HUD element');
  assert.equal(dom.document.body.children.includes(hud), true, 'the HUD must be attached to the page body');
  assert.equal(hud.id, 'apex-pro-hud');
  assert.ok(hud.innerHTML.includes('APEX PRO // R2W'));
  for (const id of ['apex-hud-header', 'apex-hud-speed', 'apex-hud-scrub', 'apex-hud-alert',
    'apex-opt-gascut', 'apex-opt-audio', 'apex-opt-autopilot', 'apex-btn-export-track']) {
    assert.ok(dom.element(id), `${id} must exist inside the HUD`);
  }
  assert.equal(dom.element('apex-opt-gascut').checked, true);
  assert.equal(dom.element('apex-opt-audio').checked, true);
  assert.equal(dom.element('apex-opt-autopilot').checked, false);
  assert.equal(dom.frames.length, 1, 'the telemetry loop must start once');

  // A second run toggles the HUD instead of mounting a new one.
  assert.equal(dom.document.body.children.length, 1);
  runUserscript();
  assert.equal(dom.element('apex-pro-hud').style.display, 'none');
  runUserscript();
  assert.equal(dom.element('apex-pro-hud').style.display, 'block');
  assert.equal(dom.document.body.children.length, 1);
  assert.equal(dom.frames.length, 1);

  // H key toggles the HUD off and on.
  dom.window.fire('keydown', { key: 'h' });
  assert.equal(hud.style.display, 'none');
  dom.window.fire('keydown', { key: 'H' });
  assert.equal(hud.style.display, 'block');

  // Close and minimize buttons change the HUD parts.
  dom.element('apex-hud-minimize').dispatch('click');
  assert.equal(dom.element('apex-hud-body').style.display, 'none');
  assert.equal(dom.element('apex-hud-minimize').innerText, '+');
  dom.element('apex-hud-minimize').dispatch('click');
  assert.equal(dom.element('apex-hud-body').style.display, 'block');
  assert.equal(dom.element('apex-hud-minimize').innerText, '–');

  dom.element('apex-hud-close').dispatch('click');
  assert.equal(hud.style.display, 'none');
  assert.equal(hud.style.display, 'none');
});

test('userscript telemetry loop tracks speed, scrub, autopilot and key pulses', () => {
  const hud = dom.element('apex-pro-hud');
  hud.style.display = 'block';

  // Hold throttle and steer long enough to raise speed and tire scrub.
  dom.window.fire('keydown', { code: 'ArrowUp' });
  dom.window.fire('keydown', { code: 'ArrowRight' });
  const audio = [];
  const OriginalAudioContext = dom.window.AudioContext;
  dom.window.AudioContext = class extends OriginalAudioContext {
    createOscillator() {
      const osc = super.createOscillator();
      audio.push(osc);
      return osc;
    }
  };

  const speedEl = dom.element('apex-hud-speed');
  const scrubEl = dom.element('apex-hud-scrub');
  for (let i = 0; i < 20; i++) nextFrame();
  assert.match(speedEl.innerHTML, /^\d+\.\d /);
  assert.ok(speedEl.innerHTML.includes('km/h'));
  assert.ok(Number.parseFloat(speedEl.innerHTML) > 0, 'speed must rise while the throttle is held');
  assert.match(scrubEl.innerText, /^\d+%$/);

  // Keep turning until the scrub warning trips.
  for (let i = 0; i < 40; i++) nextFrame();
  assert.ok(Number.parseInt(scrubEl.innerText, 10) > 70, 'scrub must rise while steering at speed');
  assert.equal(dom.element('apex-hud-alert').innerText, 'WARNING: EXCESS TIRE SCRUB (SPEED BLEED!)');
  assert.equal(scrubEl.style.color, '#ff3344');
  assert.ok(audio.length > 0, 'the scrub warning must trigger the alert beep');

  dom.window.fire('keyup', { code: 'ArrowRight' });
  dom.window.fire('keyup', { code: 'ArrowUp' });
  for (let i = 0; i < 30; i++) nextFrame();
  assert.equal(dom.element('apex-hud-alert').innerText, 'TRACTION STABLE - ON LINE');

  // Ctrl+Shift+A turns autopilot on, and the loop holds throttle for it.
  const dispatched = [];
  const record = event => dispatched.push(`${event.type}:${event.code}:${event.repeat === true}`);
  dom.window.addEventListener('keydown', record);
  dom.window.addEventListener('keyup', record);

  dom.window.fire('keydown', { key: 'a', ctrlKey: true, shiftKey: true });
  const toggle = dom.element('apex-opt-autopilot');
  assert.equal(toggle.checked, true);
  assert.equal(dom.element('apex-hud-alert').innerText, '⚡ AUTOPILOT ACTIVE - OPTIMAL RACING LINE');
  nextFrame();
  assert.ok(dispatched.includes('keydown:ArrowUp:false'), 'autopilot must press the throttle key');

  // Turning autopilot off releases every synthetic key.
  dom.window.fire('keydown', { key: 'A', ctrlKey: true, shiftKey: true });
  assert.equal(toggle.checked, false);
  assert.ok(dispatched.includes('keyup:ArrowUp:false'), 'autopilot off must release held keys');

  // The 16 ms gas-cut timer pulses ArrowUp every 12 ticks while throttle is held.
  const gasCut = intervals.find(entry => entry.ms === 16);
  assert.ok(gasCut, 'the gas-cut timer must be registered at 16 ms');
  dispatched.length = 0;
  dom.window.fire('keydown', { code: 'ArrowUp' });
  for (let i = 0; i < 12; i++) gasCut.fn();
  assert.ok(dispatched.includes('keydown:ArrowUp:true'), 'the gas-cut timer must send a repeat keydown');

  dom.window.fire('keyup', { code: 'ArrowUp' });
  dispatched.length = 0;
  gasCut.fn();
  assert.deepEqual(dispatched, [], 'no pulse is sent when the throttle is up');
});

test('userscript export button copies the track and opens the external page', () => {
  const btn = dom.element('apex-btn-export-track');

  dom.clipboard.text = null;
  opened.length = 0;
  timeouts.length = 0;
  delete dom.window.track;
  btn.dispatch('click');
  assert.equal(opened.length, 0);
  assert.equal(btn.innerText, 'Start race to grab track!');
  assert.equal(timeouts.length, 1);
  timeouts.pop().fn();
  assert.equal(btn.innerText, '📥 Export Track to Apex Pro');

  dom.window.track = { items: [20, 'R90:8', 20] };
  btn.dispatch('click');
  assert.equal(dom.clipboard.text, JSON.stringify([20, 'R90:8', 20]));
  assert.equal(btn.innerText, 'Track Copied! Opening...');
  assert.equal(opened.length, 1);
  assert.ok(opened[0].startsWith('https://antigravity.luch.dev/site/'));
  assert.ok(opened[0].includes('#custom=' + encodeURIComponent(JSON.stringify([20, 'R90:8', 20]))));
  timeouts.pop().fn();
  assert.equal(btn.innerText, '📥 Export Track to Apex Pro');
  delete dom.window.track;
});
