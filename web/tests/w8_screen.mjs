// W8: «Показать всем» на опубликованном сайте. Ведущий — настольное приложение (`--selftest-live stream`),
// создаёт публичную комнату «Самотест трансляции». Скрипт ставит эфир в очередь как участник протокола,
// а веб-гости в Chrome и Firefox должны получить видео и звук.
// Использование: PUPPETEER_CORE_PATH=... node web/tests/w8_screen.mjs https://host wss://host/ws chrome firefox
import { setTimeout as wait } from "node:timers/promises";
import { pathToFileURL } from "node:url";

const [, , origin, wsUrl, ...names] = process.argv;
if (!origin || !wsUrl || !names.length) throw Error("Usage: node web/tests/w8_screen.mjs https://host wss://host/ws chrome firefox");
const { default: puppeteer } = await import(process.env.PUPPETEER_CORE_PATH
  ? pathToFileURL(process.env.PUPPETEER_CORE_PATH).href : "puppeteer-core");
const paths = {
  chrome: process.env.CHROME_BIN || "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
  firefox: process.env.FIREFOX_BIN || "/Applications/Firefox.app/Contents/MacOS/firefox",
};
const tid = name => '[data-testid="' + name + '"]';
const roomName = "Самотест трансляции";

function connect() {
  const ws = new WebSocket(wsUrl);
  const messages = [];
  const waiters = [];
  ws.onmessage = event => {
    const m = JSON.parse(event.data);
    messages.push(m);
    for (const w of [...waiters]) if (w.pred(m)) { waiters.splice(waiters.indexOf(w), 1); w.resolve(m); }
  };
  const waitFor = (pred, ms = 15000) => new Promise((resolve, reject) => {
    const found = messages.find(pred);
    if (found) return resolve(found);
    const timer = setTimeout(() => reject(Error("timeout")), ms);
    waiters.push({ pred, resolve: m => { clearTimeout(timer); resolve(m); } });
  });
  const send = obj => ws.send(JSON.stringify(obj));
  return new Promise((resolve, reject) => {
    ws.onerror = () => reject(Error("ws error"));
    ws.onopen = () => send({ type: "hello", protocol: 1, client: "pshonhub/1.6.0", name: "W8 controller" });
    waitFor(m => m.type === "welcome").then(() => resolve({ ws, send, waitFor, messages }));
  });
}

async function findRoom(client) {
  for (let i = 0; i < 90; i++) {
    client.send({ type: "list_rooms" });
    try {
      const list = await client.waitFor(m => m.type === "room_list" && m.rooms.some(r => r.name === roomName), 1500);
      const room = list.rooms.find(r => r.name === roomName);
      if (room) return room.id;
    } catch { /* ждём */ }
    client.messages.length = 0;
    await wait(1000);
  }
  throw Error("room not found");
}

async function sample(page) {
  return page.evaluate(() => {
    const v = document.querySelector("video");
    return v ? { width: v.videoWidth, time: v.currentTime, paused: v.paused, muted: v.muted, volume: v.volume,
      frames: v.getVideoPlaybackQuality?.().totalVideoFrames || v.mozPaintedFrames || 0, tracks: v.srcObject?.getTracks().map(t => t.kind) ?? null } : null;
  });
}

const controller = await connect();
const roomId = await findRoom(controller);
controller.send({ type: "join_room", room: roomId });
const joined = await controller.waitFor(m => m.type === "joined" || m.type === "error");
if (joined.type === "error") throw Error(joined.code);
let streams = joined.snapshot.streams;
if (!streams?.length) streams = (await controller.waitFor(m => m.type === "streams" && m.streams.length, 30000)).streams;
const stream = streams[0].id;
console.log("room", roomId, "stream", stream);

const browsers = [];
const pages = [];
const result = [];
try {
  for (const name of names) {
    const browser = await puppeteer.launch({ browser: name, executablePath: paths[name], headless: true });
    browsers.push(browser);
    const page = await browser.newPage();
    await page.setViewport({ width: 1280, height: 720 });
    await page.goto(origin + "/r/" + roomId);
    await page.type('input[name="name"]', "W8-" + name);
    await page.click('button[type="submit"]');
    await page.waitForSelector('[data-screen="room"]');
    pages.push({ name, version: await browser.version(), page });
  }
  controller.send({ type: "queue_add", mode: "play", items: [{ source: "live", locator: "stream:" + stream }] });
  const played = await controller.waitFor(m => m.type === "playback" || m.type === "error", 20000);
  if (played.type === "error") throw Error(played.code);
  for (const entry of pages) {
    await entry.page.waitForSelector(tid("watch-sound-btn"), { visible: true, timeout: 30000 });
    await entry.page.click(tid("watch-sound-btn"));
  }
  await wait(12000);
  for (const entry of pages) {
    const first = await sample(entry.page);
    await wait(3000);
    const second = await sample(entry.page);
    await entry.page.screenshot({ path: "/tmp/ph-w8-" + entry.name + "-screen.png" });
    result.push({ browser: entry.name, version: entry.version, first, second,
      ok: Boolean(second && second.width > 0 && !second.paused && !second.muted && second.volume > 0 && second.tracks?.includes("audio") && second.frames > (first?.frames ?? 0)) });
  }
  console.log(JSON.stringify(result, null, 2));
  if (result.some(r => !r.ok)) process.exitCode = 1;
} finally {
  await Promise.allSettled(pages.map(e => e.page.click(tid("leave-btn"))));
  await Promise.allSettled(browsers.map(b => b.close()));
  controller.send({ type: "leave_room" });
  controller.ws.close();
}
