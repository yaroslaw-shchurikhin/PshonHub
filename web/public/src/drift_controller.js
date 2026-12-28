// Регулятор дрейфа воспроизведения, адаптированный под YouTube IFrame API.
const DEADBAND_SEC = 0.35;
const HYSTERESIS_SEC = 0.15;
const SEEK_THRESHOLD_WITH_FINE_RATE_SEC = 1.5;
const SEEK_THRESHOLD_NO_FINE_RATE_SEC = 0.9;
const IGNORE_AFTER_SEEK_MS = 1200;
const SEEK_COOLDOWN_MS = 3500;
const PAUSED_TOLERANCE_SEC = 0.5;
const MEDIAN_WINDOW = 3;

function median(values) {
  const sorted = [...values].sort((a, b) => a - b);
  return sorted[Math.floor(sorted.length / 2)];
}

export class DriftController {
  constructor() {
    this.reset();
  }

  reset() {
    this.samples = [];
    this.correctingRate = false;
    this.ignoreUntilMs = 0;
    this.lastSeekMs = -Infinity;
    this.awaitingSeekSettle = false;
    this.seekTargetExpected = 0;
    this.seekLeadSec = 0.25;
  }

  notifyExternalSeek(nowMs) {
    this.samples = [];
    this.ignoreUntilMs = nowMs + IGNORE_AFTER_SEEK_MS;
    this.awaitingSeekSettle = false;
  }

  checkPausedAlignment(localPos, targetPos) {
    if (!Number.isFinite(localPos) || !Number.isFinite(targetPos)) {
      return null;
    }
    if (Math.abs(localPos - targetPos) > PAUSED_TOLERANCE_SEC) {
      return Math.max(0, targetPos);
    }
    return null;
  }

  evaluate({
    localPos,
    expectedPos,
    roomRate = 1.0,
    currentRate = 1.0,
    availableRates = [1],
    nowMs,
  }) {
    if (nowMs < this.ignoreUntilMs) {
      return { action: "none" };
    }

    const drift = localPos - expectedPos;
    if (this.awaitingSeekSettle) {
      this.awaitingSeekSettle = false;
      const err = expectedPos - localPos;
      const measured = Math.max(0, Math.min(1.0, this.seekLeadSec + err));
      this.seekLeadSec = this.seekLeadSec * 0.7 + measured * 0.3;
    }

    this.samples.push(drift);
    if (this.samples.length > MEDIAN_WINDOW) {
      this.samples.shift();
    }
    if (this.samples.length < MEDIAN_WINDOW) {
      return { action: "none" };
    }

    const d = median(this.samples);
    const absD = Math.abs(d);
    const threshold = this.correctingRate ? HYSTERESIS_SEC : DEADBAND_SEC;

    if (absD < threshold) {
      this.correctingRate = false;
      if (Math.abs(currentRate - roomRate) > 0.001) {
        return { action: "rate", rate: roomRate };
      }
      return { action: "none" };
    }

    const desiredFine = Math.max(0.25, Math.min(4.0, roomRate * (1 - d / 3.0)));
    const fineRate = availableRates.find(
      (r) => Math.abs(r - roomRate) > 0.005 && Math.abs(r - desiredFine) <= 0.12 && (d > 0 ? r < roomRate : r > roomRate),
    );

    const seekThreshold = fineRate ? SEEK_THRESHOLD_WITH_FINE_RATE_SEC : SEEK_THRESHOLD_NO_FINE_RATE_SEC;

    if (absD >= seekThreshold && nowMs - this.lastSeekMs >= SEEK_COOLDOWN_MS) {
      this.correctingRate = false;
      this.samples = [];
      this.lastSeekMs = nowMs;
      this.ignoreUntilMs = nowMs + IGNORE_AFTER_SEEK_MS;
      this.awaitingSeekSettle = true;
      const target = Math.max(0, expectedPos + this.seekLeadSec);
      return { action: "seek", target, rate: roomRate };
    }

    if (fineRate) {
      this.correctingRate = true;
      if (Math.abs(currentRate - fineRate) > 0.001) {
        return { action: "rate", rate: fineRate };
      }
      return { action: "none" };
    }

    return { action: "none" };
  }
}
