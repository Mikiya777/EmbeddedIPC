'use strict';

const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const { test } = require('node:test');

const source = fs.readFileSync(path.join(__dirname, '../scripts/public_preview/preview.js'), 'utf8');
const flush = () => new Promise(resolve => setImmediate(resolve));

function element() {
  const listeners = new Map();
  return {
    addEventListener(name, callback) { listeners.set(name, callback); },
    removeEventListener(name, callback) {
      if (listeners.get(name) === callback) listeners.delete(name);
    },
    emit(name) { listeners.get(name)?.(); },
    hasAttribute() { return false; },
    play: async () => {},
  };
}

function page() {
  const elements = Object.fromEntries(
    ['preview', 'status', 'toggle', 'hevc', 'compat', 'stable'].map(id => [id, element()]));
  const timers = new Map();
  const hls = [];
  const rtc = [];
  let library;
  let nextTimer = 0;
  const window = { ...element(), MediaSource: {}, location: { href: 'https://preview.example/' } };
  const context = vm.createContext({
    AbortController, URL, window,
    document: {
      querySelector: selector => elements[selector.slice(1)],
      createElement: () => ({}),
      head: { appendChild(script) { library = script; } },
    },
    fetch: async url => ({
      ok: true,
      json: async () => url === '/api/viewers'
        ? { viewer: 'test-viewer' } : { generation: 'same-source', compatibility: true },
    }),
    setTimeout(callback, delay) {
      timers.set(++nextTimer, { callback, delay });
      return nextTimer;
    },
    clearTimeout(id) { timers.delete(id); },
    MediaMTXWebRTCReader: class {
      constructor(options) { this.options = options; rtc.push(this); }
      close() { this.closed = true; }
    },
  });
  elements.preview.canPlayType = () => '';
  vm.runInContext(source, context);
  return {
    elements, rtc, hls, window,
    runTimer(delay) {
      const entry = [...timers].find(([, timer]) => timer.delay === delay);
      if (!entry) return false;
      timers.delete(entry[0]);
      entry[1].callback();
      return true;
    },
    loadLibrary() {
      window.Hls = class {
        static isSupported() { return true; }
        static Events = { ERROR: 'error', MANIFEST_PARSED: 'manifest' };
        constructor() { hls.push(this); }
        loadSource(url) { this.url = url; }
        on() {}
        attachMedia() {}
        destroy() { this.destroyed = true; }
      };
      library.onload();
    },
  };
}

test('A → B → A while loading HLS creates only the current player', async () => {
  const browser = page();
  browser.elements.hevc.emit('click');
  await flush();
  browser.elements.stable.emit('click');
  browser.elements.hevc.emit('click');
  browser.loadLibrary();
  await flush();
  assert.equal(browser.hls.length, 1);
  assert.match(browser.hls[0].url, /\/hls-hevc\//);
  browser.elements.toggle.emit('click');
  assert.equal(browser.hls[0].destroyed, true);
});

test('first-frame timeout falls back to H.264 and a frame cancels fallback', async () => {
  const browser = page();
  browser.elements.toggle.emit('click');
  await flush();
  assert.match(browser.rtc[0].options.url, /\/whep$/);
  assert.equal(browser.runTimer(8000), true);
  assert.equal(browser.rtc[0].closed, true);
  assert.match(browser.rtc[1].options.url, /\/whep-h264$/);
  const video = browser.elements.preview;
  browser.rtc[0].options.onTrack({ streams: ['expired'] });
  assert.equal(video.srcObject, null);
  browser.rtc[1].options.onTrack({ streams: ['compatibility'] });
  assert.equal(video.srcObject, 'compatibility');
  Object.assign(video, { readyState: 2, videoWidth: 640, currentTime: 0.1 });
  video.emit('timeupdate');
  assert.equal(browser.runTimer(7000), false);
  assert.match(browser.elements.status.textContent, /H\.264 WebRTC/);
  browser.window.emit('pagehide');
  assert.equal(browser.rtc[1].closed, true);
});

test('closing during library load prevents late attachment', async () => {
  const browser = page();
  browser.elements.hevc.emit('click');
  await flush();
  browser.elements.toggle.emit('click');
  browser.loadLibrary();
  await flush();
  assert.equal(browser.hls.length, 0);
});
