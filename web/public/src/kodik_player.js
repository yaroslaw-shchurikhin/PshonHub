import { episodeChoices, episodeLink } from "./episodes.js";
import { YT_STATE as STATE } from "./youtube_player.js";

export async function resolveEpisode(link, author, signal) {
  if (!link.anime) return link;
  const catalog = await episodeChoices(link, link.episode, signal);
  const choice = catalog.voices.find(v => v.name === author) || catalog.voices[0];
  const direct = episodeLink(choice?.locator);
  if (!direct || direct.anime) throw new Error("Для серии не найден плеер Kodik.");
  return direct;
}

export function createKodikPlayer(host, link, { volume, muted, onReady, onStateChange, onSeek, onAdvertEnd, onError }) {
  const url = new URL(link.locator);
  url.searchParams.set("translations", "false");
  const frame = document.createElement("iframe");
  frame.title = "Kodik";
  frame.allow = "autoplay; fullscreen; encrypted-media; picture-in-picture";
  frame.src = url.href;
  let state = STATE.UNSTARTED;
  let position = 0;
  let duration = 0;
  let ready = false;
  let disposed = false;
  let afterAd;

  function send(method, params = {}) {
    if (disposed) return;
    frame.contentWindow?.postMessage({ key: "kodik_player_api", value: { method, ...params } }, url.origin);
  }
  function applySound() {
    send("volume", { volume: volume / 100 });
    send(muted ? "mute" : "unmute");
  }
  function start() {
    if (ready) return;
    ready = true;
    clearTimeout(deadline);
    applySound();
    onReady();
  }
  function receive(event) {
    if (disposed || event.source !== frame.contentWindow || event.origin !== url.origin) return;
    const key = event.data?.key;
    const value = event.data?.value?.time ?? event.data?.value;
    const valid = Number.isFinite(value) && value >= 0 && value <= 604800;
    switch (key) {
      case "kodik_player_duration_update":
        if (valid && value > 0) duration = value;
        return;
      case "kodik_player_advert_ended":
        clearTimeout(afterAd);
        onAdvertEnd();
        afterAd = setTimeout(() => {
          if (ready && !disposed) onAdvertEnd();
        }, 350);
        return;
      case "kodik_player_video_started":
        if (ready) return;
        state = STATE.PLAYING;
        return start();
      case "kodik_player_play":
        state = STATE.PLAYING;
        if (!ready) return start();
        break;
      case "kodik_player_pause":
        if (!ready) return;
        state = STATE.PAUSED;
        break;
      case "kodik_player_seek":
        if (ready && valid) {
          position = value;
          onSeek(value);
        }
        return;
      case "kodik_player_time":
      case "kodik_player_time_update":
        if (!valid) return;
        position = value;
        if (!ready && value > 0) {
          state = STATE.PLAYING;
          start();
        }
        return;
      case "kodik_player_video_ended":
        if (!ready || state === STATE.ENDED) return;
        state = STATE.ENDED;
        break;
      default:
        return;
    }
    onStateChange(state);
  }
  function destroy() {
    disposed = true;
    clearTimeout(deadline);
    clearInterval(poll);
    clearTimeout(afterAd);
    window.removeEventListener("message", receive);
    frame.onload = frame.onerror = null;
    frame.remove();
  }
  function fail() {
    if (disposed) return;
    destroy();
    onError("Kodik не начал воспроизведение. Проверьте доступность серии и разрешение на встраивание.");
  }
  const deadline = setTimeout(fail, 120000);
  const poll = setInterval(() => {
    if (ready && state === STATE.PLAYING) send("get_time");
  }, 400);
  window.addEventListener("message", receive);
  frame.onload = () => { if (!ready) send("play"); };
  frame.onerror = fail;
  host.replaceChildren(frame);
  return {
    destroy,
    getPlayerState: () => state,
    getCurrentTime: () => position,
    getDuration: () => duration,
    play: () => send("play"),
    pause: () => send("pause"),
    seekTo(seconds) {
      position = seconds;
      send("seek", { seconds });
    },
    setVolume(v) { volume = v; applySound(); },
    mute() { muted = true; send("mute"); },
    unMute() { muted = false; applySound(); },
    setPlaybackRate(speed) { send("speed", { speed }); },
  };
}
