import assert from "node:assert/strict";
import test from "node:test";
import { DriftController } from "../public/src/drift_controller.js";

test("DriftController handles deadband, fine rate correction, seek cooldown, and paused alignment", () => {
  const dc = new DriftController();

  // В пределах зоны нечувствительности (< 0.35 с) — без действий.
  for (let i = 0; i < 3; i++) {
    assert.deepEqual(
      dc.evaluate({ localPos: 10.2, expectedPos: 10.0, roomRate: 1, currentRate: 1, availableRates: [0.95, 1, 1.05], nowMs: 1000 + i * 250 }),
      { action: "none" },
    );
  }

  // Умеренный дрейф (0.5 с) при наличии точной скорости -> коррекция скорости.
  let res = { action: "none" };
  for (let i = 0; i < 3; i++) {
    res = dc.evaluate({ localPos: 20.5, expectedPos: 20.0, roomRate: 1, currentRate: 1, availableRates: [0.95, 1, 1.05], nowMs: 2000 + i * 250 });
  }
  assert.deepEqual(res, { action: "rate", rate: 0.95 });

  // Большой дрейф (>= 0.9 с без тонкой скорости) -> перемотка с упреждением и cooldown.
  dc.reset();
  for (let i = 0; i < 3; i++) {
    res = dc.evaluate({ localPos: 10, expectedPos: 12, roomRate: 1, currentRate: 1, availableRates: [1], nowMs: 5000 + i * 250 });
  }
  assert.equal(res.action, "seek");
  assert.ok(res.target >= 12);

  // Сразу после перемотки замеры игнорируются.
  assert.deepEqual(
    dc.evaluate({ localPos: 10, expectedPos: 15, roomRate: 1, currentRate: 1, availableRates: [1], nowMs: 5800 }),
    { action: "none" },
  );

  // На паузе выравнивание при расхождении > 0.5 с.
  assert.equal(dc.checkPausedAlignment(10, 10.2), null);
  assert.equal(dc.checkPausedAlignment(10, 11.0), 11.0);
});
