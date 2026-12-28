import assert from "node:assert/strict";
import test from "node:test";
import { parseRoomLocation, safeHttpUrl, wsUrlForLocation } from "../public/src/url.js";

test("parseRoomLocation accepts valid /r/<id> paths and normalizes id", () => {
  assert.deepEqual(parseRoomLocation("/r/1e81590d02b5"), { ok: true, roomId: "1e81590d02b5" });
  assert.deepEqual(parseRoomLocation("/r/ABC123def/"), { ok: true, roomId: "abc123def" });
});

test("parseRoomLocation rejects invalid or non-room paths", () => {
  for (const bad of ["/", "/r/", "/r/bad!id", "/r/a/b", "/other/123", "", null]) {
    assert.deepEqual(parseRoomLocation(bad), { ok: false, reason: "invalid_link" });
  }
});

test("wsUrlForLocation derives wss/ws from current host", () => {
  assert.equal(
    wsUrlForLocation({ protocol: "https:", host: "pshonhub.mooo.com" }),
    "wss://pshonhub.mooo.com/ws",
  );
  assert.equal(
    wsUrlForLocation({ protocol: "http:", host: "127.0.0.1:8080" }),
    "ws://127.0.0.1:8080/ws",
  );
});

test("safeHttpUrl accepts http(s) and rejects javascript/data", () => {
  assert.equal(safeHttpUrl("https://i.ytimg.com/vi/x/hq.jpg"), "https://i.ytimg.com/vi/x/hq.jpg");
  assert.equal(safeHttpUrl("javascript:alert(1)"), null);
  assert.equal(safeHttpUrl("data:text/html,hi"), null);
  assert.equal(safeHttpUrl(""), null);
});
