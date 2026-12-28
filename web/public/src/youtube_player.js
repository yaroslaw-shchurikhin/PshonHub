export const YT_STATE = {
  UNSTARTED: -1,
  ENDED: 0,
  PLAYING: 1,
  PAUSED: 2,
  BUFFERING: 3,
  CUED: 5,
};

let apiPromise = null;

export function loadYouTubeIframeApi(timeoutMs = 45000) {
  if (globalThis.YT?.Player) return Promise.resolve(globalThis.YT);
  if (apiPromise) return apiPromise;

  apiPromise = new Promise((resolve, reject) => {
    const script = document.createElement("script");
    const previous = globalThis.onYouTubeIframeAPIReady;
    const finish = () => {
      globalThis.clearTimeout(timer);
      script.onerror = null;
      if (globalThis.onYouTubeIframeAPIReady === ready) globalThis.onYouTubeIframeAPIReady = previous;
    };
    const fail = (message) => {
      finish();
      script.remove();
      apiPromise = null;
      reject(new Error(message));
    };
    const ready = () => {
      finish();
      resolve(globalThis.YT);
      if (typeof previous === "function") previous();
    };
    const timer = globalThis.setTimeout(() => fail("Не удалось загрузить YouTube IFrame API (таймаут)."), timeoutMs);
    globalThis.onYouTubeIframeAPIReady = ready;
    script.src = "https://www.youtube.com/iframe_api";
    script.async = true;
    script.onerror = () => fail("Не удалось загрузить скрипт YouTube IFrame API.");
    document.head.append(script);
  });
  return apiPromise;
}

export async function createYouTubeAdapter(hostEl, { isCurrent = () => true, videoId, startSec = 0, autoplay = false, volume = 100, muted = false, onReady, onStateChange, onError, onPlaybackRateChange }) {
  if (typeof globalThis.__PH_TEST_PLAYER_FACTORY__ === "function") {
    return globalThis.__PH_TEST_PLAYER_FACTORY__(hostEl, {
      videoId,
      startSec,
      autoplay,
      volume,
      muted,
      onReady,
      onStateChange,
      onError,
      onPlaybackRateChange,
    });
  }

  const YT = await loadYouTubeIframeApi();
  if (!isCurrent()) return null;
  const mount = document.createElement("div");
  mount.style.width = "100%";
  mount.style.height = "100%";
  hostEl.replaceChildren(mount);

  let player = null;
  let readyFired = false;

  await new Promise((resolve, reject) => {
    const readyTimer = globalThis.setTimeout(() => {
      reject(new Error("Плеер YouTube не ответил вовремя."));
      try {
        player?.destroy?.();
      } catch {
        if (isCurrent()) hostEl.replaceChildren();
      }
    }, 45000);

    player = new YT.Player(mount, {
      width: "100%",
      height: "100%",
      videoId,
      playerVars: {
        autoplay: autoplay ? 1 : 0,
        controls: 1,
        enablejsapi: 1,
        playsinline: 1,
        rel: 0,
        modestbranding: 1,
        start: Math.max(0, Math.floor(startSec)),
        origin: window.location.origin,
      },
      events: {
        onReady: () => {
          globalThis.clearTimeout(readyTimer);
          readyFired = true;
          try {
            player.setVolume(volume);
            if (muted) player.mute();
            else player.unMute();
            if (!autoplay) player.pauseVideo();
          } catch {
            // ignore
          }
          onReady?.();
          resolve();
        },
        onStateChange: (ev) => {
          if (readyFired) onStateChange?.(ev.data);
        },
        onError: (ev) => {
          if (!readyFired) {
            globalThis.clearTimeout(readyTimer);
            readyFired = true;
            resolve();
          }
          onError?.(ev.data);
        },
        onPlaybackRateChange: (ev) => {
          onPlaybackRateChange?.(ev.data);
        },
      },
    });
  });

  return {
    load(nextId, nextStart = 0, nextAutoplay = false) {
      if (nextAutoplay) {
        player.loadVideoById({ videoId: nextId, startSeconds: Math.max(0, nextStart) });
      } else {
        player.cueVideoById({ videoId: nextId, startSeconds: Math.max(0, nextStart) });
      }
    },
    play() {
      player.playVideo();
    },
    pause() {
      player.pauseVideo();
    },
    seekTo(sec) {
      player.seekTo(Math.max(0, sec), true);
    },
    setPlaybackRate(rate) {
      player.setPlaybackRate(rate);
    },
    getAvailablePlaybackRates() {
      return player.getAvailablePlaybackRates?.() || [1];
    },
    getCurrentTime() {
      return Number(player.getCurrentTime?.() || 0);
    },
    getDuration() {
      return Number(player.getDuration?.() || 0);
    },
    getPlayerState() {
      return Number(player.getPlayerState?.() ?? YT_STATE.UNSTARTED);
    },
    getVideoData() {
      return player.getVideoData?.() || {};
    },
    setVolume(v) {
      player.setVolume?.(v);
    },
    getVolume() {
      return Number(player.getVolume?.() ?? 100);
    },
    mute() {
      player.mute?.();
    },
    unMute() {
      player.unMute?.();
    },
    isMuted() {
      return Boolean(player.isMuted?.());
    },
    destroy() {
      try {
        player.destroy?.();
      } catch {
        // ignore
      }
      if (isCurrent()) hostEl.replaceChildren();
    },
  };
}
