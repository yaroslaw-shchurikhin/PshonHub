import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import fs from "node:fs";
import http from "node:http";
import net from "node:net";
import path from "node:path";
import { setTimeout as wait } from "node:timers/promises";
import { fileURLToPath, pathToFileURL } from "node:url";
import { startProxyServer } from "../dev-server.mjs";

const puppeteerMod = process.env.PUPPETEER_CORE_PATH
  ? pathToFileURL(process.env.PUPPETEER_CORE_PATH).href
  : "puppeteer-core";
const { default: puppeteer } = await import(puppeteerMod);

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const SERVER_BIN = process.env.PSHONHUB_SERVER_BIN || path.join(ROOT, "build/src/pshonhub-server");
const SHOTS_DIR = process.env.W2_SHOTS_DIR || "/tmp/ph-w2-shots";

function getFreePort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.listen(0, "127.0.0.1", () => {
      const { port } = srv.address();
      srv.close(() => resolve(port));
    });
    srv.on("error", reject);
  });
}

async function waitForHealth(port) {
  for (let i = 0; i < 40; i++) {
    try {
      const ok = await new Promise((resolve) => {
        const req = http.get(`http://127.0.0.1:${port}/health`, (res) => {
          res.resume();
          resolve(res.statusCode === 200);
        });
        req.on("error", () => resolve(false));
      });
      if (ok) return;
    } catch {
      // retry
    }
    await wait(100);
  }
  throw new Error("pshonhub-server health timeout");
}

class HostClient {
  constructor(wsUrl, name = "Ведущий") {
    this.wsUrl = wsUrl;
    this.name = name;
    this.ws = null;
    this.welcome = null;
    this.joined = null;
    this.members = [];
    this.queue = { items: [], rev: 0 };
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
        const msg = JSON.parse(ev.data);
        if (msg.type === "welcome") {
          this.welcome = msg;
          resolve(msg);
        } else if (msg.type === "joined") {
          this.joined = msg;
          this.members = msg.snapshot.members;
          this.queue = msg.snapshot.queue;
        } else if (msg.type === "members") {
          this.members = msg.members;
        } else if (msg.type === "queue") {
          this.queue = msg.queue;
        }
        for (const w of [...this._waiters]) {
          if (w.pred(msg)) {
            this._waiters = this._waiters.filter((x) => x !== w);
            w.resolve(msg);
          }
        }
      };
    });
  }

  waitFor(pred, timeoutMs = 8000) {
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this._waiters = this._waiters.filter((x) => x !== entry);
        reject(new Error("Host waitFor timeout"));
      }, timeoutMs);
      const entry = {
        pred,
        resolve: (m) => {
          clearTimeout(timer);
          resolve(m);
        },
      };
      this._waiters.push(entry);
    });
  }

  send(obj) {
    this.ws.send(JSON.stringify(obj));
  }

  close() {
    this.ws?.close();
  }
}

async function rawWsConnect(url, headers = {}) {
  const u = new URL(url);
  return new Promise((resolve) => {
    const req = http.request({
      host: u.hostname,
      port: u.port,
      path: u.pathname,
      headers: {
        Connection: "Upgrade",
        Upgrade: "websocket",
        "Sec-WebSocket-Key": "dGhlIHNhbXBsZSBub25jZQ==",
        "Sec-WebSocket-Version": "13",
        ...headers,
      },
    });
    req.on("upgrade", (res, socket) => {
      socket.destroy();
      resolve(res.statusCode);
    });
    req.on("response", (res) => {
      res.resume();
      resolve(res.statusCode);
    });
    req.on("error", () => resolve(0));
    req.end();
  });
}

async function fillInput(page, selector, value) {
  await page.$eval(selector, (el) => {
    el.value = "";
  });
  await page.type(selector, value);
}

async function runBrowserSuite(browserName, executablePath, proxy, serverPort, takeShots) {
  const browser = await puppeteer.launch({
    browser: browserName,
    executablePath,
    headless: true,
  });
  console.log(`\n=== W2 E2E: ${browserName} (${await browser.version()}) ===`);

  try {
    const host = new HostClient(`ws://127.0.0.1:${serverPort}/ws`, "Ведущий");
    await host.connect();
    assert.equal(host.welcome.web_url, proxy.origin);

    // 1. Открытая комната + 15 элементов очереди + проверка 1280x720 раскладки.
    const joinedOpen = host.waitFor((m) => m.type === "joined");
    host.send({
      type: "create_room",
      name: "Вечер кино",
      visibility: "public",
      buffering: "pause_all",
      everyone_controls: false,
    });
    const openSnap = (await joinedOpen).snapshot;
    const openRoomId = openSnap.room;

    const items = Array.from({ length: 15 }, (_, idx) => ({
      source: "youtube",
      locator: `https://www.youtube.com/watch?v=vid${idx + 1}`,
      title: `Видео номер ${idx + 1} для проверки прокрутки длинной очереди`,
      duration: 120 + idx * 10,
      live: false,
    }));
    const qUpdated = host.waitFor((m) => m.type === "queue" && m.queue.items.length === 15);
    host.send({ type: "queue_add", items, mode: "play" });
    await qUpdated;

    const page = await browser.newPage();
    await page.setViewport({ width: 1280, height: 720 });

    // Недействительные ссылки.
    await page.goto(`${proxy.origin}/r/bad!id`);
    await page.waitForSelector('[data-screen="invalid"]');
    await page.goto(`${proxy.origin}/`);
    await page.waitForSelector('[data-screen="invalid"]');

    // Вход в открытую комнату.
    await page.goto(`${proxy.origin}/r/${openRoomId}`);
    await page.waitForSelector('[data-screen="join"]');
    if (takeShots) {
      await page.screenshot({ path: path.join(SHOTS_DIR, `${browserName}-01-join.png`) });
    }
    await page.type('input[name="name"]', "Саша");
    const hostSawGuest = host.waitFor((m) => m.type === "members" && m.members.length === 2);
    await page.click('button[type="submit"]');
    await page.waitForSelector('[data-screen="room"]');
    await hostSawGuest;

    const roomCheck = await page.evaluate(() => {
      const title = document.querySelector('[data-testid="room-title"]')?.textContent;
      const members = Array.from(document.querySelectorAll('[data-testid="members-list"] li')).map((el) => el.textContent);
      const queueItems = document.querySelectorAll('[data-testid="queue-list"] .queue-item').length;
      const currentTitle = document.querySelector('[data-testid="current-stage"] .stage-title')?.textContent;
      const qList = document.querySelector('[data-testid="queue-list"]');
      const stageRect = document.querySelector('[data-testid="current-stage"]').getBoundingClientRect();
      return {
        title,
        membersCount: members.length,
        queueItems,
        currentTitle,
        docScrollHeight: document.documentElement.scrollHeight,
        viewportHeight: window.innerHeight,
        queueScrolls: qList.scrollHeight > qList.clientHeight,
        stageBottom: stageRect.bottom,
      };
    });
    assert.equal(roomCheck.title, "Вечер кино");
    assert.equal(roomCheck.membersCount, 2);
    assert.equal(roomCheck.queueItems, 15);
    assert.match(roomCheck.currentTitle, /Видео номер 1/);
    assert.ok(roomCheck.docScrollHeight <= 720, `scrollHeight=${roomCheck.docScrollHeight}`);
    assert.ok(roomCheck.queueScrolls, "queue list must scroll independently");
    assert.ok(roomCheck.stageBottom <= 720, `stageBottom=${roomCheck.stageBottom}`);
    if (takeShots) {
      await page.screenshot({ path: path.join(SHOTS_DIR, `${browserName}-02-room.png`) });
    }

    // Companion не появляется в списке людей.
    const codeMsg = host.waitFor((m) => m.type === "companion_code");
    host.send({ type: "companion_code" });
    const { code } = await codeMsg;
    const compWs = new WebSocket(`ws://127.0.0.1:${serverPort}/ws`);
    await new Promise((resolve, reject) => {
      compWs.onerror = reject;
      compWs.onopen = () => compWs.send(JSON.stringify({ type: "hello", protocol: 1, client: "comp/1", name: "Ext" }));
      compWs.onmessage = (ev) => {
        const m = JSON.parse(ev.data);
        if (m.type === "welcome") compWs.send(JSON.stringify({ type: "companion_pair", code }));
        if (m.type === "companion_token") resolve();
      };
    });
    await wait(250);
    const humanCountAfterComp = await page.evaluate(() => document.querySelectorAll('[data-testid="members-list"] li').length);
    assert.equal(humanCountAfterComp, 2);
    compWs.close();

    // Обрыв связи и восстановление без дубликата + свежий снимок.
    proxy.setBlockWs(true);
    proxy.dropAllWs();
    await page.waitForSelector('[data-banner="reconnecting"]');
    if (takeShots) {
      await page.screenshot({ path: path.join(SHOTS_DIR, `${browserName}-03-reconnecting.png`) });
    }
    const q16 = host.waitFor((m) => m.type === "queue" && m.queue.items.length === 16);
    host.send({
      type: "queue_add",
      items: [{ source: "youtube", locator: "https://www.youtube.com/watch?v=vid16", title: "После обрыва", duration: 90, live: false }],
      mode: "end",
    });
    await q16;

    proxy.setBlockWs(false);
    await page.waitForFunction(() => !document.querySelector('[data-banner="reconnecting"]'), { timeout: 10000 });
    const afterResume = await page.evaluate(() => ({
      members: document.querySelectorAll('[data-testid="members-list"] li').length,
      queueItems: document.querySelectorAll('[data-testid="queue-list"] .queue-item').length,
    }));
    assert.equal(afterResume.members, 2);
    assert.equal(afterResume.queueItems, 16);
    assert.equal(host.members.filter((m) => !m.companion).length, 2);

    // Перезагрузка страницы -> resume без дубликата.
    await page.reload();
    await page.waitForSelector('[data-screen="room"]');
    const afterReloadMembers = await page.evaluate(() => document.querySelectorAll('[data-testid="members-list"] li').length);
    assert.equal(afterReloadMembers, 2);
    assert.equal(host.members.filter((m) => !m.companion).length, 2);

    // Выход из комнаты.
    const hostSawLeave = host.waitFor((m) => m.type === "members" && m.members.filter((x) => !x.companion).length === 1);
    await page.click('[data-testid="leave-btn"]');
    await page.waitForSelector('[data-screen="left"]');
    await hostSawLeave;

    // 2. Приватная защищённая комната: название скрыто до входа, неверный/верный пароль.
    const host2 = new HostClient(`ws://127.0.0.1:${serverPort}/ws`, "Хост2");
    await host2.connect();
    const joinedPriv = host2.waitFor((m) => m.type === "joined");
    host2.send({
      type: "create_room",
      name: "Секретный клуб",
      visibility: "private",
      password: "secret",
      buffering: "pause_all",
      everyone_controls: true,
    });
    const privId = (await joinedPriv).snapshot.room;

    const page2 = await browser.newPage();
    await page2.setViewport({ width: 1280, height: 720 });
    await page2.goto(`${proxy.origin}/r/${privId}`);
    await page2.waitForSelector('[data-screen="join"]');
    const bodyBeforeAuth = await page2.evaluate(() => document.body.textContent);
    assert.ok(!bodyBeforeAuth.includes("Секретный клуб"), "closed room name must not leak before join");

    await fillInput(page2, 'input[name="name"]', "Оля");
    await page2.click('button[type="submit"]');
    await page2.waitForSelector('[data-error-kind="password_required"]');

    await fillInput(page2, 'input[name="password"]', "wrong");
    await page2.click('button[type="submit"]');
    await page2.waitForSelector('[data-error-kind="wrong_password"]');
    if (takeShots) {
      await page2.screenshot({ path: path.join(SHOTS_DIR, `${browserName}-04-wrong-pass.png`) });
    }

    await fillInput(page2, 'input[name="password"]', "secret");
    await page2.click('button[type="submit"]');
    await page2.waitForSelector('[data-screen="room"]');
    const privTitle = await page2.evaluate(() => document.querySelector('[data-testid="room-title"]')?.textContent);
    assert.equal(privTitle, "Секретный клуб");

    // 2б. Публичная защищённая комната: probePublicRoom() сразу раскрывает поле пароля.
    const joinedPubPass = host2.waitFor((m) => m.type === "joined");
    host2.send({
      type: "create_room",
      name: "Открытый клуб",
      visibility: "public",
      password: "pass2",
      buffering: "pause_all",
      everyone_controls: true,
    });
    const pubPassId = (await joinedPubPass).snapshot.room;
    const page2b = await browser.newPage();
    await page2b.goto(`${proxy.origin}/r/${pubPassId}`);
    await page2b.waitForSelector('[data-screen="join"]');
    await page2b.waitForFunction(() => {
      const wrap = document.querySelector(".password-wrap");
      return wrap && !wrap.hidden;
    }, { timeout: 5000 });
    await fillInput(page2b, 'input[name="name"]', "Дима");
    await fillInput(page2b, 'input[name="password"]', "pass2");
    await page2b.click('button[type="submit"]');
    await page2b.waitForSelector('[data-screen="room"]');
    assert.equal(
      await page2b.evaluate(() => document.querySelector('[data-testid="room-title"]')?.textContent),
      "Открытый клуб",
    );

    // 3. Несуществующая комната.
    const page3 = await browser.newPage();
    await page3.goto(`${proxy.origin}/r/deadbeef1234`);
    await page3.waitForSelector('[data-screen="join"]');
    await fillInput(page3, 'input[name="name"]', "Нина");
    await page3.click('button[type="submit"]');
    await page3.waitForSelector('[data-error-kind="room_not_found"]');

    // 4. Ошибка подключения при входе.
    proxy.setBlockWs(true);
    const page4 = await browser.newPage();
    await page4.goto(`${proxy.origin}/r/${openRoomId}`);
    await page4.waitForSelector('[data-screen="join"]');
    await fillInput(page4, 'input[name="name"]', "Кирилл");
    await page4.click('button[type="submit"]');
    await page4.waitForSelector('[data-error-kind="connection_failed"]');
    proxy.setBlockWs(false);

    host.close();
    host2.close();
  } finally {
    await browser.close();
  }
}

async function main() {
  fs.mkdirSync(SHOTS_DIR, { recursive: true });
  const dataDir = fs.mkdtempSync("/tmp/ph-w2-data-");
  const serverPort = await getFreePort();

  // Сначала узнаем порт прокси, чтобы передать его как --web-url.
  const proxy = await startProxyServer({ listenPort: 0, upstreamPort: serverPort });
  const serverProc = spawn(
    SERVER_BIN,
    [
      "--listen",
      "127.0.0.1",
      "--port",
      String(serverPort),
      "--data-dir",
      dataDir,
      "--trust-forwarded-for",
      "--web-url",
      proxy.origin,
      "--stun-port",
      "0",
    ],
    { stdio: ["ignore", "pipe", "pipe"] },
  );

  try {
    await waitForHealth(serverPort);

    // Проверка постороннего Origin на /ws (должен получить 403).
    const badOriginStatus = await rawWsConnect(`http://127.0.0.1:${proxy.port}/ws`, { Origin: "https://evil.example" });
    assert.equal(badOriginStatus, 403);
    const okOriginStatus = await rawWsConnect(`http://127.0.0.1:${proxy.port}/ws`, { Origin: proxy.origin });
    assert.equal(okOriginStatus, 101);

    // Проверка X-Forwarded-For rate limit за прокси (6 комнат/мин на IP, разные IP независимы).
    const createForIp = async (ip) => {
      const ws = new WebSocket(`ws://127.0.0.1:${serverPort}/ws`, {
        headers: { "X-Forwarded-For": ip },
      });
      return new Promise((resolve) => {
        ws.onopen = () => ws.send(JSON.stringify({ type: "hello", protocol: 1, name: "RL" }));
        ws.onmessage = (ev) => {
          const m = JSON.parse(ev.data);
          if (m.type === "welcome") {
            ws.send(JSON.stringify({ type: "create_room", name: "R" }));
          } else if (m.type === "joined" || m.type === "error") {
            ws.close();
            resolve(m.type === "joined" ? "ok" : m.code);
          }
        };
      });
    };
    for (let i = 0; i < 6; i++) {
      assert.equal(await createForIp("198.51.100.10"), "ok");
    }
    assert.equal(await createForIp("198.51.100.10"), "rate_limited");
    assert.equal(await createForIp("198.51.100.20"), "ok");

    await runBrowserSuite("chrome", "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome", proxy, serverPort, true);
    await runBrowserSuite("firefox", "/Applications/Firefox.app/Contents/MacOS/firefox", proxy, serverPort, true);
    console.log("\nW2 E2E PASSED (Chrome + Firefox)");
  } finally {
    serverProc.kill("SIGTERM");
    await proxy.close();
    fs.rmSync(dataDir, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
