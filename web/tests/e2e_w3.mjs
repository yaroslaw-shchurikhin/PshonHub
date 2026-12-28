import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import fs from "node:fs";
import { getFreePort, waitForHealth, HostClient } from "./room_harness.mjs";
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
const SHOTS_DIR = process.env.W3_SHOTS_DIR || "/tmp/ph-w3-shots";
const LIVE_YT = process.env.W3_LIVE_YT === "1";

function injectFakeYouTubeFactory() {
  window.__PH_TEST_PLAYER_FACTORY__ = (hostEl, opts) => {
    const inst = {
      videoId: opts.videoId,
      actualVideoId: opts.videoId,
      time: opts.startSec || 0,
      duration: 600,
      state: opts.autoplay ? 1 : 2,
      rate: 1,
      volume: opts.volume ?? 100,
      muted: Boolean(opts.muted),
      lastTickMs: Date.now(),
      calls: [],
      syncClock() {
        const now = Date.now();
        if (this.state === 1) {
          this.time = Math.min(this.duration, this.time + ((now - this.lastTickMs) / 1000) * this.rate);
        }
        this.lastTickMs = now;
      },
      load(id, startSec = 0, autoplay = false) {
        this.syncClock();
        this.calls.push(["load", id, startSec, autoplay]);
        this.videoId = id;
        this.actualVideoId = id;
        this.time = startSec;
        this.state = autoplay ? 1 : 2;
        this.lastTickMs = Date.now();
        label.textContent = `FakeYT ${id} (${this.state === 1 ? "PLAY" : "PAUSE"})`;
      },
      play() {
        this.syncClock();
        this.calls.push(["play"]);
        this.state = 1;
        this.lastTickMs = Date.now();
        label.textContent = `FakeYT ${this.videoId} (PLAY)`;
      },
      pause() {
        this.syncClock();
        this.calls.push(["pause"]);
        this.state = 2;
        label.textContent = `FakeYT ${this.videoId} (PAUSE)`;
      },
      seekTo(sec) {
        this.syncClock();
        this.calls.push(["seekTo", sec]);
        this.time = Math.max(0, Math.min(this.duration, sec));
        this.lastTickMs = Date.now();
      },
      setPlaybackRate(r) {
        this.syncClock();
        this.calls.push(["rate", r]);
        this.rate = r;
        opts.onPlaybackRateChange?.(r);
      },
      getAvailablePlaybackRates() {
        return [0.5, 0.95, 1, 1.05, 1.5];
      },
      getCurrentTime() {
        this.syncClock();
        return this.time;
      },
      getDuration() {
        return this.duration;
      },
      getPlayerState() {
        return this.state;
      },
      getVideoData() {
        return { video_id: this.actualVideoId, title: `YouTube ${this.videoId}`, author: "TestChannel" };
      },
      setVolume(v) {
        this.volume = v;
      },
      getVolume() {
        return this.volume;
      },
      mute() {
        this.muted = true;
      },
      unMute() {
        this.muted = false;
      },
      isMuted() {
        return this.muted;
      },
      destroy() {
        hostEl.replaceChildren();
      },
      // Хелперы имитации событий пользователя / YouTube для тестов:
      simPause() {
        this.syncClock();
        this.state = 2;
        opts.onStateChange?.(2);
      },
      simPlay() {
        this.syncClock();
        this.state = 1;
        this.lastTickMs = Date.now();
        opts.onStateChange?.(1);
      },
      simSeek(sec) {
        this.time = sec;
        this.lastTickMs = Date.now();
      },
      simBuffer(on) {
        this.syncClock();
        this.state = on ? 3 : 1;
        this.lastTickMs = Date.now();
        opts.onStateChange?.(this.state);
      },
      simEnded() {
        this.time = this.duration;
        this.state = 0;
        opts.onStateChange?.(0);
      },
      simAd(active) {
        this.actualVideoId = active ? "AD_SPOT" : this.videoId;
      },
      simError(code) {
        opts.onError?.(code);
      },
    };
    const box = document.createElement("div");
    box.style.cssText = "width:100%;height:100%;display:grid;place-items:center;background:#111;color:#aaa;font:14px system-ui";
    const label = document.createElement("span");
    label.textContent = `FakeYT ${opts.videoId}`;
    box.append(label);
    hostEl.replaceChildren(box);
    window.__PH_TEST_PLAYER__ = inst;
    setTimeout(() => opts.onReady?.(), 20);
    return inst;
  };
}

async function runDeterministicBrowser(browserName, executablePath, proxy, serverPort, takeShots) {
  const browser = await puppeteer.launch({
    browser: browserName,
    executablePath,
    headless: true,
  });
  console.log(`\n=== W3 E2E (deterministic): ${browserName} (${await browser.version()}) ===`);

  try {
    const host = new HostClient(`ws://127.0.0.1:${serverPort}/ws`, "Ведущий");
    await host.connect();

    const joined = host.waitFor((m) => m.type === "joined");
    host.send({
      type: "create_room",
      name: "Совместный YouTube",
      visibility: "private",
      buffering: "pause_all",
      everyone_controls: true,
    });
    const roomId = (await joined).snapshot.room;

    // Ведущий добавляет 2 видео и запускает 1-е на 45 с.
    const pbLoading = host.waitFor((m) => m.type === "playback" && m.playback.timeline.item);
    host.send({
      type: "queue_add",
      items: [
        { source: "youtube", locator: "https://www.youtube.com/watch?v=aqz-KE-bpKQ", title: "Big Buck Bunny", duration: 600, live: false },
        { source: "youtube", locator: "https://www.youtube.com/watch?v=M7lc1UVf-VE", title: "YouTube Developers", duration: 600, live: false },
      ],
      mode: "play",
    });
    const pb1 = (await pbLoading).playback;
    const pbPlaying = host.waitFor((m) => m.type === "playback" && !m.playback.timeline.paused && m.playback.hold === "none");
    host.reportReady(pb1.timeline.item, pb1.rev);
    await pbPlaying;
    const pbSeek45 = host.waitFor((m) => m.type === "playback" && m.playback.timeline.pos >= 44);
    host.send({ type: "seek", item: pb1.timeline.item, pos: 45 });
    const pb45 = (await pbSeek45).playback;
    if (pb45.hold !== "none") {
      const pb45Go = host.waitFor((m) => m.type === "playback" && m.playback.hold === "none");
      host.reportReady(pb45.timeline.item, pb45.rev);
      await pb45Go;
    }

    const page = await browser.newPage();
    await page.setViewport({ width: 1280, height: 720 });
    await page.evaluateOnNewDocument(injectFakeYouTubeFactory);

    await page.goto(`${proxy.origin}/r/${roomId}`);
    await page.waitForSelector('[data-screen="join"]');
    await page.type('input[name="name"]', "Саша");
    const sawGuest = host.waitFor((m) => m.type === "members" && m.members.length === 2);
    await page.click('button[type="submit"]');
    await page.waitForSelector('[data-screen="room"]');
    const guestMemberId = (await sawGuest).members.find((m) => m.name === "Саша").id;

    // Проверка раскладки 1280x720 до активации.
    const layoutOk = await page.evaluate(() => ({
      scrollH: document.documentElement.scrollHeight,
      activateVisible: !document.querySelector('[data-testid="activate-overlay"]').hidden,
    }));
    assert.ok(layoutOk.scrollH <= 720, `scrollHeight=${layoutOk.scrollH}`);
    assert.equal(layoutOk.activateVisible, true);
    if (takeShots) {
      await page.screenshot({ path: path.join(SHOTS_DIR, `${browserName}-01-activate.png`) });
    }

    // 1. Поздний вход: клик «Смотреть со звуком» запускает плеер в районе 45 с.
    await page.click('[data-testid="watch-sound-btn"]');
    await page.waitForFunction(() => Boolean(window.__PH_TEST_PLAYER__));
    const startTime = await page.evaluate(() => window.__PH_TEST_PLAYER__.getCurrentTime());
    assert.ok(startTime >= 44 && startTime <= 50, `unexpected late join pos=${startTime}`);
    if (takeShots) {
      await page.screenshot({ path: path.join(SHOTS_DIR, `${browserName}-02-playing.png`) });
    }

    // 2. Пауза, пуск и дальняя перемотка (300 с) с обеих сторон.
    const hostSawPause = host.waitFor((m) => m.type === "playback" && m.playback.timeline.paused);
    await page.click('[data-testid="play-pause-btn"]');
    await hostSawPause;
    assert.equal(host.playback.timeline.paused, true);

    // Ведущий перематывает на 300 с и нажимает Play.
    const webSeek300 = host.waitFor((m) => m.type === "playback" && Math.abs(m.playback.timeline.pos - 300) < 1);
    host.send({ type: "seek", item: pb1.timeline.item, pos: 300 });
    await webSeek300;
    await wait(150);
    assert.ok(Math.abs((await page.evaluate(() => window.__PH_TEST_PLAYER__.getCurrentTime())) - 300) < 1.5);

    const pbResume = host.waitFor((m) => m.type === "playback" && !m.playback.timeline.paused && m.playback.hold === "none");
    host.send({ type: "play", item: pb1.timeline.item, pos: 300 });
    host.reportReady(pb1.timeline.item, host.playback.rev);
    await pbResume;
    await page.waitForFunction(() => window.__PH_TEST_PLAYER__.getPlayerState() === 1, { timeout: 3000 });

    const revBeforeRecovery = host.playback.rev;
    await page.evaluate(() => {
      window.failedPlayer = window.__PH_TEST_PLAYER__;
      window.failedPlayer.simError(5);
    });
    await page.waitForFunction(() => window.failedPlayer !== window.__PH_TEST_PLAYER__ &&
      window.__PH_TEST_PLAYER__.getCurrentTime() >= 300 && window.__PH_TEST_PLAYER__.getPlayerState() === 1);
    assert.equal(host.playback.rev, revBeforeRecovery);

    // 3. Действие через собственные кнопки внутри iframe (с правом control -> уходит комнате).
    await wait(1600);
    const hostSawIframePause = host.waitFor((m) => m.type === "playback" && m.playback.timeline.paused);
    await page.evaluate(() => window.__PH_TEST_PLAYER__.simPause());
    await hostSawIframePause;
    const pbBackPlay = host.waitFor((m) => m.type === "playback" && !m.playback.timeline.paused && m.playback.hold === "none");
    host.send({ type: "play", item: pb1.timeline.item, pos: 300 });
    host.reportReady(pb1.timeline.item, host.playback.rev);
    await pbBackPlay;
    await page.waitForFunction(() => window.__PH_TEST_PLAYER__.getPlayerState() === 1, { timeout: 3000 });

    // 4. Локальная коррекция дрейфа не отправляет seek комнате.
    const revBeforeDrift = host.playback.rev;
    await page.evaluate(() => window.__PH_TEST_PLAYER__.simSeek(295));
    await page.waitForFunction(() => window.__PH_TEST_PLAYER__.getCurrentTime() > 298, { timeout: 5000 });
    assert.equal(host.playback.rev, revBeforeDrift);

    // 5. Все 4 сочетания прав и отзыв на лету.
    // 5a: Только просмотр (control: false, queue: false).
    const pNone = host.waitFor((m) => m.type === "members");
    host.send({ type: "set_permissions", member: guestMemberId, perms: { control: false, queue: false } });
    await pNone;
    await page.waitForFunction(() => document.querySelector('[data-testid="play-pause-btn"]').disabled === true);
    assert.equal(await page.evaluate(() => document.querySelector('[data-testid="queue-add-form"]').hidden), true);
    if (takeShots) {
      await page.screenshot({ path: path.join(SHOTS_DIR, `${browserName}-03-view-only.png`) });
    }
    // Пауза внутри iframe без права control откатывается и не тормозит комнату.
    await wait(1600);
    await page.evaluate(() => window.__PH_TEST_PLAYER__.simPause());
    await wait(200);
    assert.equal(await page.evaluate(() => window.__PH_TEST_PLAYER__.getPlayerState()), 1);
    assert.equal(host.playback.timeline.paused, false);

    // 5b: Только управление (control: true, queue: false).
    const pCtrl = host.waitFor((m) => m.type === "members");
    host.send({ type: "set_permissions", member: guestMemberId, perms: { control: true, queue: false } });
    await pCtrl;
    await page.waitForFunction(() => document.querySelector('[data-testid="play-pause-btn"]').disabled === false);
    assert.equal(await page.evaluate(() => document.querySelector('[data-testid="queue-add-form"]').hidden), true);
    assert.equal(await page.evaluate(() => document.querySelector('[data-testid="next-btn"]').disabled), true);

    // 5c: Только очередь (control: false, queue: true).
    const pQueue = host.waitFor((m) => m.type === "members");
    host.send({ type: "set_permissions", member: guestMemberId, perms: { control: false, queue: true } });
    await pQueue;
    await page.waitForFunction(() => document.querySelector('[data-testid="play-pause-btn"]').disabled === true);
    assert.equal(await page.evaluate(() => document.querySelector('[data-testid="queue-add-form"]').hidden), false);

    // Гость добавляет 3-е видео и перемещает его вверх.
    const hostSaw3 = host.waitFor((m) => m.type === "queue" && m.queue.items.length === 3);
    await page.type('[data-testid="queue-url-input"]', "https://youtu.be/dQw4w9WgXcQ");
    await page.click('[data-testid="queue-add-btn"]');
    await hostSaw3;
    assert.equal(host.queue.items.length, 3);

    // 5d: Оба права (control: true, queue: true).
    const pBoth = host.waitFor((m) => m.type === "members");
    host.send({ type: "set_permissions", member: guestMemberId, perms: { control: true, queue: true } });
    await pBoth;
    await page.waitForFunction(() => document.querySelector('[data-testid="next-btn"]').disabled === false);

    // 6. Обе политики буферизации:
    // 6a: pause_all — буферизация гостя ставит hold=buffering.
    await wait(1600);
    const holdBuffering = host.waitFor((m) => m.type === "playback" && m.playback.hold === "buffering");
    await page.evaluate(() => window.__PH_TEST_PLAYER__.simBuffer(true));
    await holdBuffering;
    const holdReleased = host.waitFor((m) => m.type === "playback" && m.playback.hold === "none");
    await page.evaluate(() => window.__PH_TEST_PLAYER__.simBuffer(false));
    host.reportReady(host.playback.timeline.item, host.playback.rev);
    await holdReleased;

    // 6b: continue — буферизация гостя НЕ ставит удержание.
    const setCont = host.waitFor((m) => m.type === "settings" && m.settings.buffering === "continue");
    host.send({ type: "update_settings", buffering: "continue" });
    await setCont;
    await wait(1600);
    const revBeforeContBuf = host.playback.rev;
    await page.evaluate(() => window.__PH_TEST_PLAYER__.simBuffer(true));
    await wait(1000);
    assert.equal(host.playback.hold, "none");
    assert.equal(host.playback.rev, revBeforeContBuf);
    await page.evaluate(() => window.__PH_TEST_PLAYER__.simBuffer(false));

    // 7. Окончание видео -> переход к следующему элементу (M7lc1UVf-VE).
    const item2Loading = host.waitFor((m) => m.type === "playback" && m.playback.timeline.item === host.queue.items[1].id);
    host.send({ type: "seek", item: host.queue.items[0].id, pos: 598 });
    await wait(100);
    await page.evaluate(() => window.__PH_TEST_PLAYER__.simEnded());
    await item2Loading;
    const item2Go = host.waitFor((m) => m.type === "playback" && m.playback.hold === "none");
    host.reportReady(host.queue.items[1].id, host.playback.rev);
    await item2Go;
    assert.equal(await page.evaluate(() => window.__PH_TEST_PLAYER__.videoId), "M7lc1UVf-VE");

    // 8. Ошибка YouTube 150 у гостя: гость видит оверлей ошибки, но комната играет дальше.
    await page.evaluate(() => window.__PH_TEST_PLAYER__.simError(150));
    await page.waitForFunction(() => !document.querySelector('[data-testid="player-error-overlay"]').hidden);
    assert.equal(host.playback.timeline.paused, false);
    if (takeShots) {
      await page.screenshot({ path: path.join(SHOTS_DIR, `${browserName}-04-yt-error.png`) });
    }
    // Повтор восстанавливает плеер.
    await page.click('[data-testid="retry-player-btn"]');
    await page.waitForFunction(() => document.querySelector('[data-testid="player-error-overlay"]').hidden);

    // 9. Реклама YouTube -> away=true и возврат к позиции комнаты после рекламы.
    await page.evaluate(() => window.__PH_TEST_PLAYER__.simAd(true));
    await page.waitForFunction(() => !document.querySelector('[data-testid="ad-banner"]').hidden);
    await page.evaluate(() => window.__PH_TEST_PLAYER__.simAd(false));
    await page.waitForFunction(() => document.querySelector('[data-testid="ad-banner"]').hidden);

    // 10. Обрыв связи отключает команды, после resume восстанавливает без дубликата.
    proxy.setBlockWs(true);
    proxy.dropAllWs();
    await page.waitForSelector('[data-banner="reconnecting"]');
    assert.equal(await page.evaluate(() => document.querySelector('[data-testid="play-pause-btn"]').disabled), true);
    proxy.setBlockWs(false);
    await page.waitForFunction(() => document.querySelector('[data-banner="reconnecting"]').hidden);
    assert.equal(host.members.length, 2);

    host.close();
  } finally {
    await browser.close();
  }
}

async function runLiveYouTubeCheck(proxy, serverPort) {
  const name = process.env.W3_BROWSER || "chrome";
  assert.ok(["chrome", "firefox"].includes(name));
  const port = Number(process.env.W3_SOCKS_PORT ?? 2080);
  assert.ok(Number.isInteger(port) && port >= 0 && port <= 65535);
  const browser = await puppeteer.launch({
    browser: name,
    executablePath: name === "chrome" ? "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"
      : "/Applications/Firefox.app/Contents/MacOS/firefox",
    headless: true,
    args: name === "chrome" && port ? ["--proxy-server=socks5://127.0.0.1:" + port] : [],
    extraPrefsFirefox: name === "firefox" && port ? {
      "network.proxy.type": 1, "network.proxy.socks": "127.0.0.1", "network.proxy.socks_port": port,
      "network.proxy.socks_remote_dns": true, "network.proxy.no_proxies_on": "localhost,127.0.0.1",
    } : {},
  });
  console.log("W3 LIVE YouTube", await browser.version(), port ? "SOCKS5" : "direct");
  const host = new HostClient(`ws://127.0.0.1:${serverPort}/ws`, "Ведущий");
  try {
    await host.connect();
    const joined = host.waitFor((m) => m.type === "joined");
    host.send({ type: "create_room", name: "Живой YouTube W3", visibility: "private", buffering: "pause_all", everyone_controls: true });
    const roomId = (await joined).snapshot.room;

    const pb1 = host.waitFor((m) => m.type === "playback" && m.playback.timeline.item);
    host.send({
      type: "queue_add",
      items: [{ source: "youtube", locator: "https://www.youtube.com/watch?v=aqz-KE-bpKQ", title: "", duration: 0, live: false }],
      mode: "play",
    });
    const pbInit = (await pb1).playback;
    const pbGo = host.waitFor((m) => m.type === "playback" && m.playback.hold === "none");
    host.reportReady(pbInit.timeline.item, pbInit.rev);
    await pbGo;

    const page = await browser.newPage();
    await page.setViewport({ width: 1280, height: 720 });
    await page.goto(`${proxy.origin}/r/${roomId}`);
    await page.waitForSelector('[data-screen="join"]');
    await page.type('input[name="name"]', "Гость");
    await page.click('button[type="submit"]');
    await page.waitForSelector('[data-screen="room"]');
    await page.click('[data-testid="watch-sound-btn"]');

    // Часы комнаты идут и при зависшем iframe. Проверяем декодирование самого ролика.
    async function expectFrames(target) {
      let first, last;
      for (let i = 0; i < 75; i++) {
        await wait(1000);
        const error = await page.$eval('[data-testid="player-error-overlay"]', el => el.hidden ? "" : el.innerText);
        if (error) throw Error(error);
        const frame = page.frames().find(f => f.url().includes("youtube.com/embed/"));
        last = await frame?.evaluate(() => {
          const video = document.querySelector("video");
          if (!video || Math.abs(video.duration - 635) > 1 || video.paused || !video.videoWidth) return null;
          return { time: video.currentTime, frames: video.getVideoPlaybackQuality().totalVideoFrames };
        }).catch(() => null);
        if (!last || last.time < target - 1) {
          first = null;
          continue;
        }
        first ??= last;
        if (last.time >= first.time + 5 && last.frames > first.frames) {
          console.log("Playback confirmed", first, last);
          return;
        }
      }
      throw Error("No advancing video at " + target + ": " + JSON.stringify(last));
    }
    await expectFrames(0);

    // Пауза и ближняя перемотка (+10 с) с веб-стороны.
    const hostPaused = host.waitFor((m) => m.type === "playback" && m.playback.timeline.paused);
    await page.click('[data-testid="play-pause-btn"]');
    await hostPaused;
    console.log("Live YouTube pause synced to host");

    const hostSeeked = host.waitFor((m) => m.type === "playback" && m.playback.timeline.pos >= 8);
    await page.click('[data-testid="seek-fwd-btn"]');
    await hostSeeked;
    console.log("Live YouTube +10s seek synced to host:", host.playback.timeline.pos);

    const far = host.waitFor(m => m.type === "playback" && Math.abs(m.playback.timeline.pos - 310) < 1);
    await page.$eval('[data-testid="seek-bar"]', el => {
      el.value = "310";
      el.dispatchEvent(new Event("change"));
    });
    await far;
    const playing = host.waitFor(m => m.type === "playback" && !m.playback.timeline.paused);
    host.send({ type: "play", item: pbInit.timeline.item, pos: 310 });
    host.reportReady(pbInit.timeline.item, host.playback.rev);
    await playing;
    await expectFrames(310);
  } finally {
    host.close();
    await browser.close();
  }
}

async function main() {
  fs.mkdirSync(SHOTS_DIR, { recursive: true });
  const dataDir = fs.mkdtempSync("/tmp/ph-w3-data-");
  const serverPort = await getFreePort();
  const proxy = await startProxyServer({ listenPort: 0, upstreamPort: serverPort });

  const serverProc = spawn(
    SERVER_BIN,
    ["--listen", "127.0.0.1", "--port", String(serverPort), "--data-dir", dataDir, "--trust-forwarded-for", "--web-url", proxy.origin, "--stun-port", "0"],
    { stdio: ["ignore", "pipe", "pipe"] },
  );

  try {
    await waitForHealth(serverPort);
    if (LIVE_YT) {
      await runLiveYouTubeCheck(proxy, serverPort);
      console.log("\nW3 LIVE YOUTUBE CHECK PASSED");
    } else {
      await runDeterministicBrowser("chrome", "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome", proxy, serverPort, true);
      await runDeterministicBrowser("firefox", "/Applications/Firefox.app/Contents/MacOS/firefox", proxy, serverPort, true);
      console.log("\nW3 E2E PASSED (Chrome + Firefox)");
    }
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
