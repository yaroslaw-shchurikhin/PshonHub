import assert from "node:assert/strict";
import test from "node:test";
import { ClockSync } from "../public/src/clock_sync.js";

test("ClockSync picks minimum RTT sample, smooths small shifts, and jumps on large shifts", () => {
  const cs = new ClockSync();
  assert.equal(cs.synced, false);

  // Первый замер: t0=1000, t3=1040 -> rtt=40, mid=1020, server=5020 -> offset=4000
  cs.addSample(1000, 5020 * 1000, 1040);
  assert.equal(cs.synced, true);
  assert.equal(cs.rttMs, 40);
  assert.equal(cs.offsetMs, 4000);

  // Замер с большим RTT (200 мс) не должен перебивать лучший замер с rtt=40.
  cs.addSample(2000, 6200 * 1000, 2200);
  assert.equal(cs.rttMs, 40);
  assert.equal(cs.offsetMs, 4000);

  // Замер с меньшим RTT (20 мс) и малым сдвигом (+8 мс) сглаживается.
  cs.addSample(3000, 7018 * 1000, 3020);
  assert.equal(cs.rttMs, 20);
  assert.ok(cs.offsetMs > 4000 && cs.offsetMs < 4008);

  // Большой скачок (>= 20 мс) принимается сразу.
  cs.addSample(4000, 8510 * 1000, 4020);
  assert.equal(cs.offsetMs, 4500);
  assert.equal(cs.serverNowMs(1000), 5500);
});
