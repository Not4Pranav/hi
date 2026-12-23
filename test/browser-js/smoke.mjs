// Real-browser smoke test for the root page. Serves the workspace on a local
// HTTP server, starts headless Chrome, opens index.html and drives it through
// the DevTools protocol with Node's built-in WebSocket. No package is needed.
//
// Set CHROME_BIN to choose the browser. Otherwise the test looks for a system
// Chrome on PATH and then for a local .browsers/chrome download.

import { createServer } from 'node:http';
import { spawn, spawnSync } from 'node:child_process';
import { existsSync, mkdtempSync, readFileSync, readdirSync, rmSync, statSync } from 'node:fs';
import { tmpdir } from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../..');
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));

function findChrome() {
  if (process.env.CHROME_BIN) {
    if (!existsSync(process.env.CHROME_BIN)) {
      throw new Error(`CHROME_BIN does not exist: ${process.env.CHROME_BIN}`);
    }
    return process.env.CHROME_BIN;
  }
  const names = ['google-chrome', 'google-chrome-stable', 'chromium', 'chromium-browser'];
  for (const name of names) {
    const found = spawnSync('which', [name], { encoding: 'utf8' });
    if (found.status === 0 && found.stdout.trim()) return found.stdout.trim();
  }
  for (const fixed of ['/opt/google/chrome/chrome', '/usr/bin/google-chrome', '/usr/bin/chromium']) {
    if (existsSync(fixed)) return fixed;
  }
  const chromeRoot = path.join(root, '.browsers', 'chrome');
  if (existsSync(chromeRoot)) {
    const dirs = readdirSync(chromeRoot).sort().reverse();
    for (const dir of dirs) {
      for (const rel of ['chrome-linux64/chrome', 'chrome-linux/chrome', 'chrome-mac/Chromium.app/Contents/MacOS/Chromium']) {
        const candidate = path.join(chromeRoot, dir, rel);
        if (existsSync(candidate)) return candidate;
      }
    }
  }
  throw new Error('No Chrome binary found. Set CHROME_BIN to a Chrome or Chromium path.');
}

const MIME = {
  '.html': 'text/html; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.mjs': 'text/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.json': 'application/json; charset=utf-8',
  '.svg': 'image/svg+xml'
};

function startServer() {
  const server = createServer((req, res) => {
    try {
      const urlPath = decodeURIComponent(new URL(req.url, 'http://127.0.0.1').pathname);
      let filePath = path.resolve(root, `.${urlPath}`);
      if (!filePath.startsWith(root + path.sep) && filePath !== root) {
        res.writeHead(403);
        res.end('forbidden');
        return;
      }
      if (statSync(filePath).isDirectory()) filePath = path.join(filePath, 'index.html');
      const body = readFileSync(filePath);
      res.writeHead(200, { 'content-type': MIME[path.extname(filePath)] || 'application/octet-stream' });
      res.end(body);
    } catch {
      res.writeHead(404);
      res.end('not found');
    }
  });
  return new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(0, '127.0.0.1', () => resolve(server));
  });
}

class Cdp {
  constructor(wsUrl) {
    this.ws = new WebSocket(wsUrl);
    this.nextId = 1;
    this.pending = new Map();
    this.listeners = [];
  }

  async connect() {
    await new Promise((resolve, reject) => {
      this.ws.addEventListener('open', resolve, { once: true });
      this.ws.addEventListener('error', () => reject(new Error('DevTools WebSocket failed to open')), { once: true });
    });
    this.ws.addEventListener('message', event => {
      const msg = JSON.parse(event.data);
      if (msg.id) {
        const entry = this.pending.get(msg.id);
        if (!entry) return;
        this.pending.delete(msg.id);
        if (msg.error) entry.reject(new Error(`${entry.method}: ${msg.error.message}`));
        else entry.resolve(msg.result);
        return;
      }
      for (const fn of this.listeners) fn(msg);
    });
  }

  onEvent(fn) {
    this.listeners.push(fn);
  }

  send(method, params = {}) {
    const id = this.nextId++;
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pending.delete(id);
        reject(new Error(`${method}: timed out`));
      }, 15000);
      this.pending.set(id, {
        method,
        resolve: value => { clearTimeout(timer); resolve(value); },
        reject: error => { clearTimeout(timer); reject(error); }
      });
      this.ws.send(JSON.stringify({ id, method, params }));
    });
  }

  close() {
    this.ws.close();
  }
}

async function main() {
  const checks = [];
  const check = (name, ok, detail = '') => {
    checks.push({ name, ok });
    console.log(`${ok ? 'ok' : 'not ok'} - ${name}${detail ? ` (${detail})` : ''}`);
  };

  const chromeBin = findChrome();
  const server = await startServer();
  const baseUrl = `http://127.0.0.1:${server.address().port}/`;
  const profileDir = mkdtempSync(path.join(tmpdir(), 'r2w-smoke-'));
  let chrome = null;
  let cdp = null;

  try {
    chrome = spawn(chromeBin, [
      '--headless=new',
      '--no-sandbox',
      '--disable-gpu',
      '--disable-dev-shm-usage',
      '--disable-extensions',
      '--no-first-run',
      '--no-default-browser-check',
      '--hide-scrollbars',
      '--mute-audio',
      '--autoplay-policy=no-user-gesture-required',
      '--window-size=1280,900',
      '--remote-debugging-port=0',
      `--user-data-dir=${profileDir}`,
      'about:blank'
    ], { stdio: ['ignore', 'ignore', 'pipe'] });

    let stderr = '';
    chrome.stderr.on('data', chunk => { stderr += chunk; });
    let exited = false;
    chrome.once('exit', () => { exited = true; });

    const portFile = path.join(profileDir, 'DevToolsActivePort');
    const deadline = Date.now() + 15000;
    while (!existsSync(portFile)) {
      if (exited) throw new Error(`Chrome exited before DevTools was ready:\n${stderr}`);
      if (Date.now() > deadline) throw new Error(`Chrome did not write DevToolsActivePort:\n${stderr}`);
      await sleep(100);
    }
    const debugPort = readFileSync(portFile, 'utf8').split('\n')[0].trim();

    let pageTarget = null;
    const targetDeadline = Date.now() + 10000;
    while (!pageTarget) {
      const targets = await (await fetch(`http://127.0.0.1:${debugPort}/json/list`)).json();
      pageTarget = targets.find(t => t.type === 'page');
      if (!pageTarget) {
        if (Date.now() > targetDeadline) throw new Error('Chrome exposed no page target');
        await sleep(100);
      }
    }

    cdp = new Cdp(pageTarget.webSocketDebuggerUrl);
    await cdp.connect();

    const pageErrors = [];
    cdp.onEvent(msg => {
      if (msg.method === 'Runtime.exceptionThrown') {
        const d = msg.params.exceptionDetails;
        pageErrors.push(d.exception?.description || d.text || 'uncaught exception');
      } else if (msg.method === 'Runtime.consoleAPICalled' && msg.params.type === 'error') {
        pageErrors.push(msg.params.args.map(a => a.value ?? a.description ?? '').join(' '));
      } else if (msg.method === 'Log.entryAdded' && msg.params.entry.level === 'error') {
        pageErrors.push(`${msg.params.entry.text} (${msg.params.entry.url || 'page'})`);
      } else if (msg.method === 'Network.responseReceived' && msg.params.response.status >= 400) {
        pageErrors.push(`HTTP ${msg.params.response.status} for ${msg.params.response.url}`);
      } else if (msg.method === 'Network.loadingFailed' && !msg.params.canceled) {
        pageErrors.push(`load failed: ${msg.params.errorText}`);
      }
    });

    await cdp.send('Page.enable');
    await cdp.send('Runtime.enable');
    await cdp.send('Log.enable');
    await cdp.send('Network.enable');

    const evaluate = async expression => {
      const result = await cdp.send('Runtime.evaluate', { expression, returnByValue: true, awaitPromise: true });
      if (result.exceptionDetails) {
        throw new Error(result.exceptionDetails.exception?.description || result.exceptionDetails.text);
      }
      return result.result.value;
    };

    const waitFor = async (expression, timeoutMs) => {
      const until = Date.now() + timeoutMs;
      while (Date.now() < until) {
        try {
          if (await evaluate(expression)) return true;
        } catch {
          // A module may not have defined the value yet; keep polling.
        }
        await sleep(100);
      }
      return false;
    };

    await cdp.send('Page.navigate', { url: baseUrl });

    const booted = await waitFor("document.readyState === 'complete' && !!window.app", 10000);
    check('page loads and creates window.app', booted);

    if (booted) {
      const start = await evaluate(`(() => ({
        title: document.title,
        trackId: window.app.currentTrackId,
        trackName: document.getElementById('ui-track-name').textContent,
        points: window.app.track.points.length,
        bodyBg: getComputedStyle(document.body).backgroundColor,
        canvasW: document.getElementById('sim-canvas').width,
        canvasH: document.getElementById('sim-canvas').height,
        customDisplay: getComputedStyle(document.getElementById('custom-track-panel')).display,
        carX: window.app.car.x
      }))()`);

      check('document title names the app', /Race2Win Apex Pro/.test(start.title), start.title);
      check('default track loads with a racing line', start.trackId === 'solana-circuit' && start.points > 0, `${start.trackId}, ${start.points} points`);
      check('track name is shown in the page', start.trackName === 'Solana Circuit', start.trackName);
      check('stylesheet is applied', start.bodyBg === 'rgb(10, 13, 20)', start.bodyBg);
      check('canvas has a real size', start.canvasW > 100 && start.canvasH > 100, `${start.canvasW}x${start.canvasH}`);
      check('custom track panel starts hidden', start.customDisplay === 'none', start.customDisplay);

      const running = await waitFor('window.app.car.speed > 1 && window.app.car.x !== ' + JSON.stringify(start.carX), 6000);
      check('animation loop slows the car and moves it on track', running);

      const live = await evaluate(`(() => {
        const speed = window.app.car.speed;
        const c = document.getElementById('sim-canvas');
        const ctx = c.getContext('2d');
        const data = ctx.getImageData(0, 0, c.width, c.height).data;
        let painted = 0;
        const step = 4 * 32;
        for (let i = 3; i < data.length; i += step) if (data[i] > 0) painted++;
        const shown = Number(document.getElementById('ui-speed-kmh').textContent);
        const scrub = document.getElementById('ui-scrub-pct').textContent;
        const boost = document.getElementById('ui-boost-pct').textContent;
        const laps = document.getElementById('ui-current-lap').textContent;
        return { speed, painted, shown, scrub, boost, laps };
      })()`);

      check('timer panel updates from the loop', Math.abs(live.shown - Math.round(live.speed * 3.6)) <= 2, `${live.shown} km/h vs ${(live.speed * 3.6).toFixed(1)} km/h`);
      check('telemetry and lap fields are filled', /^\d+%$/.test(live.scrub) && /^\d+%$/.test(live.boost) && /^\d+\.\d{3}s$/.test(live.laps), `${live.scrub}, ${live.boost}, ${live.laps}`);
      check('canvas is painted', live.painted > 0, `${live.painted} sampled pixels`);

      const controls = await evaluate(`(() => {
        const audio = document.getElementById('btn-audio-toggle');
        audio.click();
        const audioOn = { text: audio.textContent, enabled: window.app.sound.enabled };
        audio.click();
        const audioOff = { text: audio.textContent, enabled: window.app.sound.enabled };

        const select = document.getElementById('track-select');
        select.value = 'custom';
        select.dispatchEvent(new Event('change', { bubbles: true }));
        const panel = document.getElementById('custom-track-panel');
        const panelShown = !panel.hidden && getComputedStyle(panel).display !== 'none';

        select.value = 'mirrormere';
        select.dispatchEvent(new Event('change', { bubbles: true }));
        const panelHidden = getComputedStyle(panel).display === 'none';
        const switched = { trackId: window.app.currentTrackId, name: document.getElementById('ui-track-name').textContent };

        const tab = document.querySelector('.tab-btn[data-tab="tab-track-intel"]');
        tab.click();
        const pane = document.getElementById('tab-track-intel');
        const tabShown = pane.classList.contains('active') && getComputedStyle(pane).display !== 'none';

        select.value = 'solana-circuit';
        select.dispatchEvent(new Event('change', { bubbles: true }));
        return { audioOn, audioOff, panelShown, panelHidden, switched, tabShown };
      })()`);

      check('audio button toggles the sound engine', controls.audioOn.enabled === true && controls.audioOn.text === '🔊 Audio: ON' && controls.audioOff.enabled === false && controls.audioOff.text === '🔇 Audio: OFF', `${controls.audioOn.text} / ${controls.audioOff.text}`);
      check('custom track option shows the panel', controls.panelShown);
      check('track selector loads another track and hides the panel', controls.panelHidden && controls.switched.trackId === 'mirrormere' && controls.switched.name === 'Mirrormere', `${controls.switched.trackId}, ${controls.switched.name}`);
      check('info tab switches panes', controls.tabShown);

      const interactions = await evaluate(`(async () => {
        const app = window.app;
        const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));

        const carSel = document.getElementById('car-select');
        carSel.value = 'go-kart';
        carSel.dispatchEvent(new Event('change', { bubbles: true }));
        const carChanged = {
          cls: app.currentCarClass,
          name: app.car.spec.name,
          theo: document.getElementById('ui-theoretical-lap').textContent
        };
        carSel.value = 'formula-a';
        carSel.dispatchEvent(new Event('change', { bubbles: true }));

        const manualBtn = document.querySelector('.mode-btn[data-mode="manual"]');
        const versusBtn = document.querySelector('.mode-btn[data-mode="versus"]');
        const botBtn = document.querySelector('.mode-btn[data-mode="bot"]');
        manualBtn.click();
        const manualMode = {
          mode: app.drivingMode,
          active: manualBtn.classList.contains('active'),
          botActive: botBtn.classList.contains('active')
        };
        window.dispatchEvent(new KeyboardEvent('keydown', { code: 'ArrowUp' }));
        await sleep(500);
        const manualSpeed = app.car.speed;
        window.dispatchEvent(new KeyboardEvent('keyup', { code: 'ArrowUp' }));
        const keysCleared = !app.keys.up;

        versusBtn.click();
        await sleep(500);
        const versus = {
          mode: app.drivingMode,
          ghostSpeed: app.ghostCar.speed
        };
        botBtn.click();
        await sleep(500);
        const botDrive = { mode: app.drivingMode, speed: app.car.speed };

        const cam = document.getElementById('btn-cam-toggle');
        cam.click();
        const camOverview = cam.textContent;
        cam.click();
        const camFollow = cam.textContent;

        const beforeReset = { x: app.car.x, y: app.car.y };
        document.getElementById('btn-reset').click();
        const start = app.track.points[0];
        const resetBack = Math.hypot(app.car.x - start.x, app.car.y - start.y) < 1e-6;
        const movedBeforeReset = Math.hypot(beforeReset.x - start.x, beforeReset.y - start.y) > 0.1;

        const setChk = (id, checked) => {
          const el = document.getElementById(id);
          el.checked = checked;
          el.dispatchEvent(new Event('change', { bubbles: true }));
        };
        setChk('chk-racing-line', false);
        setChk('chk-braking-zones', false);
        setChk('chk-apex-markers', false);
        const flagsOff = [app.showRacingLine, app.showBrakingZones, app.showApexMarkers];
        setChk('chk-racing-line', true);
        setChk('chk-braking-zones', true);
        setChk('chk-apex-markers', true);
        const flagsOn = [app.showRacingLine, app.showBrakingZones, app.showApexMarkers];

        const copied = [];
        Object.defineProperty(navigator, 'clipboard', {
          value: { writeText: text => { copied.push(text); return Promise.resolve(); } },
          configurable: true
        });
        const bmBtn = document.getElementById('btn-copy-bookmarklet');
        bmBtn.click();
        await sleep(20);
        const usBtn = document.getElementById('btn-copy-userscript');
        usBtn.click();
        await sleep(20);
        const bookmarklet = { text: copied[0] || '', label: bmBtn.textContent };
        const userscript = { text: copied[1] || '', label: usBtn.textContent };

        const sel = document.getElementById('track-select');
        sel.value = 'custom';
        sel.dispatchEvent(new Event('change', { bubbles: true }));
        document.getElementById('custom-track-input').value = '{"name":"Smoke Circuit","width":4,"items":[20,"R90:8",20,"L90:8",20,"R90:8",20,"L90:8"]}';
        document.getElementById('btn-load-custom').click();
        const customLoaded = {
          trackId: app.currentTrackId,
          name: document.getElementById('ui-track-name').textContent,
          error: document.getElementById('custom-track-error').textContent,
          points: app.track.points.length
        };
        sel.value = 'solana-circuit';
        sel.dispatchEvent(new Event('change', { bubbles: true }));

        document.querySelector('.tab-btn[data-tab="tab-physics-secrets"]').click();
        const physicsShown = document.getElementById('tab-physics-secrets').classList.contains('active')
          && !document.getElementById('tab-track-intel').classList.contains('active');
        document.querySelector('.tab-btn[data-tab="tab-userscript"]').click();
        const userscriptTabShown = document.getElementById('tab-userscript').classList.contains('active');

        return {
          carChanged, manualMode, manualSpeed, keysCleared, versus, botDrive,
          camOverview, camFollow, resetBack, movedBeforeReset, flagsOff, flagsOn,
          bookmarklet, userscript, customLoaded, physicsShown, userscriptTabShown
        };
      })()`);

      check('car selector changes the car class and lap target', interactions.carChanged.cls === 'go-kart' && interactions.carChanged.name === 'Go-Kart' && /^\d+\.\d{3}s$/.test(interactions.carChanged.theo), `${interactions.carChanged.name}, ${interactions.carChanged.theo}`);
      check('manual mode button switches mode and keyboard drives the car', interactions.manualMode.mode === 'manual' && interactions.manualMode.active && !interactions.manualMode.botActive && interactions.manualSpeed > 0.5 && interactions.keysCleared, `${interactions.manualMode.mode}, ${interactions.manualSpeed.toFixed(2)} m/s`);
      check('versus mode moves the ghost car', interactions.versus.mode === 'versus' && interactions.versus.ghostSpeed > 0.5, `${interactions.versus.ghostSpeed.toFixed(2)} m/s`);
      check('bot mode drives the primary car again', interactions.botDrive.mode === 'bot' && interactions.botDrive.speed > 0.5, `${interactions.botDrive.speed.toFixed(2)} m/s`);
      check('camera button toggles the label and back', interactions.camOverview === 'Camera: Full Track' && interactions.camFollow === 'Camera: Follow Car', `${interactions.camOverview} / ${interactions.camFollow}`);
      check('reset button puts the car back on the grid', interactions.movedBeforeReset && interactions.resetBack);
      check('overlay checkboxes turn the overlays off and on', interactions.flagsOff.every(v => v === false) && interactions.flagsOn.every(v => v === true));
      check('copy buttons put the bookmarklet and userscript on the clipboard', interactions.bookmarklet.text.startsWith('javascript:eval') && interactions.bookmarklet.label === 'Copied Code to Clipboard!' && interactions.userscript.text.includes('==UserScript==') && interactions.userscript.label === 'Copied to Clipboard!');
      check('custom track panel loads a track in the page', interactions.customLoaded.trackId === 'custom-circuit' && interactions.customLoaded.name === 'Smoke Circuit' && interactions.customLoaded.error === '' && interactions.customLoaded.points > 0, `${interactions.customLoaded.trackId}, ${interactions.customLoaded.points} points`);
      check('other tabs switch panes', interactions.physicsShown && interactions.userscriptTabShown);

      // Run the userscript text the page hands to the user, in this live page.
      const userscript = await evaluate(`(async () => {
        const app = window.app;
        const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
        const source = document.getElementById('userscript-code-display').value;
        const run = () => (0, eval)(source);

        run();
        const hud = document.getElementById('apex-pro-hud');
        const ids = ['apex-hud-header', 'apex-hud-speed', 'apex-hud-scrub', 'apex-hud-alert',
          'apex-opt-gascut', 'apex-opt-audio', 'apex-opt-autopilot', 'apex-btn-export-track'];
        const mounted = {
          present: !!hud,
          inBody: !!hud && document.body.contains(hud),
          idsOk: ids.every(id => !!document.getElementById(id)),
          flags: [
            document.getElementById('apex-opt-gascut').checked,
            document.getElementById('apex-opt-audio').checked,
            document.getElementById('apex-opt-autopilot').checked
          ],
          loaded: window.__APEX_PRO_LOADED__ === true
        };

        // A second run toggles the HUD instead of mounting another one.
        run();
        const hiddenOnSecond = hud.style.display === 'none';
        run();
        const shownOnThird = hud.style.display === 'block';
        const hudCount = document.querySelectorAll('#apex-pro-hud').length;

        // Hotkeys and HUD buttons work in the real DOM.
        window.dispatchEvent(new KeyboardEvent('keydown', { key: 'h' }));
        const hHides = hud.style.display === 'none';
        window.dispatchEvent(new KeyboardEvent('keydown', { key: 'H' }));
        const hShows = hud.style.display === 'block';

        document.getElementById('apex-hud-minimize').click();
        const minBody = document.getElementById('apex-hud-body').style.display;
        const minLabel = document.getElementById('apex-hud-minimize').innerText;
        document.getElementById('apex-hud-minimize').click();
        const maxBody = document.getElementById('apex-hud-body').style.display;
        const maxLabel = document.getElementById('apex-hud-minimize').innerText;

        document.getElementById('apex-hud-close').click();
        const closed = hud.style.display === 'none';
        window.dispatchEvent(new KeyboardEvent('keydown', { key: 'h' }));
        const reopened = hud.style.display === 'block';

        // Ctrl+Shift+A turns autopilot on: the loop presses throttle in the game.
        window.dispatchEvent(new KeyboardEvent('keydown', { key: 'a', ctrlKey: true, shiftKey: true }));
        const autoOn = document.getElementById('apex-opt-autopilot').checked;
        const autoAlert = document.getElementById('apex-hud-alert').innerText;
        await sleep(150);
        const autoThrottle = app.keys.up === true;
        window.dispatchEvent(new KeyboardEvent('keydown', { key: 'A', ctrlKey: true, shiftKey: true }));
        const autoOff = document.getElementById('apex-opt-autopilot').checked === false;
        const offAlert = document.getElementById('apex-hud-alert').innerText;
        await sleep(100);
        const keysReleased = app.keys.up === false;

        // The 16 ms gas-cut timer pulses a repeat ArrowUp while throttle is held.
        const pulses = [];
        window.addEventListener('keydown', e => {
          if (e.code === 'ArrowUp' && e.repeat === true) pulses.push(e);
        });
        window.dispatchEvent(new KeyboardEvent('keydown', { code: 'ArrowUp' }));
        await sleep(300);
        const pulsesWhileHeld = pulses.length;
        window.dispatchEvent(new KeyboardEvent('keyup', { code: 'ArrowUp' }));
        const pulsesAtRelease = pulses.length;
        await sleep(120);
        const pulsesAfterRelease = pulses.length - pulsesAtRelease;

        return {
          mounted, hiddenOnSecond, shownOnThird, hudCount,
          hHides, hShows, minBody, minLabel, maxBody, maxLabel, closed, reopened,
          autoOn, autoAlert, autoThrottle, autoOff, offAlert, keysReleased,
          pulsesWhileHeld, pulsesAfterRelease
        };
      })()`);

      check('userscript text from the page mounts one HUD with all controls', userscript.mounted.present && userscript.mounted.inBody && userscript.mounted.idsOk && userscript.mounted.loaded && userscript.mounted.flags[0] === true && userscript.mounted.flags[1] === true && userscript.mounted.flags[2] === false, JSON.stringify(userscript.mounted));
      check('userscript second run toggles the HUD, not mounts another', userscript.hiddenOnSecond && userscript.shownOnThird && userscript.hudCount === 1);
      check('userscript H key, minimize, close and reopen change the HUD', userscript.hHides && userscript.hShows && userscript.minBody === 'none' && userscript.minLabel === '+' && userscript.maxBody === 'block' && userscript.maxLabel === '–' && userscript.closed && userscript.reopened, `${userscript.minLabel}/${userscript.maxLabel}`);
      check('userscript Ctrl+Shift+A autopilot presses and releases throttle', userscript.autoOn && userscript.autoAlert.includes('AUTOPILOT ACTIVE') && userscript.autoThrottle && userscript.autoOff && userscript.offAlert.includes('MANUAL CONTROL') && userscript.keysReleased, `${userscript.autoAlert} / ${userscript.offAlert}`);
      check('userscript gas-cut timer pulses ArrowUp only while throttle is held', userscript.pulsesWhileHeld > 0 && userscript.pulsesAfterRelease === 0, `${userscript.pulsesWhileHeld} pulses, ${userscript.pulsesAfterRelease} after release`);
    }

    check('no page errors', pageErrors.length === 0, pageErrors.join(' | '));
  } finally {
    if (cdp) cdp.close();
    if (chrome && chrome.exitCode === null) chrome.kill('SIGKILL');
    await new Promise(resolve => server.close(resolve));
    rmSync(profileDir, { recursive: true, force: true });
  }

  const failed = checks.filter(c => !c.ok);
  console.log(`smoke: ${checks.length - failed.length} passed, ${failed.length} failed`);
  if (failed.length > 0 || checks.length === 0) process.exitCode = 1;
}

main().catch(err => {
  console.error(`smoke: ${err.message}`);
  process.exitCode = 1;
});
