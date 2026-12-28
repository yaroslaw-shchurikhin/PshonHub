// W8: проверка опубликованного сайта (вход, защищённая комната, перезагрузка, Kodik и Twitch).
// Использование: PUPPETEER_CORE_PATH=... node web/tests/w8_live.mjs https://pshonhub.mooo.com wss://pshonhub.mooo.com/ws chrome firefox
import assert from "node:assert/strict";
import { setTimeout as wait } from "node:timers/promises";
import { pathToFileURL } from "node:url";
import { HostClient } from "./room_harness.mjs";

const [, , origin, wsUrl, ...names] = process.argv;
if (!origin || !wsUrl || !names.length) throw Error("Usage: node web/tests/w8_live.mjs https://host wss://host/ws chrome firefox");
const { default: puppeteer } = await import(process.env.PUPPETEER_CORE_PATH
  ? pathToFileURL(process.env.PUPPETEER_CORE_PATH).href : "puppeteer-core");
const paths = {
  chrome: process.env.CHROME_BIN || "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
  firefox: process.env.FIREFOX_BIN || "/Applications/Firefox.app/Contents/MacOS/firefox",
  edge: process.env.EDGE_BIN || "/Applications/Microsoft Edge.app/Contents/MacOS/Microsoft Edge",
};
const tid = name => '[data-testid="' + name + '"]';
const kodik = "https://kodikplayer.com/seria/1675444/8f5ae48e42bf98760ed65f5d0ee3d8c3/720p";

async function createRoom(name, extra = {}) {
  const host = new HostClient(wsUrl, "W8 host");
  await host.connect();
  const joined = host.waitFor(m => m.type === "joined" || m.type === "error");
  host.send({ type: "create_room", name, visibility: "private", buffering: "continue", everyone_controls: true, ...extra });
  const reply = await joined;
  if (reply.type === "error") throw Error(reply.code);
  return { host, id: reply.snapshot.room, welcome: null };
}

async function sampleFrame(page, hostName, minDuration = 0) {
  const frame = page.frames().find(f => {
    try { return new URL(f.url()).hostname === hostName; } catch { return false; }
  });
  if (!frame) return null;
  return frame.evaluate(min => {
    const v = Array.from(document.querySelectorAll("video")).find(v => v.videoWidth && v.duration > min);
    return v ? { time: v.currentTime, width: v.videoWidth, paused: v.paused, muted: v.muted, volume: v.volume,
      audio: v.webkitAudioDecodedByteCount > 0 || v.mozHasAudio === true } : null;
  }, minDuration).catch(() => null);
}

async function advancing(page, hostName, seconds, minDuration = 0) {
  let first = null;
  for (let i = 0; i < seconds; i++) {
    const s = await sampleFrame(page, hostName, minDuration);
    if (s && !s.paused) {
      if (!first) first = s;
      else if (s.time > first.time + 2) return { ...s, from: first.time };
    }
    await wait(1000);
  }
  return null;
}

async function suite(name) {
  const browser = await puppeteer.launch({ browser: name === "firefox" ? "firefox" : "chrome", executablePath: paths[name], headless: true });
  const version = await browser.version();
  const result = { browser: name, version };
  try {
    const welcomeHost = new HostClient(wsUrl, "W8 welcome");
    const welcome = await welcomeHost.connect();
    result.webUrl = welcome.web_url;
    assert.equal(welcome.web_url, origin);
    welcomeHost.close();

    // 1. Защищённая комната.
    const secret = await createRoom("Секретный клуб W8", { password: "secret" });
    const page = await browser.newPage();
    await page.setViewport({ width: 1280, height: 720 });
    await page.goto(origin + "/r/" + secret.id);
    await page.waitForSelector('[data-screen="join"]');
    assert.ok(!(await page.evaluate(() => document.body.textContent)).includes("Секретный клуб W8"), "name leaked");
    await page.type('input[name="name"]', "Оля");
    await page.click('button[type="submit"]');
    await page.waitForSelector('[data-error-kind="password_required"]');
    await page.type('input[name="password"]', "wrong");
    await page.click('button[type="submit"]');
    await page.waitForSelector('[data-error-kind="wrong_password"]');
    await page.$eval('input[name="password"]', el => { el.value = ""; });
    await page.type('input[name="password"]', "secret");
    await page.click('button[type="submit"]');
    await page.waitForSelector('[data-screen="room"]');
    const count = () => page.$$eval('[data-testid="members-list"] li', els => els.length);
    assert.equal(await count(), 2);
    await page.reload();
    await page.waitForSelector('[data-screen="room"]');
    assert.equal(await count(), 2);
    assert.equal(secret.host.members.filter(m => !m.companion).length, 2);
    await page.click(tid("leave-btn"));
    await page.waitForSelector('[data-screen="left"]');
    secret.host.close();
    result.login = "ok: hidden name, password_required, wrong_password, join, reload without duplicate, leave";

    // 2. Недействительные ссылки.
    await page.goto(origin + "/r/bad!id");
    await page.waitForSelector('[data-screen="invalid"]');
    await page.goto(origin + "/r/deadbeef1234");
    await page.type('input[name="name"]', "Гость");
    await page.click('button[type="submit"]');
    await page.waitForSelector('[data-error-kind="room_not_found"]');
    result.invalid = "ok";

    // 3. Kodik, затем Twitch.
    const room = await createRoom("Просмотр W8");
    const watch = await browser.newPage();
    await watch.setViewport({ width: 1280, height: 720 });
    await watch.goto(origin + "/r/" + room.id);
    await watch.type('input[name="name"]', "W8-" + name);
    await watch.click('button[type="submit"]');
    await watch.waitForSelector('[data-screen="room"]');
    const queued = room.host.waitFor(m => m.type === "playback" || m.type === "error");
    room.host.send({ type: "queue_add", mode: "play", items: [{ source: "kodik", locator: kodik, title: "W8 Kodik", duration: 1444, live: false }] });
    await queued;
    await watch.waitForSelector(tid("watch-sound-btn"), { visible: true });
    await watch.click(tid("watch-sound-btn"));
    await wait(35000);
    result.kodik = await advancing(watch, "kodikplayer.com", 60, 1000);
    await watch.screenshot({ path: "/tmp/ph-w8-" + name + "-kodik.png" });
    const twitch = room.host.waitFor(m => m.type === "playback" || m.type === "error");
    room.host.send({ type: "queue_add", mode: "play", items: [{ source: "twitch", locator: "https://www.twitch.tv/esl_sc2", title: "esl_sc2", duration: 0, live: true }] });
    await twitch;
    await watch.waitForFunction(() => document.querySelector(".player-host iframe")?.src.includes("player.twitch.tv"), { timeout: 20000 });
    await wait(15000);
    result.twitch = await advancing(watch, "player.twitch.tv", 40);
    await watch.screenshot({ path: "/tmp/ph-w8-" + name + "-twitch.png" });
    await watch.click(tid("leave-btn"));
    room.host.close();
  } finally {
    await browser.close();
  }
  return result;
}

const all = [];
for (const name of names) {
  try { all.push(await suite(name)); } catch (error) { all.push({ browser: name, error: String(error.message || error) }); }
}
console.log(JSON.stringify(all, null, 2));
if (all.some(r => r.error || !r.kodik)) process.exitCode = 1;
