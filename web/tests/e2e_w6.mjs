import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { mkdtemp, rm } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { setTimeout as wait } from "node:timers/promises";
import { pathToFileURL } from "node:url";
import { startProxyServer } from "../dev-server.mjs";
import { getFreePort, waitForHealth, HostClient } from "./room_harness.mjs";

const { default: puppeteer } = await import(process.env.PUPPETEER_CORE_PATH
  ? pathToFileURL(process.env.PUPPETEER_CORE_PATH).href : "puppeteer-core");
const paths = {
  chrome: process.env.CHROME_BIN || "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
  firefox: process.env.FIREFOX_BIN || "/Applications/Firefox.app/Contents/MacOS/firefox",
};
const root = await mkdtemp(join(tmpdir(), "ph-w6-"));
console.log("Screenshots", root);
const port = await getFreePort();
const proxy = await startProxyServer({ upstreamPort: port });
const server = spawn(process.env.PSHONHUB_SERVER_BIN || "build/src/pshonhub-server", [
  "--listen", "127.0.0.1", "--port", String(port), "--data-dir", join(root, "data"),
  "--trust-forwarded-for", "--web-url", proxy.origin, "--stun-port", "0",
], { stdio: "inherit" });
const host = new HostClient("ws://127.0.0.1:" + port + "/ws");
const browsers = [];
const tid = name => '[data-testid="' + name + '"]';

async function guest(browser, id) {
  const instance = await puppeteer.launch({ browser, executablePath: paths[browser], headless: true });
  browsers.push(instance);
  console.log(await instance.version());
  const page = await instance.newPage();
  await page.setViewport({ width: 1280, height: 720 });
  await page.goto(proxy.origin + "/r/" + id);
  await page.type("input[name=name]", browser);
  await page.click("button[type=submit]");
  await page.waitForSelector("[data-screen=room]");
  return page;
}

async function sample(page) {
  const frame = page.frames().find(f => f.parentFrame() === page.mainFrame() && f.url().startsWith("https://kodikplayer.com/"));
  return frame?.evaluate(() => {
    const videos = Array.from(document.querySelectorAll("video"));
    const v = videos.find(v => v.duration > 1000 && v.videoWidth);
    if (!v || videos.some(other => other !== v && !other.paused)) return null;
    return { time: v.currentTime, paused: v.paused, audio: !v.muted && v.volume > 0 &&
      (v.webkitAudioDecodedByteCount > 0 || v.mozHasAudio === true) };
  }).catch(() => null);
}

async function aligned(pages, minimum, paused, seconds = 100) {
  let values;
  for (let i = 0; i < seconds; i++) {
    await wait(1000);
    values = await Promise.all(pages.map(sample));
    if (values.every(v => v && v.time >= minimum && v.paused === paused && (paused || v.audio)) &&
        values.every(v => Math.abs(v.time - values[0].time) <= 1)) {
      console.log("Aligned", values);
      return values[0].time;
    }
  }
  await Promise.all(pages.map((page, i) => page.screenshot({ path: join(root, "failure-" + i + ".png") })));
  throw Error("No synchronized episodes: " + JSON.stringify(values));
}

try {
  await waitForHealth(port);
  await host.connect();
  const joined = host.waitFor(m => m.type === "joined");
  host.send({ type: "create_room", name: "W6", visibility: "private", everyone_controls: true });
  const room = (await joined).snapshot.room;
  const first = await guest("chrome", room);
  const add = () => first.click(tid("queue-add-btn"));
  await first.type(tid("queue-url-input"), "https://animego.me/anime/o-moyem-pererozhdenii-v-mech-2-3805");
  await add();
  await first.waitForSelector(tid("episode-number"), { visible: true });
  await first.select(tid("episode-number"), "2");
  await first.waitForFunction(() => Array.from(document.querySelector('[data-testid="episode-voice"]').options)
    .some(o => o.value === "AniDUB"));
  await first.select(tid("episode-voice"), "AniDUB");
  await first.click(tid("episode-next"));
  await first.screenshot({ path: join(root, "picker.png") });
  const queued = host.waitFor(m => m.type === "queue" && m.queue.items.length === 2, 30000);
  await add();
  const [a, b] = (await queued).queue.items;
  assert.ok(a.locator !== b.locator && a.author === "AniDUB" && b.author === a.author);
  assert.match(a.title, /Серия 2/);
  assert.match(b.title, /Серия 3/);
  const direct = "https://kodikplayer.com/seria/1675444/8f5ae48e42bf98760ed65f5d0ee3d8c3/720p";
  await first.type(tid("queue-url-input"), direct);
  await add();
  await first.waitForSelector(tid("episode-voice"), { visible: true });
  const third = host.waitFor(m => m.type === "queue" && m.queue.items.length === 3);
  await add();
  const c = (await third).queue.items[2];
  assert.equal(c.locator, direct);
  host.send({ type: "status", status: { item: a.id, rev: host.playback.rev, state: "ready", pos: 0, drift: 0, rtt: 1, away: true } });
  host.send({ type: "pause", item: a.id, pos: 600 });
  await first.click(tid("watch-sound-btn"));
  await aligned([first], 599, true);
  await first.click(tid("play-pause-btn"));
  await aligned([first], 603, false);
  const late = await guest("firefox", room);
  await late.click(tid("watch-sound-btn"));
  const pages = [first, late];
  // Kodik иногда запускает преролл через несколько секунд после первого кадра серии.
  await wait(35000);
  const before = await aligned(pages, 604, false);
  await first.click(tid("seek-fwd-btn"));
  await aligned(pages, before + 9, false, 8);
  await first.click(tid("play-pause-btn"));
  await aligned(pages, before + 9, true, 8);
  await Promise.all(pages.map((page, i) => page.screenshot({ path: join(root, "paused-" + i + ".png") })));
  for (const item of [b, c]) {
    const changed = host.waitFor(m => m.type === "playback" && m.playback.timeline.item === item.id);
    await first.click(tid("next-btn"));
    await changed;
    for (const page of pages) {
      await page.waitForFunction(url => {
        const frames = document.querySelectorAll(".player-host iframe");
        return frames.length === 1 && new URL(frames[0].src).pathname === new URL(url).pathname;
      }, {}, item.locator);
    }
    await wait(35000);
    await aligned(pages, 2, false);
    await first.screenshot({ path: join(root, item.id + ".png") });
  }
  console.log("W6 OK");
} finally {
  await Promise.all(browsers.map(b => b.close()));
  host.close();
  server.kill();
  await proxy.close();
  await rm(join(root, "data"), { recursive: true, force: true });
}
