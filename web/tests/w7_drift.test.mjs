import test from "node:test";
import assert from "node:assert/strict";
import { measure } from "./w7_drift.mjs";

const row = (n, drift = 1) => [1000 * n, 3, ["vod", n, 720, false], ["vod", n + drift, 720, false]];
test("W7: exactly 95 percent with the first sample in range", () => {
  const rows = Array.from({ length: 600 }, (_, i) => row(i, i >= 570 ? 2 : 1));
  assert.equal(measure(rows, 0, "vod", 2).passed, true);
  rows[0] = row(0, 1.01);
  rows[599] = row(599, 1);
  assert.equal(measure(rows, 0, "vod", 2).passed, false);
});

test("W7: missing, stalled, paused and wrong source samples count against the full window", () => {
  const rows = [row(0), row(0), [1000, ...row(0).slice(1)], row(2), row(3), row(4)];
  rows[3][2][3] = true;
  rows[4][3][0] = "other";
  rows[5][3] = null;
  const r = measure(rows, 0, "vod", 2, 6);
  assert.deepEqual([r.within, r.invalid, r.missing, r.passed], [1, 4, 1, false]);
});
