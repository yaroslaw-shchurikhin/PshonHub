import test from "node:test";
import assert from "node:assert/strict";
import { createEpisodePicker } from "../public/src/episode_picker.js";
import { episodeLink } from "../public/src/episodes.js";

test("failed episode change cannot enqueue the original Kodik link", async t => {
  const selects = [];
  globalThis.document = { createElement(tag) {
    const node = { dataset: {}, append() {}, replaceChildren() {}, selectedIndex: 0 };
    if (tag === "select") selects.push(node);
    return node;
  }};
  globalThis.Option = class {};
  t.after(() => {
    delete globalThis.document;
    delete globalThis.Option;
  });
  const link = episodeLink("https://kodikplayer.com/serial/123/1234567890abcdef/720p?episode=2");
  const fetch = t.mock.method(globalThis, "fetch", async () => new Response(null, { status: 502 }));
  fetch.mock.mockImplementationOnce(async () => Response.json({
    title: "Test", episodes: [2, 3], episode: 2, voices: [{ name: "Dub", locator: link.locator }],
  }));
  const error = {};
  const add = t.mock.fn();
  const picker = createEpisodePicker({ form: { append() {} }, input: {}, submit: {}, error, add, enabled: () => true });
  await picker.choose(link);
  assert.equal(selects[0].value, "2");
  selects[0].value = "3";
  await selects[0].onchange();
  assert.equal(error.hidden, false);
  await picker.choose(link);
  assert.equal(add.mock.callCount(), 0);
});
