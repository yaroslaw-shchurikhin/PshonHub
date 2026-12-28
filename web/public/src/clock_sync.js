// NTP-фильтр оценки серверного времени по серии замеров ping/pong.
const WINDOW_SIZE = 16;
const SMOOTH_THRESHOLD_MS = 20;
const ALPHA = 0.25;

export class ClockSync {
  constructor() {
    this.reset();
  }

  reset() {
    this.samples = [];
    this.offsetMs = 0;
    this.rttMs = 0;
    this.synced = false;
  }

  addSample(t0Ms, serverTimeUs, t3Ms) {
    const serverMs = Number(serverTimeUs) / 1000;
    if (!Number.isFinite(t0Ms) || !Number.isFinite(serverMs) || !Number.isFinite(t3Ms)) {
      return;
    }
    const rtt = Math.max(0, t3Ms - t0Ms);
    const offset = serverMs - (t0Ms + rtt / 2);

    this.samples.push({ rtt, offset });
    if (this.samples.length > WINDOW_SIZE) {
      this.samples.shift();
    }

    let best = this.samples[0];
    for (const s of this.samples) {
      if (s.rtt <= best.rtt) {
        best = s;
      }
    }

    this.rttMs = best.rtt;
    if (!this.synced || Math.abs(best.offset - this.offsetMs) >= SMOOTH_THRESHOLD_MS) {
      this.offsetMs = best.offset;
    } else {
      this.offsetMs = this.offsetMs * (1 - ALPHA) + best.offset * ALPHA;
    }
    this.synced = true;
  }

  serverNowMs(localNowMs) {
    return localNowMs + this.offsetMs;
  }
}
