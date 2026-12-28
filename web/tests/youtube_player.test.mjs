import assert from "node:assert/strict";
import test from "node:test";
import { createYouTubeAdapter, loadYouTubeIframeApi } from "../public/src/youtube_player.js";

test("YouTube: timeout and script error both allow a fresh load after a channel switch", async t => {
  const scripts = [];
  const original = () => {};
  globalThis.onYouTubeIframeAPIReady = original;
  globalThis.document = {
    createElement() { return { remove() { scripts.splice(scripts.indexOf(this), 1); } }; },
    head: { append(script) { scripts.push(script); } },
  };
  t.after(() => {
    delete globalThis.document;
    delete globalThis.YT;
    delete globalThis.onYouTubeIframeAPIReady;
  });
  const slow = loadYouTubeIframeApi(1);
  assert.equal(loadYouTubeIframeApi(), slow);
  await assert.rejects(slow, /таймаут/);
  assert.equal(scripts.length, 0);
  assert.equal(globalThis.onYouTubeIframeAPIReady, original);
  const failed = loadYouTubeIframeApi();
  scripts[0].onerror();
  await assert.rejects(failed, /скрипт/);
  assert.equal(scripts.length, 0);
  const fresh = loadYouTubeIframeApi();
  assert.equal(scripts.length, 1);
  globalThis.YT = { Player: class {} };
  globalThis.onYouTubeIframeAPIReady();
  assert.equal(await fresh, globalThis.YT);
  assert.equal(globalThis.onYouTubeIframeAPIReady, original);
});

test("YouTube: pass the initial position once without another seek in onReady", async t => {
  const calls = [];
  let options;
  globalThis.YT = { Player: class {
    constructor(_mount, config) {
      options = config;
      queueMicrotask(() => config.events.onReady());
    }
    setVolume() {}
    unMute() {}
    pauseVideo() { calls.push("pause"); }
    seekTo(pos) { calls.push(pos); }
    destroy() {}
  } };
  globalThis.window = { location: { origin: "https://room.example" } };
  globalThis.document = { createElement: () => ({ style: {} }) };
  t.after(() => {
    delete globalThis.YT;
    delete globalThis.window;
    delete globalThis.document;
  });
  const player = await createYouTubeAdapter({ replaceChildren() {} }, { videoId: "aqz-KE-bpKQ", startSec: 310 });
  assert.equal(options.playerVars.start, 310);
  assert.deepEqual(calls, ["pause"]);
  player.seekTo(360);
  assert.deepEqual(calls, ["pause", 360]);
  player.destroy();
});
