import assert from "node:assert/strict";
import test from "node:test";
import {
  applyMembers,
  applyPlayback,
  applyQueue,
  applyReload,
  applySnapshot,
  canControl,
  canEditQueue,
  canPlayOrNext,
  computePositionSec,
  createRoomState,
  getCurrentItem,
  getHumanMembers,
  serverSupports,
} from "../public/src/room_state.js";

test("room_state applies snapshot and respects monotonic revisions", () => {
  let state = createRoomState();
  state = applySnapshot(state, "m2", {
    room: "abc123",
    settings: { name: "Кино", has_password: true },
    members: [
      { id: "m1", name: "Ведущий", role: "owner", perms: { control: true, queue: true }, connected: true },
      { id: "m2", name: "Гость", role: "member", perms: { control: false, queue: false }, connected: true },
      { id: "c1", name: "Браузер", role: "member", perms: { control: false, queue: true }, connected: false, companion: true },
    ],
    statuses: [{ member: "m1", state: "playing" }, { member: "m2", state: "idle" }],
    queue: {
      rev: 3,
      items: [{ id: "i1", source: "youtube", locator: "abc", title: "Фильм", duration: 600, live: false }],
    },
    playback: {
      rev: 5,
      hold: "none",
      live: false,
      timeline: { item: "i1", paused: false, pos: 30, ref: 10000, rate: 1 },
    },
  });

  assert.equal(getHumanMembers(state).length, 2);
  assert.equal(getCurrentItem(state)?.title, "Фильм");

  // Устаревшие ревизии отбрасываются.
  const staleQueue = applyQueue(state, { rev: 2, items: [] });
  assert.equal(staleQueue.queue.items.length, 1);
  const stalePb = applyPlayback(state, { rev: 4, hold: "loading", timeline: { item: "", paused: true, pos: 0, ref: 0, rate: 1 } });
  assert.equal(stalePb.playback.rev, 5);

  // Удаление участника очищает его статус.
  const afterLeave = applyMembers(state, [state.members[0]]);
  assert.equal(afterLeave.statuses.length, 1);

  // Позиция продвигается по ref + elapsed * rate и ограничивается duration.
  assert.equal(computePositionSec(state, 15000, 0), 35);
  assert.equal(computePositionSec(state, 1000000, 0), 600);

  // Права и reload.
  assert.equal(canControl(state), false);
  assert.equal(canEditQueue(state), false);
  assert.equal(canPlayOrNext(state), false);

  const upgraded = applyMembers(state, [
    state.members[0],
    { id: "m2", name: "Гость", role: "member", perms: { control: true, queue: false }, connected: true },
  ]);
  assert.equal(canControl(upgraded), true);
  assert.equal(canEditQueue(upgraded), false);
  assert.equal(canPlayOrNext(upgraded), false);

  const reloaded = applyReload(upgraded, { item: "i1", by: "m1" });
  assert.equal(reloaded.reload.serial, 1);
  assert.equal(serverSupports(reloaded, "queue_update"), false);
});
