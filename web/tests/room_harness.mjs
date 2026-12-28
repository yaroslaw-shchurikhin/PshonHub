import http from "node:http";
import net from "node:net";
import { setTimeout as wait } from "node:timers/promises";

export function getFreePort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.listen(0, "127.0.0.1", () => {
      const { port } = srv.address();
      srv.close(() => resolve(port));
    });
    srv.on("error", reject);
  });
}

export async function waitForHealth(port) {
  for (let i = 0; i < 40; i++) {
    const ok = await new Promise((resolve) => {
      const req = http.get(`http://127.0.0.1:${port}/health`, (res) => {
        res.resume();
        resolve(res.statusCode === 200);
      });
      req.on("error", () => resolve(false));
    });
    if (ok) return;
    await wait(100);
  }
  throw new Error("pshonhub-server health timeout");
}

export class HostClient {
  constructor(wsUrl, name = "Ведущий") {
    this.wsUrl = wsUrl;
    this.name = name;
    this.ws = null;
    this.memberId = "";
    this.members = [];
    this.statuses = [];
    this.queue = { items: [], rev: 0 };
    this.playback = null;
    this.settings = null;
    this._waiters = [];
  }

  connect() {
    return new Promise((resolve, reject) => {
      const ws = new WebSocket(this.wsUrl);
      this.ws = ws;
      ws.onerror = () => reject(new Error("Host WS error"));
      ws.onopen = () => {
        ws.send(JSON.stringify({ type: "hello", protocol: 1, client: "pshonhub/1.5.1", name: this.name }));
      };
      ws.onmessage = (ev) => {
        const m = JSON.parse(ev.data);
        if (m.type === "welcome") resolve(m);
        if (m.type === "joined") {
          this.memberId = m.member_id;
          this.members = m.snapshot.members;
          this.statuses = m.snapshot.statuses || [];
          this.queue = m.snapshot.queue;
          this.playback = m.snapshot.playback;
          this.settings = m.snapshot.settings;
        } else if (m.type === "members") {
          this.members = m.members;
        } else if (m.type === "member_status") {
          this.statuses = this.statuses.filter((s) => s.member !== m.status.member);
          this.statuses.push(m.status);
        } else if (m.type === "queue") {
          this.queue = m.queue;
        } else if (m.type === "playback") {
          this.playback = m.playback;
        } else if (m.type === "settings") {
          this.settings = m.settings;
        }
        for (const w of [...this._waiters]) {
          if (w.pred(m)) {
            this._waiters = this._waiters.filter((x) => x !== w);
            w.resolve(m);
          }
        }
      };
    });
  }

  waitFor(pred, ms = 10000) {
    return new Promise((resolve, reject) => {
      const t = setTimeout(() => {
        this._waiters = this._waiters.filter((x) => x !== entry);
        reject(new Error("Host waitFor timeout"));
      }, ms);
      const entry = {
        pred,
        resolve: (m) => {
          clearTimeout(t);
          resolve(m);
        },
      };
      this._waiters.push(entry);
    });
  }

  send(obj) {
    this.ws.send(JSON.stringify(obj));
  }

  reportReady(itemId, rev) {
    this.send({
      type: "status",
      status: { state: "ready", item: itemId, pos: 0, rev, rtt: 5, drift: 0 },
    });
  }

  close() {
    this.ws?.close();
  }
}
