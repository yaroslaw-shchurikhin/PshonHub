import { appendFileSync, mkdirSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { setTimeout as wait } from "node:timers/promises";
import { pathToFileURL } from "node:url";

const [, , invitation, output, duration, ...names] = process.argv;
const seconds = Number(duration);
if (!invitation || !output || !Number.isInteger(seconds) || seconds < 1 || !names.length) {
  throw Error("Usage: node web/tests/w7_guests.mjs https://host/r/id output seconds chrome firefox [edge ...]");
}
const url = new URL(invitation);
if (url.protocol !== "https:" || !/^\/r\/[a-zA-Z0-9_-]+$/.test(url.pathname) ||
    url.username || url.password || url.search || url.hash) throw Error("Expected an HTTPS room invitation");
const { default: puppeteer } = await import(process.env.PUPPETEER_CORE_PATH
  ? pathToFileURL(process.env.PUPPETEER_CORE_PATH).href : "puppeteer-core");
const paths = {
  chrome: process.env.CHROME_BIN || "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
  firefox: process.env.FIREFOX_BIN || "/Applications/Firefox.app/Contents/MacOS/firefox",
  edge: process.env.EDGE_BIN || "/Applications/Microsoft Edge.app/Contents/MacOS/Microsoft Edge",
};
mkdirSync(output);
const browsers = [];
const tid = name => '[data-testid="' + name + '"]';
const pages = [];
const hosts = new Set(["www.youtube.com", "player.twitch.tv", "player.kick.com", "kodikplayer.com"]);

async function sample(page) {
  const frame = page.frames().find(f => {
    try { return hosts.has(new URL(f.url()).hostname); } catch { return false; }
  }) || page.mainFrame();
  return frame.evaluate(() => {
    const v = Array.from(document.querySelectorAll("video")).find(v => v.videoWidth);
    return [location.hostname, v?.currentTime, v?.videoWidth, v?.paused, v?.muted, v?.volume,
      v?.webkitAudioDecodedByteCount || v?.mozHasAudio, v?.duration];
  }).catch(() => null);
}

try {
  for (const name of names) {
    if (!Object.hasOwn(paths, name)) throw Error("Unknown browser");
    const browser = await puppeteer.launch({
      browser: name === "firefox" ? name : "chrome", executablePath: paths[name], headless: true,
    });
    browsers.push(browser);
    console.log(name, await browser.version());
    const page = await browser.newPage();
    await page.setViewport({ width: 1280, height: 720 });
    await page.goto(url.href, { waitUntil: "domcontentloaded" });
    await page.type("input[name=name]", "W7-" + name + "-" + pages.length);
    await page.click("button[type=submit]");
    await page.waitForSelector("[data-screen=room]");
    await page.waitForSelector(tid("watch-sound-btn"), { visible: true });
    await page.click(tid("watch-sound-btn"));
    pages.push(page);
  }
  const start = Date.now();
  for (let i = 0; i < seconds; i++) {
    await wait(Math.max(0, start + i * 1000 - Date.now()));
    const now = Date.now();
    const values = await Promise.all(pages.map(sample));
    const count = await pages[0].$$eval(".member-chip", els => els.length).catch(() => null);
    appendFileSync(join(output, "samples.jsonl"), JSON.stringify([now, count, ...values]) + "\n");
    if (i % 60 === 15) {
      await Promise.all(pages.map(async (page, index) => {
        const image = await page.screenshot({ type: "jpeg", quality: 70 });
        writeFileSync(join(output, i + "-" + index + ".jpg"), image);
      }));
    }
  }
} finally {
  await Promise.allSettled(pages.map(page => page.click(tid("leave-btn"))));
  await Promise.allSettled(browsers.map(browser => browser.close()));
}
