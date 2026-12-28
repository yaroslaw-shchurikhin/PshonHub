import assert from "node:assert/strict";
import test from "node:test";
import { createUI } from "../public/src/ui.js";
import { createRoomState } from "../public/src/room_state.js";

test("W5: queue form, local controls, retry and permissions across channel changes", t => {
  const nodes = [];
  function element() {
    const node = {
      dataset: {}, hidden: false, setAttribute() {},
      append(...children) {
        for (const child of children) if (typeof child === "object") child.parentElement = this;
      },
      replaceChildren(...children) { this.append(...children); },
    };
    nodes.push(node);
    return node;
  }
  globalThis.document = { createElement: element, body: { classList: { add() {} } } };
  t.after(() => { delete globalThis.document; });
  const byId = id => nodes.find(n => n.dataset.testid === id);
  const state = createRoomState();
  state.memberId = "guest";
  state.members = [{ id: "guest", perms: { control: true, queue: true } }];
  let retries = 0;
  const ui = createUI(element(), {
    onQueueAdd(item) {
      state.queue.items.push({ ...item, id: item.locator });
      return true;
    },
    onRetryPlayer() { retries++; },
  });
  const render = () => ui.render({ phase: "in_room", state, commandsEnabled: true, serverOffsetMs: 0 });
  render();
  for (const link of ["twitch.tv/chan", "kick.com/chan", "youtu.be/aqz-KE-bpKQ"]) {
    byId("queue-url-input").value = link;
    byId("queue-add-form").onsubmit({ preventDefault() {} });
    assert.equal(byId("queue-url-input").value, "");
    const item = state.queue.items.at(-1);
    state.playback.timeline.item = item.id;
    state.playback.live = item.live;
    render();
    ui.updatePlaybackView({ activated: true, playable: true, channelLoaded: item.live, volume: 70 });
    for (const id of ["play-pause-btn", "seek-back-btn", "seek-fwd-btn", "mute-btn", "volume-slider"]) {
      assert.equal(byId(id).hidden, item.live);
    }
    assert.equal(byId("seek-bar").parentElement.hidden, item.live);
    assert.equal(byId("retry-channel").hidden, !item.live);
    assert.equal(byId("next-btn").disabled, false);
    if (item.live) {
      assert.equal(byId("open-youtube").hidden, true);
      assert.match(byId("now-title").textContent, link.startsWith("kick") ? /^Kick/ : /^Twitch/);
      byId("retry-channel").onclick();
      state.members[0].perms.queue = false;
      render();
      assert.equal(byId("next-btn").disabled, true);
      assert.equal(byId("queue-add-form").hidden, true);
      assert.equal(byId("retry-channel").hidden, false);
      state.members[0].perms.queue = true;
      render();
    }
  }
  assert.equal(retries, 2);
  ui.updatePlaybackView({ activated: true, error: "YouTube 5" });
  assert.equal(byId("now-status").textContent, "Ошибка воспроизведения");
  assert.equal(byId("player-error-overlay").hidden, false);
  assert.equal(byId("open-youtube").hidden, false);
  assert.equal(byId("open-youtube").href, "https://www.youtube.com/watch?v=aqz-KE-bpKQ");
  assert.equal(byId("open-youtube").rel, "noopener noreferrer");
  ui.updatePlaybackView({ activated: true, error: "" });
  assert.equal(byId("open-youtube").hidden, true);
  assert.notEqual(byId("now-status").textContent, "Ошибка воспроизведения");
});
