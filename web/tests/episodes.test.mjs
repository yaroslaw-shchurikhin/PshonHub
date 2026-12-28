import test from "node:test";
import assert from "node:assert/strict";
import { catalog } from "../episodes.mjs";
import { episodeLink, episodeItem, episodeForItem } from "../public/src/episodes.js";
import { parseWebMediaInput } from "../public/src/media_input.js";
import { createKodikPlayer } from "../public/src/kodik_player.js";

const anime = "https://animego.me/anime/series-3805";
const direct = "https://kodikplayer.com/seria/1675599/36c4342e79ef0bebd736e003e4a59549/720p";

test("W6: canonical episode links discard tracking data, reject unrelated paths and origins", () => {
  assert.deepEqual(parseWebMediaInput("animego.me/anime/series-3805#ep=2").episode, {
    anime: true, episode: 2, locator: anime + "?episode=2",
  });
  const clean = episodeLink(direct + "?token=private&translations=false&min_age=16#private");
  assert.equal(clean.locator, direct + "?min_age=16");
  assert.equal(episodeForItem({ source: "kodik", locator: anime + "?episode=2" }).episode, 2);
  assert.equal(episodeForItem({ source: "web", locator: direct }), null);
  for (const invalid of ["https://127.0.0.1/anime/a-123", anime.replace(".me", ".me.invalid"),
    anime.replace("//", "//user@"), anime.replace(".me", ".me:8787"), direct.replace(".com", ".com.evil"),
    direct.replace("seria", "admin"), "https://kodikplayer.com/seria/1/short", "file:///etc/hosts"]) {
    assert.equal(episodeLink(invalid), null, invalid);
  }
});

test("W6: resolve the selected AnimeGO episode, preserve voice and age, reject unknown episodes", async () => {
  const fixtures = new Map([
    [anime, '<meta property="og:title" content="Тест смотреть онлайн"><div data-anime-player-loader-url-value="/player/3805">'],
    ["https://animego.me/player/3805", '<div data-episode="12" data-episode-number="2"><div data-episode-number="1" data-episode="11">'],
    ["https://animego.me/player/videos/12", '<button data-player="https://other.invalid/file" data-translation-id="1">' +
      '<button data-player="' + direct + '?translations=false&amp;min_age=16" data-translation-id="1" data-translation-title="AniDUB">'],
  ]);
  const load = url => { assert.ok(fixtures.has(url)); return fixtures.get(url); };
  const result = await catalog(episodeLink(anime), 2, load);
  assert.deepEqual(result.episodes, [1, 2]);
  assert.equal(result.voices.length, 1);
  assert.deepEqual(episodeItem(result, result.voices[0]), {
    source: "kodik", title: "Тест · Серия 2 · AniDUB", author: "AniDUB",
    locator: direct + "?min_age=16", duration: 0, live: false,
  });
  await assert.rejects(catalog(episodeLink(anime), 3, load), /Unknown episode/);
  await assert.rejects(catalog(episodeLink(anime), 1, () => '<div data-anime-player-loader-url-value="//example.org">'), /No player/);
});

test("W6: a serial keeps season and episode when changing the dub", async () => {
  const serial = direct.replace("/seria/", "/serial/") + "?season=2&episode=7";
  const result = await catalog(episodeLink(serial), 7, () =>
    '<option data-media-type="serial" data-media-id="99" data-media-hash="abcdefgh12345678" data-title="Voice">' +
    '<option data-hash="abcd" value="7"><option data-hash="bcde" value="8">');
  assert.deepEqual(result.episodes, [7, 8]);
  assert.equal(result.voices[1].locator, "https://kodikplayer.com/serial/99/abcdefgh12345678/720p?season=2&episode=7");
});

test("W6: accept only the selected iframe, relay Kodik commands and remove listeners on switch", t => {
  const sent = [], received = [];
  let listener;
  const source = { postMessage: (data, origin) => sent.push([data.value, origin]) };
  const frame = { contentWindow: source, remove() { this.removed = true; } };
  globalThis.document = { createElement: () => frame };
  globalThis.window = {
    addEventListener(type, cb) { listener = cb; },
    removeEventListener(type, cb) { assert.equal(listener, cb); listener = null; },
  };
  t.after(() => { delete globalThis.window; delete globalThis.document; });
  const player = createKodikPlayer({ replaceChildren() {} }, episodeLink(direct), {
    volume: 35, muted: true, onReady: () => received.push("ready"), onAdvertEnd: () => received.push("ads"),
    onStateChange: s => received.push(s), onSeek: v => received.push(v), onError: assert.fail,
  });
  const origin = "https://kodikplayer.com";
  const receive = (key, value, overrides) => listener({ source, origin, data: { key: "kodik_player_" + key, value }, ...overrides });
  try {
    receive("play", null, { origin: "https://other.invalid" });
    receive("play", null, { source: {} });
    assert.deepEqual(received, []);
    receive("duration_update", 1422.5);
    receive("play");
    assert.deepEqual(sent[0], [{ method: "volume", volume: 0.35 }, origin]);
    assert.equal(sent[1][0].method, "mute");
    player.seekTo(60);
    assert.deepEqual(sent.at(-1), [{ method: "seek", seconds: 60 }, origin]);
    receive("seek", { time: 72 });
    receive("time_update", -1);
    assert.equal(player.getCurrentTime(), 72);
    assert.equal(player.getDuration(), 1422.5);
    receive("advert_ended");
    receive("video_ended");
    receive("video_ended");
    assert.deepEqual(received, ["ready", 72, "ads", 0]);
  } finally {
    player.destroy();
  }
  assert.ok(frame.removed);
  assert.equal(listener, null);
});
