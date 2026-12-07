'use strict';

const video = document.querySelector('#preview');
const statusText = document.querySelector('#status');
const button = document.querySelector('#toggle');
const hevcButton = document.querySelector('#hevc');
const compat = document.querySelector('#compat');
const stable = document.querySelector('#stable');
const viewers = '/api/viewers';
const supportsMse = Boolean(window.MediaSource || window.ManagedMediaSource);
const supportsNativeHls = Boolean(video.canPlayType('application/vnd.apple.mpegurl'));
const supportsHls = supportsMse || supportsNativeHls;
const preferNativeHls = supportsNativeHls &&
  (Boolean(window.ManagedMediaSource) || !supportsMse);
let watching = null;
let hlsLibrary = null;
stable.hidden = !supportsHls;
hevcButton.hidden = !supportsHls;

function closeReader(state) {
  clearTimeout(state.firstFrameTimer);
  if (state.reader) state.reader.close();
  if (state.hls) state.hls.destroy();
  if (state.nativeError) video.removeEventListener('error', state.nativeError);
  state.reader = null;
  state.hls = null;
  state.nativeError = null;
  video.srcObject = null;
  if (video.hasAttribute('src')) {
    video.removeAttribute('src');
    video.load();
  }
}

function watchStream(state, generation) {
  closeReader(state);
  state.generation = generation;
  const mode = state.mode;
  if (mode === 'hls' || mode === 'hevc-hls') {
    watchHls(state);
    return;
  }
  const route = mode === 'h264' ? 'whep-h264' : 'whep';
  statusText.textContent = mode === 'h264' ? '正在连接 H.264 低延迟画面' : '正在连接视频';
  state.reader = new MediaMTXWebRTCReader({
    url: new URL(`${viewers}/${state.id}/${route}`, window.location.href).href,
    onTrack: ({ streams }) => {
      if (watching === state && state.generation === generation && state.mode === mode) {
        video.srcObject = streams[0];
        video.play().catch(() => {});
      }
    },
    onError: () => {
      if (watching === state && state.generation === generation && state.mode === mode) {
        statusText.textContent = '视频连接中断，正在重连';
      }
    },
  });
  state.firstFrameTimer = setTimeout(() => {
    if (watching === state && state.mode === mode && state.compatibilityAvailable) {
      switchMode(state, mode === 'h265' ? 'h264' : 'hls');
    }
  }, mode === 'h265' ? 8000 : 7000);
}

function loadHls() {
  if (window.Hls) return Promise.resolve(window.Hls);
  if (!hlsLibrary) {
    const script = document.createElement('script');
    script.src = '/hls.min.js';
    hlsLibrary = new Promise((resolve, reject) => {
      const timeout = setTimeout(() => reject(new Error('HLS library timeout')), 20000);
      script.onload = () => {
        clearTimeout(timeout);
        resolve(window.Hls);
      };
      script.onerror = () => {
        clearTimeout(timeout);
        reject(new Error('HLS library unavailable'));
      };
      document.head.appendChild(script);
    }).catch((error) => {
      hlsLibrary = null;
      script.remove();
      throw error;
    });
  }
  return hlsLibrary;
}

async function watchHls(state) {
  const mode = state.mode;
  const hevc = mode === 'hevc-hls';
  const route = hevc ? 'hls-hevc' : 'hls';
  const url = `${viewers}/${state.id}/${route}/index.m3u8`;
  const generation = state.generation;
  const current = () => watching === state && state.mode === mode && state.generation === generation;
  statusText.textContent = hevc ? '正在缓冲 H.265 画面' : '正在缓冲 H.264 兼容画面';
  const retry = () => {
    if (!current()) return;
    if (hevc) {
      switchMode(state, 'h264');
      return;
    }
    closeReader(state);
    state.generation = null;
    state.retryAt = Date.now() + 2000;
    statusText.textContent = '兼容画面连接中断，正在重试';
  };
  if (hevc) state.firstFrameTimer = setTimeout(retry, 18000);
  const playNative = () => {
    state.nativeError = retry;
    video.addEventListener('error', retry, {once: true});
    video.src = url;
    video.play().catch(() => {});
  };
  if (hevc && preferNativeHls) {
    playNative();
    return;
  }
  let Hls;
  if (supportsMse) {
    try {
      Hls = await loadHls();
    } catch {
      if (!supportsNativeHls) {
        retry();
        return;
      }
    }
  }
  if (!current()) return;
  if (Hls && Hls.isSupported()) {
    const hls = new Hls({lowLatencyMode: false});
    state.hls = hls;
    hls.on(Hls.Events.ERROR, (_, data) => {
      if (data.fatal && state.hls === hls) retry();
    });
    hls.on(Hls.Events.MANIFEST_PARSED, () => {
      if (watching === state && state.hls === hls) video.play().catch(() => {});
    });
    hls.loadSource(url);
    hls.attachMedia(video);
  } else if (supportsNativeHls) {
    playNative();
  } else if (hevc) {
    retry();
  } else {
    statusText.textContent = '浏览器无法播放 H.264 兼容画面';
  }
}

function switchMode(state, mode) {
  state.mode = mode;
  state.retryAt = 0;
  compat.hidden = true;
  hevcButton.hidden = !supportsHls || mode === 'hevc-hls';
  if (state.generation) watchStream(state, state.generation);
}

function request(url, method) {
  const controller = new AbortController();
  const timeout = setTimeout(() => controller.abort(), 4500);
  return fetch(url, { method, signal: controller.signal }).finally(() => clearTimeout(timeout));
}

async function poll(state) {
  if (watching !== state) return;
  try {
    if (!state.id) {
      const response = await request(viewers, 'POST');
      if (!response.ok) throw new Error('open viewer');
      const { viewer } = await response.json();
      if (watching !== state) {
        fetch(`${viewers}/${viewer}`, { method: 'DELETE', keepalive: true }).catch(() => {});
        return;
      }
      state.id = viewer;
    }
    const response = await request(`${viewers}/${state.id}`, 'POST');
    if (watching !== state) return;
    if (response.status === 404) {
      state.id = '';
      state.generation = null;
      closeReader(state);
      statusText.textContent = '正在恢复观看会话';
    } else {
      if (!response.ok) throw new Error('refresh viewer');
      const { generation, compatibility } = await response.json();
      state.compatibilityAvailable = compatibility;
      compat.hidden = !compatibility || state.mode !== 'h265';
      if (watching !== state) return;
      if (!generation) {
        state.generation = null;
        closeReader(state);
        statusText.textContent = '等待设备上传视频';
      } else if (generation !== state.generation && Date.now() >= (state.retryAt || 0)) {
        watchStream(state, generation);
      }
    }
  } catch {
    if (watching === state) statusText.textContent = '正在恢复云端连接';
  } finally {
    if (watching === state) state.timer = setTimeout(() => poll(state), 750);
  }
}

function stop() {
  const state = watching;
  if (!state) return;
  watching = null;
  clearTimeout(state.timer);
  closeReader(state);
  compat.hidden = true;
  stable.hidden = !supportsHls;
  hevcButton.hidden = !supportsHls;
  if (state.id) {
    fetch(`${viewers}/${state.id}`, { method: 'DELETE', keepalive: true }).catch(() => {});
  }
  button.textContent = '开始观看';
  statusText.textContent = '待观看';
}

function begin(mode) {
  button.textContent = '结束观看';
  statusText.textContent = '正在申请观看';
  watching = { id: '', generation: null, reader: null, timer: null, mode };
  hevcButton.hidden = !supportsHls || mode === 'hevc-hls';
  poll(watching);
}

button.addEventListener('click', () => {
  if (watching) {
    stop();
  } else {
    begin('h265');
  }
});
compat.addEventListener('click', () => {
  if (watching && watching.compatibilityAvailable && watching.mode === 'h265')
    switchMode(watching, 'h264');
});
hevcButton.addEventListener('click', () => {
  if (!watching) {
    begin('hevc-hls');
  } else if (watching.mode !== 'hevc-hls') {
    switchMode(watching, 'hevc-hls');
  }
});
stable.addEventListener('click', () => {
  if (!watching) {
    begin('hls');
  } else if (watching.mode !== 'hls') {
    switchMode(watching, 'hls');
  }
  stable.hidden = true;
});
video.addEventListener('timeupdate', () => {
  if (watching && video.readyState >= 2 && video.videoWidth > 0 && video.currentTime > 0) {
    clearTimeout(watching.firstFrameTimer);
    const labels = {
      h265: '正在播放',
      h264: '正在播放（H.264 WebRTC 低延迟）',
      hls: '正在播放（H.264 HLS 兼容模式）',
      'hevc-hls': '正在播放（H.265 HLS）',
    };
    statusText.textContent = labels[watching.mode];
  }
});
window.addEventListener('pagehide', stop);
