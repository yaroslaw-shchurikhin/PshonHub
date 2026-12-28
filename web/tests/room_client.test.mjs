import assert from "node:assert/strict";
import test from "node:test";
import { RoomClient } from "../public/src/room_client.js";

function createHarness() {
  const sockets = [];
  const storageMap = new Map();
  const localMap = new Map();
  let nextTimerId = 1;
  const timersMap = new Map();
  let nowMs = 1000;

  class FakeWebSocket {
    constructor(url) {
      this.url = url;
      this.readyState = 0;
      this.sent = [];
      this.closed = false;
      sockets.push(this);
    }
    send(data) {
      this.sent.push(JSON.parse(data));
    }
    close() {
      this.readyState = 3;
      this.closed = true;
    }
    triggerOpen() {
      this.readyState = 1;
      this.onopen?.();
    }
    triggerMessage(obj) {
      this.onmessage?.({ data: JSON.stringify(obj) });
    }
    triggerClose() {
      this.readyState = 3;
      this.onclose?.();
    }
  }

  const storage = {
    getItem: (k) => (storageMap.has(k) ? storageMap.get(k) : null),
    setItem: (k, v) => storageMap.set(k, String(v)),
    removeItem: (k) => storageMap.delete(k),
  };
  const local = {
    getItem: (k) => (localMap.has(k) ? localMap.get(k) : null),
    setItem: (k, v) => localMap.set(k, String(v)),
  };
  const timers = {
    setTimeout: (fn, ms) => {
      const id = nextTimerId++;
      timersMap.set(id, { fn, ms, interval: false });
      return id;
    },
    clearTimeout: (id) => timersMap.delete(id),
    setInterval: (fn, ms) => {
      const id = nextTimerId++;
      timersMap.set(id, { fn, ms, interval: true });
      return id;
    },
    clearInterval: (id) => timersMap.delete(id),
  };

  function flushTimeouts() {
    for (const [id, entry] of [...timersMap.entries()]) {
      if (!entry.interval) {
        timersMap.delete(id);
        entry.fn();
      }
    }
  }

  return { sockets, storageMap, FakeWebSocket, storage, local, timers, flushTimeouts, setNow: (v) => { nowMs = v; }, now: () => nowMs };
}

function snapshotPayload(room = "r1", extra = {}) {
  return {
    room,
    settings: { name: "Кино", has_password: false, visibility: "private", ...extra.settings },
    members: extra.members || [{ id: "m1", name: "Саша", role: "member", perms: { control: false, queue: false }, connected: true }],
    statuses: [],
    queue: extra.queue || { items: [], rev: 1 },
    playback: extra.playback || { timeline: { item: "", paused: true, pos: 0, ref: 0, rate: 1 }, hold: "none", rev: 1, live: false },
  };
}

test("RoomClient handles open join, password errors, room_not_found, and connection_failed", () => {
  const h = createHarness();
  let view = null;
  const client = new RoomClient({
    wsUrl: "wss://example.com/ws",
    roomId: "r1",
    WebSocketCtor: h.FakeWebSocket,
    storage: h.storage,
    local: h.local,
    timers: h.timers,
    now: h.now,
    onChange: (v) => { view = v; },
  });

  client.start();
  assert.equal(view.phase, "join");
  // Проба публичных комнат обнаруживает has_password: true.
  const probeWs = h.sockets.shift();
  probeWs.triggerOpen();
  probeWs.triggerMessage({ type: "welcome", protocol: 1 });
  probeWs.triggerMessage({ type: "room_list", rooms: [{ id: "r1", has_password: true }] });
  assert.equal(view.passwordRequired, true);

  // Неверный пароль.
  client.join("Саша", "bad");
  const ws1 = h.sockets.shift();
  ws1.triggerOpen();
  assert.equal(ws1.sent[0].type, "hello");
  ws1.triggerMessage({ type: "welcome", protocol: 1 });
  const joinMsg = ws1.sent.find((m) => m.type === "join_room");
  assert.ok(joinMsg);
  assert.equal(joinMsg.password, "bad");
  ws1.triggerMessage({ type: "error", code: "wrong_password", message: "wrong password" });
  assert.equal(view.phase, "join");
  assert.equal(view.error.kind, "wrong_password");

  // Комната не найдена.
  client.join("Саша", "good");
  const ws2 = h.sockets.shift();
  ws2.triggerOpen();
  ws2.triggerMessage({ type: "welcome", protocol: 1 });
  ws2.triggerMessage({ type: "error", code: "room_not_found", message: "room not found" });
  assert.equal(view.error.kind, "room_not_found");

  // Потеря связи до входа.
  client.join("Саша", "good");
  const ws3 = h.sockets.shift();
  ws3.triggerClose();
  assert.equal(view.phase, "join");
  assert.equal(view.error.kind, "connection_failed");
});

test("RoomClient resumes without duplicate member, applies fresh snapshot, and clears on leave or resume_failed", () => {
  const h = createHarness();
  let view = null;
  const client = new RoomClient({
    wsUrl: "wss://example.com/ws",
    roomId: "r1",
    WebSocketCtor: h.FakeWebSocket,
    storage: h.storage,
    local: h.local,
    timers: h.timers,
    now: h.now,
    onChange: (v) => { view = v; },
  });

  client.start();
  h.sockets.shift(); // probe
  client.join("Саша", "");
  const ws1 = h.sockets.shift();
  ws1.triggerOpen();
  ws1.triggerMessage({ type: "welcome", protocol: 1 });
  ws1.triggerMessage({ type: "joined", member_id: "m1", token: "tok1", snapshot: snapshotPayload("r1") });
  assert.equal(view.phase, "in_room");
  assert.equal(view.commandsEnabled, true);

  // Обрыв связи -> reconnecting, команды отключены и не буферизуются.
  ws1.triggerClose();
  assert.equal(view.phase, "reconnecting");
  assert.equal(view.commandsEnabled, false);
  assert.equal(client.pause("i1", 10), false);
  assert.equal(client.queueAdd([{ source: "youtube", locator: "https://www.youtube.com/watch?v=aqz-KE-bpKQ", title: "", duration: 0, live: false }], "end"), false);

  // Таймер переподключения открывает новый WS и шлёт resume, а не join_room.
  h.flushTimeouts();
  const ws2 = h.sockets.shift();
  ws2.triggerOpen();
  ws2.triggerMessage({ type: "welcome", protocol: 1 });
  const resume1 = ws2.sent.find((m) => m.type === "resume");
  assert.ok(resume1);
  assert.equal(resume1.member_id, "m1");
  assert.equal(resume1.token, "tok1");

  ws2.triggerMessage({
    type: "joined",
    member_id: "m1",
    token: "tok1",
    snapshot: snapshotPayload("r1", {
      queue: { rev: 2, items: [{ id: "i9", source: "youtube", locator: "xyz", title: "Новое", duration: 120, live: false }] },
    }),
  });
  assert.equal(view.phase, "in_room");
  assert.equal(view.state.queue.items.length, 1);

  // Явный выход шлёт leave_room и чистит сессию.
  client.leave();
  assert.ok(ws2.sent.some((m) => m.type === "leave_room"));
  assert.equal(view.phase, "left");
  assert.equal(h.storageMap.size, 0);

  // Перезагрузка вкладки с сохранённой сессией сразу делает resume, а при resume_failed возвращает к входу.
  h.storage.setItem("pshonhub_web_session_r1", JSON.stringify({ room: "r1", memberId: "m1", token: "old", name: "Саша" }));
  client.start();
  const ws3 = h.sockets.shift();
  ws3.triggerOpen();
  ws3.triggerMessage({ type: "welcome", protocol: 1 });
  assert.ok(ws3.sent.some((m) => m.type === "resume"));
  ws3.triggerMessage({ type: "error", code: "resume_failed", message: "cannot resume membership" });
  assert.equal(view.phase, "join");
  assert.equal(view.error.kind, "resume_failed");
  assert.equal(h.storageMap.size, 0);
});
