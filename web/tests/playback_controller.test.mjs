import assert from "node:assert/strict";
import test from "node:test";
import { PlaybackController } from "../public/src/playback_controller.js";
import { applySnapshot, createRoomState } from "../public/src/room_state.js";
import { YT_STATE } from "../public/src/youtube_player.js";

function makeControllerHarness({ perms = { control: true, queue: true }, buffering = "pause_all", paused = false, hold = "none", pos = 45, role = "member" } = {}) {
  let nowMs = 10000;
  const sent = [];
  const toasts = [];
  const views = [];
  let nextTimerId = 1;
  const timersMap = new Map();

  let state = applySnapshot(
    createRoomState(),
    "m2",
    {
      room: "r1",
      settings: { name: "Кино", buffering, has_password: false },
      members: [
        { id: "m1", name: "Ведущий", role: "owner", perms: { control: true, queue: true }, connected: true },
        { id: "m2", name: "Гость", role, perms, connected: true },
      ],
      statuses: [],
      queue: {
        rev: 1,
        items: [
          { id: "i1", source: "youtube", locator: "https://www.youtube.com/watch?v=aqz-KE-bpKQ", title: "https://www.youtube.com/watch?v=aqz-KE-bpKQ", duration: 0, live: false, added_by: "m2" },
        ],
      },
      playback: {
        rev: 1,
        hold,
        live: false,
        timeline: { item: "i1", paused, pos, ref: nowMs, rate: 1 },
      },
    },
    ["queue_update", "reload"],
  );

  const client = {
    phase: "in_room",
    get state() { return state; },
    serverNowMs: () => nowMs,
    play: (item, p) => { sent.push({ type: "play", item, pos: p }); return true; },
    pause: (item, p) => { sent.push({ type: "pause", item, pos: p }); return true; },
    seek: (item, p) => { sent.push({ type: "seek", item, pos: p }); return true; },
    setRate: (item, r) => { sent.push({ type: "set_rate", item, rate: r }); return true; },
    itemEnded: (item) => { sent.push({ type: "item_ended", item }); return true; },
    sendStatus: (st) => { sent.push({ type: "status", ...st }); return true; },
    queueUpdate: (item) => { sent.push({ type: "queue_update", item }); return true; },
  };

  let fakePlayer = null;
  let playerCbs = null;
  const createPlayer = async (_host, opts) => {
    playerCbs = opts;
    fakePlayer = {
      videoId: opts.videoId,
      time: opts.startSec,
      duration: 635,
      state: opts.autoplay ? YT_STATE.PLAYING : YT_STATE.PAUSED,
      rate: 1,
      volume: opts.volume,
      muted: opts.muted,
      actualVideoId: opts.videoId,
      calls: [],
      load(id, s, a) { this.calls.push(["load", id, s, a]); this.videoId = id; this.actualVideoId = id; this.time = s; this.state = a ? YT_STATE.PLAYING : YT_STATE.PAUSED; },
      play() { this.calls.push(["play"]); this.state = YT_STATE.PLAYING; },
      pause() { this.calls.push(["pause"]); this.state = YT_STATE.PAUSED; },
      seekTo(s) { this.calls.push(["seekTo", s]); this.time = s; },
      setPlaybackRate(r) { this.calls.push(["rate", r]); this.rate = r; },
      getAvailablePlaybackRates() { return [0.5, 1, 1.25, 1.5]; },
      getCurrentTime() { return this.time; },
      getDuration() { return this.duration; },
      getPlayerState() { return this.state; },
      getVideoData() { return { video_id: this.actualVideoId, title: "Big Buck Bunny", author: "Blender" }; },
      setVolume(v) { this.volume = v; },
      mute() { this.muted = true; },
      unMute() { this.muted = false; },
      destroy() { this.calls.push(["destroy"]); },
    };
    opts.onReady();
    return fakePlayer;
  };

  const timers = {
    setTimeout: (fn, ms) => { const id = nextTimerId++; timersMap.set(id, { fn, ms, interval: false }); return id; },
    clearTimeout: (id) => timersMap.delete(id),
    setInterval: (fn, ms) => { const id = nextTimerId++; timersMap.set(id, { fn, ms, interval: true }); return id; },
    clearInterval: (id) => timersMap.delete(id),
  };

  const controller = new PlaybackController({
    client,
    createPlayer,
    timers,
    now: () => nowMs,
    onViewChange: (v) => views.push(v),
    onToast: (t, k) => toasts.push({ t, k }),
  });
  controller.attachHost({});

  return {
    controller,
    sent,
    toasts,
    views,
    get player() { return fakePlayer; },
    get cbs() { return playerCbs; },
    setState(next) { state = next; controller.onRoomStateChanged({ phase: "in_room", state, commandsEnabled: true, serverOffsetMs: 0 }); },
    advance(ms) { nowMs += ms; },
    expireTimeouts(ms) {
      nowMs += ms;
      for (const [id, timer] of [...timersMap]) {
        if (!timer.interval && timer.ms <= ms) {
          timersMap.delete(id);
          timer.fn();
        }
      }
    },
  };
}

test("PlaybackController: late join activates at room position, enriches queue_update, and reports away before click", async () => {
  const h = makeControllerHarness({ pos: 45, paused: false });
  h.controller.onRoomStateChanged({ phase: "in_room", state: h.controller.client.state, commandsEnabled: true, serverOffsetMs: 0 });
  assert.equal(h.sent.at(-1).type, "status");
  assert.equal(h.sent.at(-1).away, true);

  await h.controller.activate();
  assert.equal(h.player.time, 45);
  assert.equal(h.player.state, YT_STATE.PLAYING);
  assert.ok(h.sent.some((m) => m.type === "queue_update" && m.item.title === "Big Buck Bunny" && m.item.duration === 635));
  assert.equal(h.sent.filter((m) => m.type === "status").at(-1).away, false);
});

test("PlaybackController: iframe interaction sends commands with control and reverts without control", async () => {
  // С правом control -> пауза внутри iframe уходит комнате.
  const h1 = makeControllerHarness({ perms: { control: true, queue: false }, paused: false });
  await h1.controller.activate();
  h1.advance(2000); // выйти из программного окна
  h1.player.state = YT_STATE.PAUSED;
  h1.player.time = 50;
  h1.cbs.onStateChange(YT_STATE.PAUSED);
  assert.ok(h1.sent.some((m) => m.type === "pause" && m.pos === 50));

  // Без права control -> пауза внутри iframe откатывается, команда не отправляется.
  const h2 = makeControllerHarness({ perms: { control: false, queue: false }, paused: false });
  await h2.controller.activate();
  h2.advance(2000);
  h2.player.state = YT_STATE.PAUSED;
  h2.cbs.onStateChange(YT_STATE.PAUSED);
  assert.ok(!h2.sent.some((m) => m.type === "pause"));
  assert.equal(h2.player.state, YT_STATE.PLAYING);
  assert.ok(h2.toasts.length > 0);
});

test("PlaybackController: ad pauses sync with away=true and restores room position after ad; errors stay local", async () => {
  const h = makeControllerHarness({ pos: 100, paused: false });
  await h.controller.activate();
  h.advance(2000);

  // Началась реклама (другой video_id).
  h.player.actualVideoId = "AD_VIDEO_ID";
  h.controller.tick();
  assert.equal(h.controller.adActive, true);
  assert.equal(h.sent.filter((m) => m.type === "status").at(-1).away, true);

  // Реклама кончилась через 5 с — возврат на 107 с.
  h.advance(5000);
  h.player.actualVideoId = "aqz-KE-bpKQ";
  h.player.time = 0;
  h.controller.tick();
  assert.equal(h.controller.adActive, false);
  assert.equal(h.player.time, 107);

  // Ошибка 150 от YouTube: статус error, никаких pause/seek комнате.
  h.cbs.onError(150);
  const st = h.sent.filter((m) => m.type === "status").at(-1);
  assert.equal(st.state, "error");
  assert.ok(!h.sent.some((m) => m.type === "pause" || m.type === "seek"));
});

function screenHarness(t, blocked = false) {
  const h = makeControllerHarness({ paused: true, pos: 73 });
  const c = h.controller;
  const original = c.client.state;
  const live = {
    ...original,
    queue: { items: [...original.queue.items, { id: "i2", source: "live", locator: "stream:s1", live: true }] },
    playback: { rev: 2, live: true, timeline: { item: "i2", pos: 0 } },
  };
  const globals = {
    RTCRtpReceiver: { getCapabilities: () => ({ codecs: [{ mimeType: "video/AV1" }] }) },
    MediaStream: class { addTrack(track) { this.track = track; } },
    RTCPeerConnection: class {
      constructor(config) { this.config = config; }
      async setRemoteDescription(data) { this.remote = data; }
      async createAnswer() { return { type: "answer", sdp: "test" }; }
      async setLocalDescription(answer) { this.localDescription = { toJSON: () => answer }; }
      async addIceCandidate(candidate) { this.candidate = candidate; }
      close() { this.closed = true; }
    },
    location: { hostname: "room.example" },
    document: { createElement: () => ({
      async play() {
        if (blocked) {
          blocked = false;
          throw new DOMException("blocked", "NotAllowedError");
        }
      },
      remove() { this.removed = true; },
    }) },
  };
  for (const [key, value] of Object.entries(globals)) {
    const old = Object.getOwnPropertyDescriptor(globalThis, key);
    Object.defineProperty(globalThis, key, { configurable: true, value });
    t.after(() => old ? Object.defineProperty(globalThis, key, old) : delete globalThis[key]);
  }
  c.attachHost({ replaceChildren() {} });
  let seq = 0;
  c.client.watchStream = (stream, decode) => {
    h.sent.push({ type: "stream_watch", stream, decode });
    return ++seq;
  };
  c.client.sendRoomCommand = msg => h.sent.push(msg);
  return { h, c, original, live };
}

test("W4: only the selected screen starts, serializes signaling and releases media on return", async t => {
  const { h, c, original, live } = screenHarness(t);
  await c.activate();
  c.setVolume(35);
  c.toggleMute();
  h.setState({ ...original, streams: [{ id: "s1" }] });
  assert.ok(!h.sent.some(m => m.type === "stream_watch"));
  h.setState(live);
  h.setState(live);
  assert.equal(h.sent.filter(m => m.type === "stream_watch").length, 1);
  const s = c.screen;
  assert.equal(s.video.volume, 0.35);
  assert.equal(s.video.muted, true);
  s.receive({ type: "stream_session", stream: "s1", seq: 1, ice: [{ urls: "stun::8787" }] });
  s.receive({ type: "stream_signal", stream: "s1", data: { type: "offer", sdp: "test" } });
  s.receive({ type: "stream_signal", stream: "s1", data: { type: "candidates", list: [{ c: "x", mid: "0" }] } });
  await s.queue;
  assert.equal(s.pc.config.iceServers[0].urls, "stun:room.example:8787");
  assert.equal(s.pc.candidate.candidate, "x");
  assert.equal(h.sent.at(-1).data.type, "answer");
  s.pc.ontrack({ track: { kind: "audio" } });
  assert.equal(s.video.srcObject.track.kind, "audio");
  s.video.videoWidth = 1280;
  s.video.onplaying();
  assert.equal(c.deriveMemberState(), "playing");
  c.userSeek(0);
  c.userPlayPause();
  assert.ok(!h.sent.some(m => ["seek", "pause", "play"].includes(m.type)));
  h.setState(original);
  await Promise.resolve();
  assert.ok(s.pc.closed && s.video.removed);
  assert.equal(s.video.srcObject, null);
  assert.equal(h.player.time, 73);
  assert.equal(h.player.volume, 35);
  assert.equal(h.sent.filter(m => m.type === "stream_unwatch").length, 1);
});

test("W4: late join, blocked autoplay, resume, local retry, empty queue", async t => {
  const { h, c, live, original } = screenHarness(t, true);
  h.setState(live);
  assert.equal(c.getViewState().playable, true);
  await c.activate();
  c.screen.receive({ type: "stream_session", stream: "s1", seq: 1 });
  await c.screen.queue;
  c.screen.pc.ontrack({ track: { kind: "video" } });
  await Promise.resolve();
  assert.equal(c.getViewState().activated, false);
  await c.activate();
  assert.equal(c.screen.seq, 1);
  c.client.phase = "reconnecting";
  c.onRoomStateChanged({ phase: "reconnecting", state: live });
  assert.equal(c.screen, null);
  c.client.phase = "in_room";
  h.setState(live);
  assert.equal(c.screen.seq, 2);
  c.screen.receive({ type: "stream_session", stream: "s1", seq: 1 });
  await c.screen.queue;
  assert.equal(c.screen.pc, undefined);
  c.screen.receive({ type: "error", seq: 2, code: "limit" });
  assert.match(c.error, /лимит/);
  await c.retry();
  assert.equal(c.screen.seq, 3);
  assert.equal(c.error, "");
  c.screen.receive({ type: "stream_ended", stream: "s1" });
  h.setState({ ...original, queue: { items: [] } });
  assert.equal(c.screen, null);
  assert.equal(c.currentItemId, "");
});

test("W5: video → Twitch → another channel → Kick → video, local retry and stale callbacks", async t => {
  const h = makeControllerHarness({ paused: true, pos: 71 });
  const c = h.controller;
  const original = c.client.state;
  const frames = [];
  globalThis.location = { hostname: "room.example" };
  globalThis.document = { createElement(tag) {
    assert.equal(tag, "iframe");
    return { remove() { this.removed = true; } };
  } };
  t.after(() => {
    delete globalThis.location;
    delete globalThis.document;
  });
  c.attachHost({ replaceChildren(frame) { frames.push(frame); } });
  const select = (source, locator) => {
    const item = { source, locator, live: true, id: locator };
    h.setState({ ...original, queue: { items: [item] },
      playback: { live: true, rev: 2, timeline: { item: item.id, pos: 0 } } });
  };
  await c.activate();
  const youtube = h.player;
  c.toggleMute();
  select("twitch", "https://www.twitch.tv/first");
  assert.deepEqual(youtube.calls.at(-1), ["destroy"]);
  const first = frames[0];
  const url = new URL(first.src);
  assert.equal(url.origin, "https://player.twitch.tv");
  assert.equal(url.searchParams.get("parent"), "room.example");
  assert.equal(url.searchParams.get("channel"), "first");
  assert.equal(url.searchParams.get("muted"), "true");
  h.expireTimeouts(25000);
  assert.equal(c.error, "");
  assert.equal(c.deriveMemberState(), "loading");
  assert.ok(!first.removed);
  const stale = first.onload;
  first.onload();
  assert.equal(c.deriveMemberState(), "ready");
  select("twitch", "https://www.twitch.tv/first");
  assert.equal(frames.length, 1);
  select("twitch", "https://twitch.tv/second");
  assert.ok(first.removed);
  stale();
  assert.equal(c.deriveMemberState(), "loading");
  frames[1].onerror();
  assert.ok(frames[1].removed && c.error);
  await c.retry();
  assert.equal(frames[2].src, frames[1].src);
  select("web", "https://kick.com/test_1?token=private");
  assert.ok(frames[2].removed);
  assert.equal(frames[3].src, "https://player.kick.com/test_1?autoplay=true&muted=true");
  frames[3].onload();
  c.userSeekRelative(10);
  c.userPlayPause();
  c.tick();
  assert.ok(!h.sent.some(m => ["seek", "pause", "play", "item_ended"].includes(m.type)));
  h.setState(original);
  await Promise.resolve();
  assert.ok(frames[3].removed);
  assert.equal(h.player.time, 71);
  assert.equal(h.player.muted, true);
  location.hostname = "127.0.0.1";
  select("twitch", "https://twitch.tv/third");
  assert.match(c.error, /доменному/);
  assert.equal(frames.length, 4);
  c.reset();
});

test("YouTube 5: replace a broken iframe once at the current room position, ignore stale events", async () => {
  const h = makeControllerHarness({ pos: 10 });
  const c = h.controller;
  await c.activate();
  c.setVolume(35);
  c.toggleMute();
  const state = c.client.state;
  h.setState({ ...state, playback: { ...state.playback, rev: 2, timeline: { ...state.playback.timeline, pos: 310 } } });
  assert.equal(h.player.time, 310);
  const old = h.player;
  const stale = h.cbs;
  h.advance(24000);
  stale.onError(5);
  await Promise.resolve();
  assert.notEqual(h.player, old);
  assert.deepEqual(old.calls.at(-1), ["destroy"]);
  assert.equal(h.player.time, 334);
  assert.equal(h.player.volume, 35);
  assert.equal(h.player.muted, true);
  assert.equal(h.player.state, YT_STATE.PLAYING);
  stale.onError(5);
  stale.onStateChange(YT_STATE.ENDED);
  assert.equal(c.error, "");
  const replacement = h.player;
  h.cbs.onError(5);
  assert.equal(h.player, replacement);
  assert.match(c.error, /код 5/);
  assert.equal(h.sent.at(-1).state, "error");
  h.advance(3000);
  h.cbs.onStateChange(YT_STATE.PAUSED);
  assert.ok(!h.sent.some(m => ["seek", "play", "pause", "item_ended"].includes(m.type)));
});

test("YouTube 5: retain pause, reset retry on item change and never restart an ad", async () => {
  const h = makeControllerHarness({ pos: 310, paused: true });
  const c = h.controller;
  await c.activate();
  const first = h.player;
  h.cbs.onError(5);
  await Promise.resolve();
  assert.notEqual(h.player, first);
  assert.equal(h.player.state, YT_STATE.PAUSED);
  assert.equal(h.player.time, 310);
  const state = c.client.state;
  h.setState({ ...state, queue: { items: [{ ...state.queue.items[0], id: "i2", locator: "https://youtu.be/M7lc1UVf-VE" }] },
    playback: { ...state.playback, rev: 2, timeline: { ...state.playback.timeline, item: "i2", pos: 80 } } });
  const second = h.player;
  h.cbs.onError(5);
  await Promise.resolve();
  assert.notEqual(second, h.player);
  assert.equal(h.player.videoId, "M7lc1UVf-VE");
  assert.equal(h.player.time, 80);
  const ad = makeControllerHarness();
  await ad.controller.activate();
  const original = ad.player;
  ad.player.actualVideoId = "AD_VIDEO_ID";
  ad.controller.tick();
  ad.cbs.onError(5);
  assert.equal(ad.player, original);
  assert.match(ad.controller.error, /код 5/);
});
