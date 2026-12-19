// Minimal DOM and Web Audio stubs for running the root browser modules under
// Node. The harness only implements the surface those modules use: elements
// looked up by id, a no-op 2D canvas context, event listeners, animation frame
// callbacks and enough of AudioContext to construct the sound engine.

function makeContext() {
  const target = {};
  return new Proxy(target, {
    get(obj, prop) {
      if (prop in obj) return obj[prop];
      return () => {};
    },
    set(obj, prop, value) {
      obj[prop] = value;
      return true;
    }
  });
}

export class FakeElement {
  constructor(id = '', tagName = 'div') {
    this.id = id;
    this.tagName = tagName.toUpperCase();
    this.style = {};
    this.dataset = {};
    this.innerText = '';
    this.value = '';
    this.href = '';
    this.checked = false;
    this.width = 800;
    this.height = 600;
    this.parentElement = null;
    this.listeners = new Map();
    this._classes = new Set();
    this.classList = {
      add: (...names) => names.forEach(name => this._classes.add(name)),
      remove: (...names) => names.forEach(name => this._classes.delete(name)),
      contains: name => this._classes.has(name),
      toggle: name => (this._classes.has(name) ? (this._classes.delete(name), false) : (this._classes.add(name), true))
    };
    this._ctx = null;
  }

  get clientWidth() {
    return this.width;
  }

  get clientHeight() {
    return this.height;
  }

  getContext() {
    if (!this._ctx) this._ctx = makeContext();
    return this._ctx;
  }

  addEventListener(type, fn) {
    if (!this.listeners.has(type)) this.listeners.set(type, []);
    this.listeners.get(type).push(fn);
  }

  dispatch(type, event = {}) {
    for (const fn of this.listeners.get(type) || []) {
      fn({ target: this, currentTarget: this, preventDefault() {}, ...event });
    }
  }

  getBoundingClientRect() {
    return {
      left: 0,
      top: 0,
      width: this.clientWidth,
      height: this.clientHeight,
      right: this.clientWidth,
      bottom: this.clientHeight
    };
  }
}

class FakeParam {
  constructor(value = 0) {
    this.value = value;
  }
  setValueAtTime(value) {
    this.value = value;
    return this;
  }
  exponentialRampToValueAtTime(value) {
    this.value = value;
    return this;
  }
}

class FakeAudioNode {
  constructor() {
    this.frequency = new FakeParam();
    this.gain = new FakeParam();
    this.Q = new FakeParam();
    this.type = '';
    this.buffer = null;
    this.loop = false;
  }
  connect() {}
  start() {}
  stop() {}
}

export class FakeAudioContext {
  constructor() {
    this.currentTime = 0;
    this.sampleRate = 44100;
    this.destination = {};
    this.state = 'running';
  }
  createGain() {
    const node = new FakeAudioNode();
    node.gain = new FakeParam(1);
    return node;
  }
  createOscillator() {
    const node = new FakeAudioNode();
    node.frequency = new FakeParam(440);
    return node;
  }
  createBiquadFilter() {
    const node = new FakeAudioNode();
    node.frequency = new FakeParam(350);
    node.Q = new FakeParam(1);
    return node;
  }
  createBuffer(channels, length, sampleRate) {
    return {
      length,
      sampleRate,
      numberOfChannels: channels,
      getChannelData: () => new Float32Array(length)
    };
  }
  createBufferSource() {
    return new FakeAudioNode();
  }
  resume() {
    this.state = 'running';
  }
}

export function installDom() {
  const elements = new Map();
  const windowListeners = new Map();
  const frames = [];

  // Persistent nodes that querySelectorAll returns, so handlers bound at startup
  // and state toggled through those nodes survive across lookups.
  const modeBtns = ['bot', 'manual', 'versus'].map(mode => {
    const btn = new FakeElement(`mode-${mode}`, 'button');
    btn.dataset.mode = mode;
    return btn;
  });
  const tabIds = ['tab-userscript', 'tab-track-intel', 'tab-physics-secrets'];
  const tabBtns = tabIds.map(id => {
    const btn = new FakeElement(`tab-btn-${id}`, 'button');
    btn.dataset.tab = id;
    return btn;
  });
  const tabPanes = tabIds.map(id => new FakeElement(id, 'div'));
  for (const pane of tabPanes) elements.set(pane.id, pane);

  const document = {
    getElementById(id) {
      if (!elements.has(id)) {
        const isCanvas = id.endsWith('-canvas');
        const element = new FakeElement(id, isCanvas ? 'canvas' : 'div');
        if (id === 'sim-canvas') {
          const parent = new FakeElement('sim-canvas-parent', 'div');
          parent.width = 960;
          parent.height = 640;
          element.parentElement = parent;
        }
        elements.set(id, element);
      }
      return elements.get(id);
    },
    querySelectorAll(selector) {
      if (selector === '.mode-btn') return modeBtns;
      if (selector === '.tab-btn') return tabBtns;
      if (selector === '.tab-pane') return tabPanes;
      return [];
    },
    createElement(tagName) {
      return new FakeElement('', tagName);
    }
  };

  const window = {
    devicePixelRatio: 1,
    AudioContext: FakeAudioContext,
    webkitAudioContext: FakeAudioContext,
    addEventListener(type, fn) {
      if (!windowListeners.has(type)) windowListeners.set(type, []);
      windowListeners.get(type).push(fn);
    },
    fire(type, event = {}) {
      for (const fn of windowListeners.get(type) || []) {
        fn({ preventDefault() {}, ...event });
      }
    }
  };

  const clipboard = {
    text: null,
    writeText(text) {
      clipboard.text = text;
      return Promise.resolve();
    }
  };
  try {
    Object.defineProperty(globalThis.navigator, 'clipboard', {
      value: clipboard,
      configurable: true
    });
  } catch {
    Object.defineProperty(globalThis, 'navigator', {
      value: { clipboard },
      configurable: true
    });
  }

  const requestAnimationFrame = fn => {
    frames.push(fn);
    return frames.length;
  };

  globalThis.window = window;
  globalThis.document = document;
  globalThis.requestAnimationFrame = requestAnimationFrame;
  globalThis.cancelAnimationFrame = () => {};

  return {
    window,
    document,
    elements,
    frames,
    modeBtns,
    tabBtns,
    tabPanes,
    clipboard,
    element: id => document.getElementById(id),
    fireDomReady() {
      for (const fn of windowListeners.get('DOMContentLoaded') || []) fn();
    }
  };
}
