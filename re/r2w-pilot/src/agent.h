// The page agent injected at document start, before any app script runs.
//
// The bundle is minified and its internal names change between deploys, so the
// agent does not rely on any of them: it walks the React fiber tree (React
// exposes fibers on DOM nodes as __reactFiber$<hash> / __reactContainer$<hash>)
// and scores the objects it finds by structure — physics/cars/track/road/scene —
// then reports the best candidates with their shape. That is the discovery step;
// once the live object graph is known, the mapper pins the exact path.
//
// The practice page is React and exposes the game through that fiber tree. The
// full game (/game, i.e. Race Mode) is Phaser and has no fiber tree at all; its
// scene is found from the native side instead (main.cpp: findPhaserScene) and
// handed back to __r2wDumpSession below.
#pragma once

namespace r2w {

// Reads the live session hanging off one scene/system object. Kept outside the
// agent IIFE so both callers share it: the fiber walk for practice, and the
// heap query for Race Mode, which calls it on a Phaser scene.
inline constexpr const char* kDumpJs = R"R2WJS(
function __r2wDumpSession(sys) {
  if (!sys) return { ok: false, error: 'no live scene' };
  // Practice hands out a system object whose `practice` owns the session; the
  // Race Mode Phaser scene carries that same session directly as `session`.
  const practice = sys.practice || null;
  const session = (practice && practice.session) || sys.session;
  const g = session && session.track && session.track.geometry;
  if (!g) return { ok: false, error: 'scene has no track geometry yet' };
  const arr = (a) => (a ? Array.from(a) : []);
  const s = g.samples;
  const def = (practice && practice.def) || session.def || {};
  let phys = null;
  try {
    // Practice wraps the solver loop in session.physics.inner; a Race Mode
    // session holds that same loop object directly.
    const inner = (session.physics && session.physics.inner) || session.physics;
    if (inner && (inner.cars || inner.internal)) {
      phys = {
        lapLength: inner.lapLength,
        cond: inner.cond,
        cars: (inner.cars || []).map((c) => ({
          index: c.index, x: c.x, y: c.y, heading: c.heading, speed: c.speed,
          surface: c.surface, tyre: c.tyre, boost: c.boost,
        })),
        // internal[i].spec is the resolved car (class constants x setup stats),
        // which is what the physics loop integrates. Only the fields the plan
        // consumes are sent; dirtGrip lives on internal[i], not on spec.
        spec: (() => {
          const it = inner.internal && inner.internal[0];
          const s = it && it.spec;
          if (!s) return null;
          return {
            classId: s.classId, topSpeed: s.topSpeed, launchAccel: s.launchAccel,
            accelFadeStart: s.accelFadeStart, brakeDecel: s.brakeDecel,
            maxSteerRate: s.maxSteerRate, latGrip: s.latGrip,
            boostDuration: s.boostDuration, dirtGrip: it.dirtGrip,
          };
        })(),
      };
    }
  } catch (e) { phys = null; }
  return {
    ok: true,
    href: location.href,
    trackId: g.id,
    trackType: g.type,
    length: g.length,
    samples: {
      count: s.count, spacing: s.spacing,
      x: arr(s.x), y: arr(s.y), halfL: arr(s.halfL), halfR: arr(s.halfR),
      curvature: arr(s.curvature),
    },
    racingLine: g.racingLine
      ? { count: g.racingLine.count, spacing: g.racingLine.spacing, offset: arr(g.racingLine.offset) }
      : null,
    def: { type: def.type, width: def.width, roadSurface: def.roadSurface, groundSurface: def.groundSurface },
    conditions: session.conditions || null,
    config: (session.setup && session.setup.config) || null,
    physics: phys,
  };
}
)R2WJS";

inline constexpr const char* kAgentJs = R"R2WJS(
(() => {
  if (window.__r2w && window.__r2w.version >= 5) return;
  const MAX_FIBERS = 40000;

  // Page-side errors are the only signal when a screen refuses to advance.
  const errors = [];
  const note = (s) => { if (errors.length < 40) errors.push(String(s).slice(0, 400)); };
  try {
    addEventListener('error', (e) => {
      const t = e.target;
      const res = t && t !== window && (t.currentSrc || t.src || t.href);
      note((e.message || 'error') + (res ? ' res ' + res : '') + ' @' + (e.filename || '') + ':' + (e.lineno || 0));
    }, true);
    // Vite's lazy-import helper fires this when a chunk preload fails; the app
    // then rejects quietly, so this is the only trace of a stalled race boot.
    addEventListener('vite:preloadError', (e) => {
      const p = e.payload;
      note('preloadError: ' + String((p && (p.message || p)) || p));
    });
    addEventListener('securitypolicyviolation', (e) => {
      note('csp: ' + e.violatedDirective + ' ' + (e.blockedURI || ''));
    });
    addEventListener('unhandledrejection', (e) => {
      const r = e.reason;
      note('rejection: ' + String((r && (r.stack || r.message)) || r));
    });
    const origError = console.error;
    console.error = function () {
      try { note('console.error: ' + Array.prototype.map.call(arguments, (a) => String((a && a.message) || a)).join(' ')); } catch (e) {}
      return origError.apply(console, arguments);
    };
  } catch (e) {}

  function fiberRoots() {
    const out = [];
    const seen = new Set();
    const els = [document.getElementById('root'), document.body, document.documentElement].filter(Boolean);
    for (const el of els) {
      for (const k in el) {
        if (k.indexOf('__reactContainer$') === 0 || k.indexOf('__reactFiber$') === 0) {
          const f = el[k];
          if (f && !seen.has(f)) { seen.add(f); out.push(f); }
        }
      }
    }
    return out;
  }

  function compName(f) {
    const t = f && (f.type || f.elementType);
    if (typeof t === 'string') return t;
    if (typeof t === 'function') return t.displayName || t.name || 'anon';
    if (t && typeof t === 'object') {
      return t.displayName || t.name || (t.render && (t.render.displayName || t.render.name)) || 'object';
    }
    return '';
  }

  function pathOf(f) {
    const names = [];
    let g = f;
    for (let i = 0; i < 12 && g; i++) {
      const n = compName(g);
      if (n) names.push(n);
      g = g.return;
    }
    return names;
  }

  function walk(root) {
    const out = [];
    const stack = [root];
    while (stack.length && out.length < MAX_FIBERS) {
      const f = stack.pop();
      out.push(f);
      if (f.sibling) stack.push(f.sibling);
      if (f.child) stack.push(f.child);
    }
    return out;
  }

  function hookValues(f) {
    const out = [];
    let h = f.memoizedState;
    let guard = 0;
    while (h && typeof h === 'object' && guard++ < 80) {
      if ('memoizedState' in h) { out.push(h.memoizedState); h = h.next; }
      else break;
    }
    return out;
  }

  function scoreObj(o) {
    if (!o || typeof o !== 'object') return -1;
    let s = 0;
    const has = (k) => { try { return k in o; } catch (e) { return false; } };
    if (has('physics')) s += 6;
    if (has('cars') && Array.isArray(o.cars)) s += 5;
    if (has('track')) s += 4;
    if (has('road')) s += 3;
    if (has('session')) s += 2;
    if (has('lap') || has('timing') || has('timer')) s += 2;
    if (o.isScene === true) s += 8;
    if (o.isWebGLRenderer || o.isRenderer) s += 4;
    if (has('camera') && has('renderer')) s += 2;
    return s;
  }

  function collect() {
    const out = [];
    const seen = new Set();
    const add = (obj, src, f, depth) => {
      if (!obj || typeof obj !== 'object' || seen.has(obj)) return;
      const s = scoreObj(obj);
      if (s < 2) return;
      seen.add(obj);
      let keys = [];
      try { keys = Object.keys(obj).slice(0, 40); } catch (e) {}
      out.push({ score: s, source: src, depth, path: pathOf(f), keys, obj });
    };
    for (const root of fiberRoots()) {
      for (const f of walk(root)) {
        if (f.memoizedProps && typeof f.memoizedProps === 'object') {
          add(f.memoizedProps, 'props', f, 0);
          for (const k of ['practice', 'session', 'game', 'world', 'scene', 'track', 'race', 'view', 'engine']) {
            let v; try { v = f.memoizedProps[k]; } catch (e) { v = undefined; }
            if (v && typeof v === 'object') add(v, 'props.' + k, f, 1);
          }
        }
        for (const [i, v] of hookValues(f).entries()) {
          if (!v || typeof v !== 'object') continue;
          add(v, 'hook' + i, f, 0);
          let state = v;
          if (v.state && typeof v.state === 'object') add(v.state, 'hook' + i + '.state', f, 1);
          if (v.current && typeof v.current === 'object') add(v.current, 'hook' + i + '.ref', f, 1);
          if (v.practice && typeof v.practice === 'object') add(v.practice, 'hook' + i + '.practice', f, 1);
        }
        if (f.stateNode && typeof f.stateNode === 'object' && !f.stateNode.nodeType) {
          if (f.stateNode.state && typeof f.stateNode.state === 'object') {
            add(f.stateNode.state, 'classState', f, 0);
          }
        }
      }
    }
    out.sort((a, b) => b.score - a.score);
    return out.slice(0, 12);
  }

  function summarize(o, depth, seen) {
    const out = {};
    if (!o || typeof o !== 'object') return out;
    let keys = [];
    try { keys = Object.keys(o).slice(0, 28); } catch (e) { return out; }
    for (const k of keys) {
      let v;
      try { v = o[k]; } catch (e) { out[k] = '<throws>'; continue; }
      if (v === null || typeof v === 'number' || typeof v === 'boolean') out[k] = v;
      else if (typeof v === 'string') out[k] = v.slice(0, 100);
      else if (Array.isArray(v)) {
        out[k] = { array: v.length };
        if (v.length) {
          const f = v[0];
          if (f && typeof f === 'object') out[k].firstKeys = Object.keys(f).slice(0, 20);
          else if (typeof f === 'number' || typeof f === 'string') out[k].first = f;
        }
      } else if (typeof v === 'object') {
        if (v.isScene === true) out[k] = { scene: true, children: (v.children || []).length, keys: Object.keys(v).slice(0, 20) };
        else if (depth > 0 && !seen.has(v)) { seen.add(v); out[k] = summarize(v, depth - 1, seen); }
        else out[k] = { keys: Object.keys(v).slice(0, 20) };
      } else out[k] = typeof v;
    }
    return out;
  }

  function probe() {
    const cands = collect();
    const canvases = [...document.querySelectorAll('canvas')].map((c) => ({
      w: c.width, h: c.height, cw: c.clientWidth, ch: c.clientHeight,
      webgl: !!(c.getContext('webgl2') || c.getContext('webgl')),
    }));
    const globals = [];
    for (const k of Object.keys(window)) {
      if (!/game|scene|track|race|physics|practice|engine|session/i.test(k)) continue;
      let v; try { v = window[k]; } catch (e) { continue; }
      if (v && typeof v === 'object') globals.push({ name: k, keys: Object.keys(v).slice(0, 20) });
    }
    return {
      href: location.href,
      title: document.title,
      readyState: document.readyState,
      canvases,
      fiberRoots: fiberRoots().length,
      globals,
      candidates: cands.map((c) => ({
        score: c.score, source: c.source, depth: c.depth, path: c.path, keys: c.keys,
        summary: summarize(c.obj, 2, new Set([c.obj])),
      })),
    };
  }

  // The game draws its cards as images and divs, so a click may have to be
  // addressed by its accessible name rather than its text.
  function matchEl(pattern) {
    const rx = new RegExp(pattern, 'i');
    const els = [...document.querySelectorAll('button,a,[role="button"],[data-testid],[aria-label]')];
    for (const el of els) {
      const labels = [
        (el.innerText || el.textContent || '').trim(),
        el.getAttribute('aria-label') || '',
        el.getAttribute('data-testid') || '',
      ];
      for (const t of labels) {
        if (t && t.length < 80 && rx.test(t)) return { el, label: t };
      }
    }
    return null;
  }

  function hit(pattern) {
    const m = matchEl(pattern);
    if (!m) return null;
    // A real mouse click only lands inside the viewport, and the game's cards
    // and primary buttons are often below the fold.
    try { m.el.scrollIntoView({ block: 'center', inline: 'center' }); } catch (e) {}
    const r = m.el.getBoundingClientRect();
    return {
      x: Math.round(r.x + r.width / 2), y: Math.round(r.y + r.height / 2),
      label: m.label.slice(0, 60),
      disabled: !!m.el.disabled || m.el.getAttribute('aria-disabled') === 'true',
    };
  }

  function clickText(pattern) {
    const m = matchEl(pattern);
    if (!m) return null;
    m.el.click();
    return m.label;
  }

  // Every visibly interactive element, with where it is on screen, so a screen
  // that offers no readable text can still be driven.
  function ui() {
    const out = [];
    const seen = new Set();
    const push = (el) => {
      if (!el || seen.has(el) || out.length >= 120) return;
      seen.add(el);
      const r = el.getBoundingClientRect();
      if (r.width < 2 || r.height < 2) return;
      const text = (el.innerText || el.textContent || '').trim().replace(/\s+/g, ' ');
      out.push({
        tag: el.tagName.toLowerCase(),
        testid: el.getAttribute('data-testid') || '',
        aria: el.getAttribute('aria-label') || '',
        text: text.slice(0, 70),
        x: Math.round(r.x), y: Math.round(r.y), w: Math.round(r.width), h: Math.round(r.height),
      });
    };
    for (const el of document.querySelectorAll('button,a,[role="button"],[data-testid],canvas,input,select')) push(el);
    for (const el of document.querySelectorAll('div,span,li,img')) {
      if (getComputedStyle(el).cursor === 'pointer') push(el);
    }
    return out;
  }

  function texts() {
    const out = [];
    for (const el of document.querySelectorAll('button,a,[role="button"],h1,h2,h3')) {
      const t = (el.innerText || el.textContent || '').trim();
      if (t && t.length < 80 && out.indexOf(t) < 0) out.push(t);
    }
    return out.slice(0, 80);
  }

  // Locate the live game system by structure: the object that owns the
  // practice session, whose track exposes the compiled geometry.
  function findSystem() {
    const roots = fiberRoots();
    const stack = roots.slice();
    const seen = new Set();
    let found = null;
    const test = (v) => {
      if (!v || typeof v !== 'object') return;
      const p = v.practice;
      if (p && p.session && p.session.track && p.session.track.geometry) found = v;
    };
    while (stack.length && !found) {
      const f = stack.pop();
      if (!f || seen.has(f)) continue;
      seen.add(f);
      if (f.sibling) stack.push(f.sibling);
      if (f.child) stack.push(f.child);
      if (f.memoizedProps && typeof f.memoizedProps === 'object') test(f.memoizedProps);
      let h = f.memoizedState;
      let guard = 0;
      while (h && typeof h === 'object' && guard++ < 120) {
        test(h.memoizedState);
        const cur = h.memoizedState && h.memoizedState.current;
        if (cur) test(cur);
        h = h.next;
      }
      if (f.stateNode && typeof f.stateNode === 'object' && !f.stateNode.nodeType) test(f.stateNode.state);
    }
    return found;
  }

  // The compiled track plus the state the solver needs, in one payload.
  function mapDump() {
    const sys = findSystem();
    if (!sys) return { ok: false, error: 'no practice session in the fiber tree' };
    return __r2wDumpSession(sys);
  }

  window.__r2w = {
    version: 5, probe, clickText, hit, texts, ui, findSystem, mapDump, ping: () => 'pong',
    errors: () => errors.slice(),
  };
  try { if (typeof r2wPost === 'function') r2wPost(JSON.stringify({ t: 'agent-ready', href: location.href })); } catch (e) {}
})();
)R2WJS";

}  // namespace r2w
