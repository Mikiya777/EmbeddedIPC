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

const playingLabels = {
  h265: '正在播放',
  h264: '正在播放（H.264 WebRTC 低延迟）',
  hls: '正在播放（H.264 HLS 兼容模式）',
  'hevc-hls': '正在播放（H.265 HLS）',
};

function closeAttempt(state) {
  const attempt = state.attempt;
  if (!attempt) return;
  state.attempt = null;
  clearTimeout(attempt.firstFrameTimer);
  video.removeEventListener('timeupdate', attempt.onFrame);
  if (attempt.nativeError) video.removeEventListener('error', attempt.nativeError);
  if (attempt.reader) attempt.reader.close();
  if (attempt.hls) attempt.hls.destroy();
  video.srcObject = null;
  if (video.hasAttribute('src')) {
    video.removeAttribute('src');
    video.load();
  }
}

function openAttempt(state, generation) {
  closeAttempt(state);
  state.generation = generation;
  const mode = state.mode;
  const attempt = {
    current: () => watching === state && state.attempt === attempt,
    onFrame: () => {
      if (attempt.current() && video.readyState >= 2 &&
          video.videoWidth > 0 && video.currentTime > 0) {
        clearTimeout(attempt.firstFrameTimer);
        statusText.textContent = playingLabels[mode];
      }
    },
  };
  state.attempt = attempt;
  video.addEventListener('timeupdate', attempt.onFrame);
  if (mode === 'hls' || mode === 'hevc-hls') {
    watchHls(state, attempt);
    return;
  }
  watchWebRtc(state, attempt);
}

function watchWebRtc(state, attempt) {
  const mode = state.mode;
  const route = mode === 'h264' ? 'whep-h264' : 'whep';
  statusText.textContent = mode === 'h264' ? '正在连接 H.264 低延迟画面' : '正在连接视频';
  attempt.reader = new MediaMTXWebRTCReader({
    url: new URL(`${viewers}/${state.id}/${route}`, window.location.href).href,
    onTrack: ({ streams }) => {
      if (attempt.current()) {
        video.srcObject = streams[0];
        video.play().catch(() => {});
      }
    },
    onError: () => {
      if (attempt.current()) statusText.textContent = '视频连接中断，正在重连';
    },
  });
  attempt.firstFrameTimer = setTimeout(() => {
    if (attempt.current() && state.compatibilityAvailable) {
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

async function watchHls(state, attempt) {
  const mode = state.mode;
  const hevc = mode === 'hevc-hls';
  const route = hevc ? 'hls-hevc' : 'hls';
  const url = `${viewers}/${state.id}/${route}/index.m3u8`;
  statusText.textContent = hevc ? '正在缓冲 H.265 画面' : '正在缓冲 H.264 兼容画面';
  const retry = () => {
    if (!attempt.current()) return;
    if (hevc) {
      switchMode(state, 'h264');
      return;
    }
    closeAttempt(state);
    state.generation = null;
    state.retryAt = Date.now() + 2000;
    statusText.textContent = '兼容画面连接中断，正在重试';
  };
  if (hevc) attempt.firstFrameTimer = setTimeout(retry, 18000);
  const playNative = () => {
    attempt.nativeError = retry;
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
  if (!attempt.current()) return;
  if (Hls && Hls.isSupported()) {
    const hls = new Hls({lowLatencyMode: false});
    attempt.hls = hls;
    hls.on(Hls.Events.ERROR, (_, data) => {
      if (data.fatal) retry();
    });
    hls.on(Hls.Events.MANIFEST_PARSED, () => {
      if (attempt.current()) video.play().catch(() => {});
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
  if (state.generation) openAttempt(state, state.generation);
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
      closeAttempt(state);
      statusText.textContent = '正在恢复观看会话';
    } else {
      if (!response.ok) throw new Error('refresh viewer');
      const { generation, compatibility } = await response.json();
      state.compatibilityAvailable = compatibility;
      compat.hidden = !compatibility || state.mode !== 'h265';
      if (watching !== state) return;
      if (!generation) {
        state.generation = null;
        closeAttempt(state);
        statusText.textContent = '等待设备上传视频';
      } else if (generation !== state.generation && Date.now() >= (state.retryAt || 0)) {
        openAttempt(state, generation);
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
  closeAttempt(state);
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
  watching = { id: '', generation: null, attempt: null, timer: null, mode };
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
window.addEventListener('pagehide', stop);
