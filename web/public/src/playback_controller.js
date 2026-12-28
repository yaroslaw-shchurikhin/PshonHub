import { episodeForItem } from "./episodes.js";
import { createKodikPlayer, resolveEpisode } from "./kodik_player.js";
import { createChannelPlayer } from "./channel_player.js";
import { ScreenPlayer, screenId } from "./screen_player.js";
import { DriftController } from "./drift_controller.js";
import { channelForItem, youtubeVideoIdForItem } from "./media_input.js";
import { formatYouTubeError } from "./protocol.js";
import { canControl, canEditQueue, getCurrentItem, getSelfMember, serverSupports } from "./room_state.js";
import { YT_STATE, createYouTubeAdapter } from "./youtube_player.js";

const PROGRAMMATIC_WINDOW_MS = 1500;
const BUFFERING_DEBOUNCE_MS = 700;
const STATUS_INTERVAL_MS = 1000;
const SEEK_JUMP_THRESHOLD_SEC = 2.5;
const SEEK_EXPECTED_DIFF_SEC = 2.0;

export class PlaybackController {
  constructor({
    client,
    createPlayer = createYouTubeAdapter,
    timers = globalThis,
    now = () => Date.now(),
    local = null,
    onViewChange = () => {},
    onToast = () => {},
  }) {
    this.client = client;
    this.createPlayer = createPlayer;
    this.timers = timers;
    this.now = now;
    this.local = local;
    this.onViewChange = onViewChange;
    this.onToast = onToast;

    this.drift = new DriftController();
    this.hostEl = null;
    this.player = null;
    this.playerToken = 0;

    this.activated = false;
    this.volume = this.readSavedVolume();
    this.muted = false;

    this.currentItemId = "";
    this.currentVideoId = "";
    this.lastReloadSerial = 0;
    this.lastPlaybackRev = -1;

    this.ready = false;
    this.error = "";
    this.adActive = false;
    this.endedReported = false;
    this.metadataSentForItem = "";

    this.youtubeRetryUsed = false;
    this.programmaticUntilMs = 0;
    this.bufferingSinceMs = 0;
    this.lastObservedPos = 0;
    this.lastStatusSentMs = 0;
    this.lastSentState = "";
    this.lastSentRev = -1;
    this.lastSentAway = false;
    this.currentRate = 1;

    this.startTimer = null;
    this.tickTimer = null;
  }

  readSavedVolume() {
    try {
      const raw = this.local?.getItem("pshonhub_web_volume");
      if (raw !== null && raw !== undefined) {
        const n = Number(raw);
        if (Number.isFinite(n)) return Math.max(0, Math.min(100, Math.round(n)));
      }
    } catch {
      // ignore
    }
    return 100;
  }

  saveVolume(v) {
    try {
      this.local?.setItem("pshonhub_web_volume", String(v));
    } catch {
      // ignore
    }
  }

  attachHost(hostEl) {
    this.hostEl = hostEl;
  }

  startLoop() {
    if (this.tickTimer !== null) return;
    this.tickTimer = this.timers.setInterval(() => this.tick(), 250);
  }

  stopLoop() {
    if (this.tickTimer !== null) {
      this.timers.clearInterval(this.tickTimer);
      this.tickTimer = null;
    }
  }

  clearStartTimer() {
    if (this.startTimer !== null) {
      this.timers.clearTimeout(this.startTimer);
      this.startTimer = null;
    }
  }

  destroyPlayer() {
    this.clearStartTimer();
    this.episodeRequest?.abort();
    this.episodeRequest = null;
    this.channel?.destroy();
    this.channel = null;
    this.screen?.destroy();
    this.screen = null;
    this.playerToken += 1;
    if (this.player) {
      try {
        this.player.destroy();
      } catch {
        // ignore
      }
      this.player = null;
    }
    this.ready = false;
    this.currentVideoId = "";
    this.currentRate = 1;
    this.adActive = false;
    this.bufferingSinceMs = 0;
  }

  reset() {
    this.stopLoop();
    this.destroyPlayer();
    this.activated = false;
    this.currentItemId = "";
    this.lastReloadSerial = 0;
    this.lastPlaybackRev = -1;
    this.youtubeRetryUsed = false;
    this.error = "";
    this.endedReported = false;
    this.metadataSentForItem = "";
    this.lastSentState = "";
    this.lastSentRev = -1;
    this.drift.reset();
  }

  getViewState() {
    const state = this.client.state;
    const item = getCurrentItem(state);
    const playable = Boolean(youtubeVideoIdForItem(item) || screenId(item) || channelForItem(item) || episodeForItem(item));
    return {
      activated: this.activated && !this.screen?.blocked,
      waitingForEpisode: Boolean(this.episodeRequest && !this.ready && !this.error),
      screenStatus: this.screen?.status,
      playable,
      unsupported: Boolean(item && !playable),
      channelLoaded: Boolean(this.channel && this.ready),
      error: this.error,
      adActive: this.adActive,
      volume: this.volume,
      muted: this.muted,
      localPosition: this.player && this.ready ? this.safeCurrentTime() : null,
      duration: this.player && this.ready ? this.safeDuration() : Number(item?.duration || 0),
    };
  }

  emitView() {
    this.onViewChange(this.getViewState());
  }

  safeCurrentTime() {
    try {
      return Math.max(0, Number(this.player?.getCurrentTime() || 0));
    } catch {
      return 0;
    }
  }

  safeDuration() {
    try {
      return Math.max(0, Number(this.player?.getDuration() || 0));
    } catch {
      return 0;
    }
  }

  expectedPosition() {
    const pb = this.client.state.playback;
    const tl = pb?.timeline;
    if (!tl || !tl.item) return 0;
    if (pb.live && !pb.shifted) return 0;
    let pos = Number(tl.pos || 0);
    if (!tl.paused && pb.hold === "none") {
      const serverNow = this.client.serverNowMs();
      const elapsedMs = Math.max(0, serverNow - Number(tl.ref || 0));
      pos += (elapsedMs / 1000) * Number(tl.rate || 1);
    }
    const item = getCurrentItem(this.client.state);
    const dur = Number(item?.duration || 0) || this.safeDuration();
    if (dur > 0) pos = Math.min(pos, dur);
    return Math.max(0, pos);
  }

  markProgrammatic() {
    this.programmaticUntilMs = this.now() + PROGRAMMATIC_WINDOW_MS;
  }

  inProgrammaticWindow() {
    return this.now() < this.programmaticUntilMs;
  }

  async activate() {
    if (this.screen?.blocked) {
      this.screen.video.muted = this.muted = false;
      this.screen.play();
      this.emitView();
      return;
    }
    this.activated = true;
    this.muted = false;
    this.error = "";
    this.startLoop();
    const item = getCurrentItem(this.client.state);
    if (item) {
      await this.loadItem(item);
    }
    this.emitView();
  }

  async retry() {
    this.error = "";
    this.destroyPlayer();
    const item = getCurrentItem(this.client.state);
    if (item && this.activated) {
      await this.loadItem(item);
    }
    this.emitView();
  }

  setVolume(val) {
    const v = Math.max(0, Math.min(100, Math.round(Number(val) || 0)));
    this.volume = v;
    this.saveVolume(v);
    if (this.screen?.video) {
      this.screen.video.volume = v / 100;
      if (v > 0) this.screen.video.muted = this.muted = false;
    }
    if (this.player) {
      try {
        this.player.setVolume(v);
        if (v > 0 && this.muted) {
          this.muted = false;
          this.player.unMute();
        }
      } catch {
        // ignore
      }
    }
    this.emitView();
  }

  toggleMute() {
    this.muted = !this.muted;
    if (this.screen?.video) this.screen.video.muted = this.muted;
    if (this.player) {
      try {
        if (this.muted) this.player.mute();
        else {
          this.player.unMute();
          this.player.setVolume(this.volume);
        }
      } catch {
        // ignore
      }
    }
    this.emitView();
  }

  userPlayPause() {
    const state = this.client.state;
    const item = getCurrentItem(state);
    if (!item || screenId(item) || channelForItem(item) || !canControl(state) || this.client.phase !== "in_room") return;
    const pb = state.playback;
    const localPos = this.player && this.ready ? this.safeCurrentTime() : this.expectedPosition();
    if (pb.timeline.paused) {
      this.client.play(item.id, localPos);
    } else {
      this.client.pause(item.id, localPos);
    }
  }

  userSeek(targetSec) {
    const state = this.client.state;
    const item = getCurrentItem(state);
    if (!item || screenId(item) || channelForItem(item) || !canControl(state) || this.client.phase !== "in_room") return;
    const clamped = Math.max(0, Number(targetSec) || 0);
    if (this.player && this.ready) {
      this.markProgrammatic();
      this.drift.notifyExternalSeek(this.now());
      this.player.seekTo(clamped);
      this.lastObservedPos = clamped;
    }
    this.client.seek(item.id, clamped);
  }

  userSeekRelative(deltaSec) {
    const base = this.player && this.ready ? this.safeCurrentTime() : this.expectedPosition();
    this.userSeek(base + deltaSec);
  }

  onRoomStateChanged(view) {
    if (view.phase !== "in_room" && view.phase !== "reconnecting") {
      if (this.currentItemId || this.player) {
        this.reset();
      }
      return;
    }

    const state = view.state;
    const item = getCurrentItem(state);
    const reloadSerial = state.reload?.serial || 0;
    const itemChanged = (item?.id || "") !== this.currentItemId;
    const reloadChanged = reloadSerial !== this.lastReloadSerial;

    if (view.phase === "reconnecting" && screenId(item)) {
      this.destroyPlayer();
      this.currentItemId = "";
      this.emitView();
      return;
    }
    if (itemChanged || reloadChanged) {
      this.youtubeRetryUsed = false;
      this.currentItemId = item?.id || "";
      this.lastReloadSerial = reloadSerial;
      this.lastPlaybackRev = state.playback?.rev ?? -1;
      this.endedReported = false;
      this.adActive = false;
      this.error = "";
      this.metadataSentForItem = "";
      this.bufferingSinceMs = 0;
      this.drift.reset();
      this.clearStartTimer();

      if (!item) {
        this.destroyPlayer();
        this.reportStatus(true);
        this.emitView();
        return;
      }

      if (this.activated) {
        void this.loadItem(item);
      } else {
        this.destroyPlayer();
        this.reportStatus(true);
      }
      this.emitView();
      return;
    }

    const rev = state.playback?.rev ?? -1;
    if (rev !== this.lastPlaybackRev) {
      this.lastPlaybackRev = rev;
      this.syncPlaybackToRoom();
      this.reportStatus(true);
    }
  }

  onCommandError(errInfo) {
    this.onToast(errInfo.text, "error");
    this.enforceAuthoritative();
  }

  async loadItem(item) {
    const stream = screenId(item);
    const channel = channelForItem(item);
    const episode = episodeForItem(item);
    if (this.screen || stream || this.channel || channel || this.episodeRequest || episode) this.destroyPlayer();
    if (episode) {
      this.currentItemId = item.id;
      const token = this.playerToken;
      this.episodeRequest = new AbortController();
      this.reportStatus(true);
      this.emitView();
      const fail = message => {
        if (token !== this.playerToken) return;
        this.error = message;
        this.reportStatus(true);
        this.emitView();
      };
      try {
        const direct = await resolveEpisode(episode, item.author, this.episodeRequest.signal);
        if (token !== this.playerToken) return;
        this.player = createKodikPlayer(this.hostEl, direct, {
          volume: this.volume,
          muted: this.muted,
          onReady: () => {
            if (token !== this.playerToken) return;
            this.ready = true;
            this.lastObservedPos = this.expectedPosition();
            this.drift.notifyExternalSeek(this.now());
            this.syncPlaybackToRoom(true);
            this.reportStatus(true);
            this.emitView();
          },
          onStateChange: state => {
            if (token === this.playerToken) this.handlePlayerStateChange(state);
          },
          onAdvertEnd: () => {
            if (token !== this.playerToken) return;
            this.markProgrammatic();
            if (this.ready) this.enforceAuthoritative();
          },
          onSeek: pos => {
            if (token !== this.playerToken || this.inProgrammaticWindow() || this.client.phase !== "in_room") return;
            if (this.client.state.playback.hold === "none" && canControl(this.client.state)) {
              this.client.seek(item.id, pos);
            } else {
              this.enforceAuthoritative();
            }
          },
          onError: fail,
        });
      } catch (error) {
        fail(error.message);
      }
      return;
    }
    if (channel) {
      this.currentItemId = item.id;
      const token = this.playerToken;
      const fail = (message = "Не удалось загрузить плеер канала.") => {
        if (token !== this.playerToken) return;
        this.destroyPlayer();
        this.error = message;
        this.reportStatus(true);
        this.emitView();
      };
      try {
        this.channel = createChannelPlayer(this.hostEl, channel, this.muted || !this.volume, () => {
          if (token !== this.playerToken) return;
          this.ready = true;
          this.reportStatus(true);
          this.emitView();
        }, () => fail());
      } catch (error) {
        fail(error.message);
        return;
      }
      this.reportStatus(true);
      this.emitView();
      return;
    }
    if (stream) {
      this.currentItemId = item.id;
      if (this.client.phase !== "in_room") return;
      this.screen = new ScreenPlayer(this.client, stream, this.timers, (error = "") => {
        this.error = error;
        this.reportStatus(true);
        this.emitView();
      });
      this.screen.start(this.hostEl, this.volume, this.muted);
      this.reportStatus(true);
      this.emitView();
      return;
    }
    const videoId = youtubeVideoIdForItem(item);
    if (!videoId) {
      this.destroyPlayer();
      this.error = "Эта площадка пока не поддерживается в веб-клиенте.";
      this.reportStatus(true);
      this.emitView();
      return;
    }
    if (!this.hostEl) return;

    this.startLoop();
    const pb = this.client.state.playback;
    const startSec = this.expectedPosition();
    const shouldPlay = pb.hold === "none" && !pb.timeline.paused && pb.timeline.ref <= this.client.serverNowMs();

    this.markProgrammatic();
    this.drift.notifyExternalSeek(this.now());
    this.lastObservedPos = startSec;
    this.currentItemId = item.id;
    this.currentVideoId = videoId;
    this.error = "";

    if (this.player && this.ready) {
      try {
        this.player.load(videoId, startSec, shouldPlay);
        this.syncPlaybackToRoom();
        this.reportStatus(true);
        this.emitView();
        return;
      } catch {
        this.destroyPlayer();
      }
    }

    const token = ++this.playerToken;
    this.ready = false;
    try {
      const adapter = await this.createPlayer(this.hostEl, {
        isCurrent: () => token === this.playerToken,
        videoId,
        startSec,
        autoplay: shouldPlay,
        volume: this.volume,
        muted: this.muted,
        onReady: () => {
          if (token !== this.playerToken) return;
          this.ready = true;
          if (this.player) {
            this.maybeSendMetadata();
            this.syncPlaybackToRoom();
            this.reportStatus(true);
            this.emitView();
          }
        },
        onStateChange: (ytState) => {
          if (token !== this.playerToken) return;
          this.handlePlayerStateChange(ytState);
        },
        onError: (code) => {
          if (token !== this.playerToken) return;
          const current = getCurrentItem(this.client.state);
          // После сбоя HTML5 старый iframe может оставаться на позиции перемотки без кадров.
          if (Number(code) === 5 && !this.youtubeRetryUsed && !this.adActive &&
              this.client.phase === "in_room" && this.activated && current?.id === this.currentItemId &&
              youtubeVideoIdForItem(current) === this.currentVideoId && this.expectedPosition() > 0) {
            this.youtubeRetryUsed = true;
            this.drift.reset();
            this.onToast("YouTube не загрузил видео. Повторяем с позиции комнаты.", "warning");
            void this.retry();
            return;
          }
          this.error = formatYouTubeError(code);
          this.clearStartTimer();
          this.reportStatus(true);
          this.emitView();
        },
        onPlaybackRateChange: (rate) => {
          if (token !== this.playerToken) return;
          this.currentRate = Number(rate) || 1;
        },
      });
      if (token !== this.playerToken) {
        adapter?.destroy();
        return;
      }
      this.player = adapter;
      if (this.ready || adapter.getPlayerState() !== YT_STATE.UNSTARTED) {
        this.ready = true;
        this.maybeSendMetadata();
        this.syncPlaybackToRoom();
        this.reportStatus(true);
      }
      this.emitView();
    } catch (err) {
      if (token !== this.playerToken) return;
      this.error = err?.message || "Не удалось инициализировать плеер YouTube.";
      this.reportStatus(true);
      this.emitView();
    }
  }

  checkAdState() {
    if (!this.player || !this.ready || !this.currentVideoId) return false;
    const data = this.player.getVideoData?.() || {};
    const actualId = String(data.video_id || "");
    const isAd = Boolean(actualId && actualId !== this.currentVideoId);
    if (isAd !== this.adActive) {
      this.adActive = isAd;
      if (!isAd) {
        // Реклама закончилась: возвращаемся к позиции комнаты.
        this.enforceAuthoritative();
      } else {
        this.clearStartTimer();
        this.reportStatus(true);
      }
      this.emitView();
    }
    return this.adActive;
  }

  maybeSendMetadata() {
    if (!this.player || !this.ready || this.adActive) return;
    const state = this.client.state;
    const item = getCurrentItem(state);
    const self = getSelfMember(state);
    if (!item || !self || item.id !== this.currentItemId || this.metadataSentForItem === item.id) return;
    if (item.added_by !== self.id || !canEditQueue(state) || !serverSupports(state, "queue_update")) return;

    const dur = this.safeDuration();
    const data = this.player.getVideoData?.() || {};
    const title = String(data.title || "").trim();
    const author = String(data.author || "").trim();
    if (dur <= 0 && !title) return;
    if (item.duration > 0 && item.title && item.title !== item.locator) {
      this.metadataSentForItem = item.id;
      return;
    }

    this.metadataSentForItem = item.id;
    this.client.queueUpdate({
      source: item.source,
      locator: item.locator,
      title: title || item.title,
      author: author || item.author || "",
      thumbnail: item.thumbnail || "",
      duration: dur > 0 ? Math.round(dur) : item.duration,
      live: Boolean(item.live),
    });
  }

  enforceAuthoritative() {
    this.syncPlaybackToRoom(true);
  }

  syncPlaybackToRoom(forceSeek = false) {
    this.clearStartTimer();
    if (!this.player || !this.ready || !this.activated || this.adActive || this.error) return;
    const pb = this.client.state.playback;
    const tl = pb?.timeline;
    if (!tl || !tl.item || tl.item !== this.currentItemId) return;

    const serverNow = this.client.serverNowMs();
    const targetPos = this.expectedPosition();
    const localPos = this.safeCurrentTime();
    const ytState = this.player.getPlayerState();

    this.markProgrammatic();

    if (pb.hold !== "none" || tl.paused) {
      if (ytState === YT_STATE.PLAYING) {
        this.player.pause();
      }
      if (forceSeek || Math.abs(localPos - targetPos) > 0.5) {
        this.drift.notifyExternalSeek(this.now());
        this.player.seekTo(targetPos);
        this.lastObservedPos = targetPos;
      }
      return;
    }

    const untilStartMs = Number(tl.ref || 0) - serverNow;
    if (untilStartMs > 20) {
      if (ytState === YT_STATE.PLAYING) {
        this.player.pause();
      }
      if (Math.abs(localPos - Number(tl.pos || 0)) > 0.5) {
        this.drift.notifyExternalSeek(this.now());
        this.player.seekTo(Number(tl.pos || 0));
        this.lastObservedPos = Number(tl.pos || 0);
      }
      this.startTimer = this.timers.setTimeout(() => {
        this.startTimer = null;
        if (this.player && this.ready && !this.adActive && !this.error) {
          this.markProgrammatic();
          this.drift.notifyExternalSeek(this.now());
          this.player.play();
        }
      }, untilStartMs);
      return;
    }

    if (forceSeek || Math.abs(localPos - targetPos) > 0.9) {
      this.drift.notifyExternalSeek(this.now());
      this.player.seekTo(targetPos);
      this.lastObservedPos = targetPos;
    }
    if (ytState !== YT_STATE.PLAYING) {
      this.player.play();
    }
  }

  handlePlayerStateChange(ytState) {
    if (this.error || this.checkAdState()) return;
    const state = this.client.state;
    const item = getCurrentItem(state);
    if (!item || item.id !== this.currentItemId) return;

    const pb = state.playback;
    const nowMs = this.now();

    if (ytState === YT_STATE.PLAYING || ytState === YT_STATE.PAUSED || ytState === YT_STATE.CUED) {
      this.bufferingSinceMs = 0;
      this.maybeSendMetadata();
    }

    if (ytState === YT_STATE.ENDED) {
      if (!this.endedReported && pb.hold === "none" && !pb.timeline.paused && this.client.phase === "in_room") {
        this.endedReported = true;
        this.reportStatus(true, "ended");
        this.client.itemEnded(item.id);
      }
      return;
    }

    if (!this.inProgrammaticWindow() && pb.hold === "none" && this.client.phase === "in_room") {
      const localPos = this.safeCurrentTime();
      if (!pb.timeline.paused && ytState === YT_STATE.PAUSED) {
        if (canControl(state)) {
          this.client.pause(item.id, localPos);
        } else {
          this.onToast("Нет прав на управление воспроизведением", "warning");
          this.enforceAuthoritative();
        }
        return;
      }
      if (pb.timeline.paused && ytState === YT_STATE.PLAYING) {
        if (canControl(state)) {
          this.client.play(item.id, localPos);
        } else {
          this.onToast("Нет прав на управление воспроизведением", "warning");
          this.enforceAuthoritative();
        }
        return;
      }
    }

    if (ytState === YT_STATE.BUFFERING && !this.inProgrammaticWindow()) {
      if (!this.bufferingSinceMs) this.bufferingSinceMs = nowMs;
    }

    this.reportStatus(true);
  }

  tick() {
    if (this.client.phase !== "in_room" && this.client.phase !== "reconnecting") {
      return;
    }
    if (!this.player || !this.ready || !this.activated || this.error) {
      this.reportStatus(false);
      return;
    }
    if (this.checkAdState()) {
      this.reportStatus(false);
      return;
    }

    const state = this.client.state;
    const item = getCurrentItem(state);
    if (!item || item.id !== this.currentItemId) return;
    const pb = state.playback;
    const nowMs = this.now();
    const localPos = this.safeCurrentTime();
    const expectedPos = this.expectedPosition();
    const ytState = this.player.getPlayerState();

    // Kodik присылает отдельное событие перемотки.
    if (!this.episodeRequest && !this.inProgrammaticWindow() && pb.hold === "none" && this.client.phase === "in_room") {
      const jump = Math.abs(localPos - this.lastObservedPos);
      const diff = Math.abs(localPos - expectedPos);
      if (jump >= SEEK_JUMP_THRESHOLD_SEC && diff >= SEEK_EXPECTED_DIFF_SEC) {
        if (canControl(state)) {
          this.lastObservedPos = localPos;
          this.drift.notifyExternalSeek(nowMs);
          this.client.seek(item.id, localPos);
          return;
        }
        this.onToast("Нет прав на перемотку", "warning");
        this.enforceAuthoritative();
        return;
      }
    }
    this.lastObservedPos = localPos;
    if (this.episodeRequest) this.maybeSendMetadata();

    // Отслеживание длительной буферизации.
    if (ytState === YT_STATE.BUFFERING && !this.inProgrammaticWindow() && !pb.timeline.paused && pb.hold === "none") {
      if (!this.bufferingSinceMs) {
        this.bufferingSinceMs = nowMs;
      } else if (nowMs - this.bufferingSinceMs >= BUFFERING_DEBOUNCE_MS) {
        this.reportStatus(true, "buffering");
      }
    } else if (ytState !== YT_STATE.BUFFERING) {
      this.bufferingSinceMs = 0;
    }

    // Регулятор дрейфа (только при активном воспроизведении и вне удержания).
    if (pb.hold === "none" && !pb.timeline.paused && ytState === YT_STATE.PLAYING && this.client.serverNowMs() >= pb.timeline.ref) {
      const availableRates = this.player.getAvailablePlaybackRates?.() || [1];
      const decision = this.drift.evaluate({
        localPos,
        expectedPos,
        roomRate: Number(pb.timeline.rate || 1),
        currentRate: this.currentRate,
        availableRates,
        nowMs,
      });
      if (decision.action === "rate") {
        this.currentRate = decision.rate;
        this.player.setPlaybackRate(decision.rate);
      } else if (decision.action === "seek") {
        this.markProgrammatic();
        this.player.seekTo(decision.target);
        this.lastObservedPos = decision.target;
        if (Math.abs(this.currentRate - decision.rate) > 0.001) {
          this.currentRate = decision.rate;
          this.player.setPlaybackRate(decision.rate);
        }
      }
    } else if (pb.hold === "none" && pb.timeline.paused && ytState === YT_STATE.PAUSED && !this.inProgrammaticWindow()) {
      const align = this.drift.checkPausedAlignment(localPos, expectedPos);
      if (align !== null) {
        this.markProgrammatic();
        this.drift.notifyExternalSeek(nowMs);
        this.player.seekTo(align);
        this.lastObservedPos = align;
      }
    }

    this.reportStatus(false);
    this.emitView();
  }

  deriveMemberState(forcedState = "") {
    if (forcedState) return forcedState;
    if (this.error) return "error";
    if (!this.currentItemId) return "idle";
    if (!this.activated || this.adActive || this.screen?.blocked || (this.screen && this.error)) return "idle";
    if (this.channel) return this.ready ? "ready" : "loading";
    if (this.screen) return this.screen.ready ? "playing" : "loading";
    if (!this.player || !this.ready) return "loading";

    const pb = this.client.state.playback;
    const ytState = this.player.getPlayerState();
    if (pb.hold !== "none") {
      return ytState === YT_STATE.BUFFERING && this.bufferingSinceMs > 0 ? "loading" : "ready";
    }
    if (ytState === YT_STATE.PLAYING) return "playing";
    if (ytState === YT_STATE.PAUSED || ytState === YT_STATE.CUED) return pb.timeline.paused ? "paused" : "ready";
    if (ytState === YT_STATE.BUFFERING) {
      return this.bufferingSinceMs > 0 && this.now() - this.bufferingSinceMs >= BUFFERING_DEBOUNCE_MS ? "buffering" : "loading";
    }
    if (ytState === YT_STATE.ENDED) return "ended";
    return "loading";
  }

  reportStatus(force, forcedState = "") {
    if (this.client.phase !== "in_room") return;
    const state = this.client.state;
    const pb = state.playback;
    const rev = pb?.rev ?? 0;
    const away = Boolean(this.currentItemId && (!this.activated || this.adActive || this.screen?.blocked ||
      (this.error && (this.screen || channelForItem(getCurrentItem(state)))) || (this.channel && !this.ready) || (this.episodeRequest && (!this.ready || this.error))));
    const memberState = this.deriveMemberState(forcedState);
    const nowMs = this.now();

    if (
      !force &&
      memberState === this.lastSentState &&
      rev === this.lastSentRev &&
      away === this.lastSentAway &&
      nowMs - this.lastStatusSentMs < STATUS_INTERVAL_MS
    ) {
      return;
    }

    const pos = this.player && this.ready ? this.safeCurrentTime() : 0;
    const drift = this.player && this.ready ? pos - this.expectedPosition() : 0;

    this.lastSentState = memberState;
    this.lastSentRev = rev;
    this.lastSentAway = away;
    this.lastStatusSentMs = nowMs;

    this.client.sendStatus({
      state: memberState,
      item: this.currentItemId,
      pos,
      rev,
      drift,
      error: memberState === "error" ? this.error : "",
      away,
    });
  }
}
