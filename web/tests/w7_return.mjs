import assert from "node:assert/strict";
import { HostClient } from "./room_harness.mjs";

const url = new URL(process.argv[2]);
if (!["ws:", "wss:"].includes(url.protocol)) throw Error("Expected a WebSocket endpoint");
const host = new HostClient(url.href, "W7");
async function request(command, type, predicate = () => true) {
  const reply = host.waitFor(m => m.type === "error" || (m.type === type && predicate(m)));
  host.send(command);
  const event = await reply;
  if (event.type === "error") throw Error(event.code);
  return event;
}
async function ready() {
  const { timeline, rev } = host.playback;
  return (await request({ type: "status", status: {
    item: timeline.item, rev, state: "ready", pos: timeline.pos, rtt: 1, drift: 0,
  } }, "playback", m => m.playback.hold === "none")).playback.timeline;
}

try {
  await host.connect();
  await request({ type: "create_room", name: "W7 return", visibility: "private" }, "joined");
  await request({ type: "queue_add", mode: "play", items: [{
    source: "youtube", locator: "https://www.youtube.com/watch?v=aqz-KE-bpKQ", duration: 634,
  }] }, "playback");
  const video = await ready();
  assert.equal(video.paused, false);
  await request({ type: "pause", item: video.item, pos: 73 }, "playback");
  const { stream } = await request({ type: "stream_start", name: "W7", codec: "h264", audio: true }, "stream_started");
  await request({ type: "queue_add", mode: "play", items: [{ source: "live", locator: "stream:" + stream }] }, "playback");
  const screen = await ready();
  assert.notEqual(screen.item, video.item);
  await request({ type: "stream_stop", stream }, "playback");
  const restored = await ready();
  console.log("Return", { pos: restored.pos, paused: restored.paused });
  assert.equal(restored.item, video.item);
  assert.equal(restored.pos, 73);
  assert.equal(restored.paused, true);
} finally {
  if (host.ws?.readyState === WebSocket.OPEN) host.send({ type: "leave_room" });
  host.close();
}
