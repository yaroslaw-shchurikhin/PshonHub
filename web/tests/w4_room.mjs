import { checkChannels } from "./w5_channels.mjs";
import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { mkdtemp, rm } from "node:fs/promises";
import { createServer } from "node:net";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { setTimeout as delay } from "node:timers/promises";
import { RoomClient } from "../public/src/room_client.js";
import { helloMsg } from "../public/src/protocol.js";
import { getCurrentItem } from "../public/src/room_state.js";

async function until(check, label) {
  for (let i = 0; i < 250; i++) {
    const value = check();
    if (value) return value;
    await delay(20);
  }
  throw Error("Timeout: " + label);
}

const socket = createServer().listen(0, "127.0.0.1");
await once(socket, "listening");
const port = socket.address().port;
socket.close();
await once(socket, "close");
const dir = await mkdtemp(join(tmpdir(), "ph-w4-"));
const server = spawn("build/src/pshonhub-server", [
  "--listen", "127.0.0.1", "--port", String(port), "--data-dir", dir, "--stun-port", "0",
], { stdio: "inherit" });
const wsUrl = "ws://127.0.0.1:" + port + "/ws";
const guests = [];
let host;
try {
  for (let i = 0; i < 100; i++) {
    try {
      const response = await fetch("http://127.0.0.1:" + port + "/health");
      await response.text();
      break;
    } catch { await delay(50); }
  }
  host = new WebSocket(wsUrl);
  await once(host, "open", { signal: AbortSignal.timeout(3000) });
  const messages = [];
  host.onmessage = event => messages.push(JSON.parse(event.data));
  const send = msg => host.send(JSON.stringify(msg));
  const wait = type => until(() => messages.find(m => m.type === type), type);
  send(helloMsg("Host"));
  await wait("welcome");
  send({ type: "create_room", name: "W4–W5", visibility: "private", everyone_controls: true });
  const roomId = (await wait("joined")).snapshot.room;
  async function guest(name) {
    const events = [];
    const client = new RoomClient({ wsUrl, roomId, onStream: msg => events.push(msg) });
    guests.push(client);
    client.join(name);
    await until(() => client.phase === "in_room", name);
    return { client, events };
  }
  const first = await guest("First");
  send({ type: "queue_add", mode: "play", items: [{
    source: "youtube", locator: "https://www.youtube.com/watch?v=aqz-KE-bpKQ", duration: 600,
  }] });
  const item = await until(() => getCurrentItem(first.client.state), "video");
  send({ type: "pause", item: item.id, pos: 73 });
  await until(() => first.client.state.playback.timeline.pos === 73, "pause");
  send({ type: "stream_start", name: "Screen", codec: "h264", audio: true, video: true });
  const { stream } = await wait("stream_started");
  await until(() => first.client.state.streams.length, "streams");
  assert.equal(getCurrentItem(first.client.state).id, item.id);
  send({ type: "queue_add", mode: "play", items: [{ source: "live", locator: "stream:" + stream }] });
  async function watch({ client, events }) {
    await until(() => getCurrentItem(client.state)?.source === "live", "live");
    const seq = client.watchStream(stream, [{ codec: "av1", hw: false }]);
    await until(() => events.some(m => m.type === "stream_session" && m.seq === seq), "session");
    send({ type: "stream_signal", stream, to: client.state.memberId, data: { type: "candidates", list: [], done: true } });
    await until(() => events.some(m => m.type === "stream_signal"), "signal");
  }
  await watch(first);
  const second = await guest("Late");
  await watch(second);
  const id = second.client.state.memberId;
  second.events.length = 0;
  second.client._ws.close();
  await until(() => second.client.phase === "reconnecting", "disconnect");
  second.client.reconnectNow();
  await until(() => second.client.phase === "in_room", "resume");
  assert.equal(second.client.state.memberId, id);
  await watch(second);
  send({ type: "stream_stop", stream });
  await until(() => guests.every(c => getCurrentItem(c.state)?.id === item.id &&
    c.state.playback.timeline.pos === 73), "return");
  async function showScreen() {
    const previous = first.client.state.streams[0]?.id;
    send({ type: "stream_start", name: "Screen", codec: "av1" });
    const next = await until(() => first.client.state.streams.find(s => s.id !== previous), "new stream");
    send({ type: "queue_add", mode: "play", items: [{ source: "live", locator: "stream:" + next.id }] });
    await until(() => guests.every(c => getCurrentItem(c.state)?.source === "live"), "switch");
    return next.id;
  }
  const manual = await showScreen();
  send({ type: "queue_play", item: item.id });
  await until(() => guests.every(c => getCurrentItem(c.state)?.id === item.id), "manual switch");
  send({ type: "stream_stop", stream: manual });
  await until(() => guests.every(c => c.state.queue.items.length === 1), "remove screen");
  assert.ok(guests.every(c => getCurrentItem(c.state)?.id === item.id));
  const last = await showScreen();
  send({ type: "queue_remove", item: item.id });
  await until(() => guests.every(c => c.state.queue.items.length === 1), "remove video");
  send({ type: "stream_stop", stream: last });
  await until(() => guests.every(c => !c.state.queue.items.length && !getCurrentItem(c.state)), "empty");
  assert.deepEqual(messages.filter(m => m.type === "error"), []);
  console.log("W4 OK: two guests, late join, resume, signaling, return at 73 s, manual switch, empty queue");
  await checkChannels(guests, until);
} finally {
  for (const guest of guests) guest.leave();
  host?.close();
  server.kill();
  if (server.exitCode === null && !server.signalCode) await once(server, "exit");
  await rm(dir, { recursive: true, force: true });
}
