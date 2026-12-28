import puppeteer from "puppeteer-core";
import { setTimeout as wait } from "node:timers/promises";

const [browser, executablePath, mode] = process.argv.slice(2);
const scenarios = {
  channels: [2, 3],
  anime: [4],
  youtube: [1],
  episode: [5],
  retry: [5, 4, 3, 2],
  room: [],
  live: [],
  all: [1, 2, 3, 4, 5],
};
if (mode && !Object.hasOwn(scenarios, mode))
  throw Error("Неизвестный сценарий");
const proxy = process.env.PSHONHUB_W1_PROXY === "1";
const app = await puppeteer.launch({
  browser,
  executablePath,
  headless: true,
  args:
    proxy && browser === "chrome"
      ? ["--proxy-server=socks5://127.0.0.1:2080"]
      : [],
  extraPrefsFirefox: proxy
    ? {
        "network.proxy.type": 1,
        "network.proxy.socks": "127.0.0.1",
        "network.proxy.socks_port": 2080,
        "network.proxy.socks_version": 5,
        "network.proxy.socks_remote_dns": true,
      }
    : {},
});
try {
  console.log(await app.version());
  const page = await app.newPage();
  page.on("response", (response) => {
    if (
      response.url().includes(".googlevideo.com/videoplayback") &&
      response.status() >= 400
    )
      console.log("googlevideo HTTP", response.status());
  });
  page.on("requestfailed", (request) => {
    if (request.url().includes(".googlevideo.com/videoplayback"))
      console.log("googlevideo", request.failure()?.errorText);
  });
  await page.setViewport({ width: 1280, height: 800 });
  await page.goto(
    process.env.PSHONHUB_W1_DOMAIN === "1"
      ? `https://pshonhub.mooo.com/?${new URLSearchParams({ twitch: process.env.W1_TWITCH || "stray228", kick: process.env.W1_KICK || "absi" })}`
      : "https://13.140.92.35:9443/",
  );
  if (!mode || ["live", "room", "all"].includes(mode)) {
    const result = await page.evaluate(async (live) => {
      function connect(command) {
        return new Promise((resolve, reject) => {
          const ws = new WebSocket("wss://" + location.host + "/ws");
          const send = (data) => ws.send(JSON.stringify(data));
          const timer = setTimeout(() => reject(Error("timeout")), 10000);
          ws.onerror = () => reject(Error("WSS"));
          ws.onopen = () =>
            send({ type: "hello", protocol: 1, client: "W1/1", name: "W1" });
          ws.onmessage = (event) => {
            const m = JSON.parse(event.data);
            if (m.type === "streams") window.streams = m.streams;
            if (m.type === "welcome") return send(command);
            if (m.type === "error") reject(Error(m.code));
            if (["joined", "room_list"].includes(m.type)) {
              clearTimeout(timer);
              resolve({ ws, send, m });
            }
          };
        });
      }
      if (live) {
        const list = await connect({ type: "list_rooms" });
        const room = list.m.rooms.find(
          (r) => r.name === "Самотест трансляции" && r.streams?.length,
        );
        list.ws.close();
        if (!room) throw Error("no stream");
        window.guest = await connect({ type: "join_room", room: room.id });
        return "joined";
      }
      const host = await connect({
        type: "create_room",
        name: "W1",
        visibility: "private",
        buffering: "continue",
        everyone_controls: false,
      });
      const guest = await connect({
        type: "join_room",
        room: host.m.snapshot.room,
      });
      const result = guest.m.snapshot.members.length;
      for (const peer of [guest, host]) {
        peer.send({ type: "leave_room" });
        peer.ws.close();
      }
      return { members: result };
    }, mode === "live");
    console.log(result);
    if (mode !== "live" && result.members !== 2)
      throw Error("Не подтверждён вход второго участника");
  }
  if (mode === "room") {
    await page.close();
  } else if (mode === "live") {
    await import("./live.mjs").then((m) => m.check(page));
  } else {
    page.on("console", (msg) => {
      if (/InvalidParent|frame-ancestors/i.test(msg.text()))
        console.log(msg.text().slice(0, 200));
    });
    for (const i of scenarios[mode || "all"]) {
      if (i !== 4) await page.setViewport({ width: 1280, height: 800 });
      await page.click("nav button:nth-child(" + i + ")");
      const videoId = process.env.W1_YOUTUBE || "M7lc1UVf-VE";
      if (i === 1 && process.env.W1_YOUTUBE) {
        if (!/^[a-zA-Z0-9_-]{11}$/.test(videoId))
          throw Error("Некорректный ID");
        await page.$eval(
          "iframe",
          (frame, id) => {
            const url = new URL(frame.src);
            url.pathname = "/embed/" + id;
            frame.src = url.href;
          },
          videoId,
        );
      }
      await wait(8000);
      if (i === 4) {
        const anime = page
          .frames()
          .find((f) => f.url().startsWith("https://animego.me/"));
        await page.setViewport({ width: 1550, height: 1050 });
        await page.evaluate(
          () => (document.querySelector("iframe").style.width = "1400px"),
        );
        await anime.click('a[href="#player"]');
        await anime.$eval("#player", (el) =>
          el.scrollIntoView({ block: "center", behavior: "instant" }),
        );
        await wait(4500);

        const episode = '[data-episode-number="2"] button';
        await anime.waitForSelector(episode, { visible: true, timeout: 15000 });
        await anime.click(episode);
        await wait(3000);
        await anime.click(
          '[data-anime-player-target="translation"][data-translation-id="1"]',
        );
        await wait(4500);
        console.log(
          "AnimeGO",
          await anime.evaluate(() =>
            document.querySelector("#player")?.innerText.slice(0, 250),
          ),
        );
        const player = page
          .frames()
          .find((f) => f.parentFrame() === anime && /kodik/.test(f.url()));
        if (!player) throw Error("Нет Kodik после выбора AniDUB");
        {
          const el = await player.frameElement();
          await el.scrollIntoView();
          await el.click();
          await player.waitForFunction(
            () =>
              Array.from(document.querySelectorAll("video")).some(
                (v) =>
                  v.duration > 1000 &&
                  !v.paused &&
                  v.currentTime > 4 &&
                  v.videoWidth > 0,
              ),
            { timeout: 150000, polling: 1000 },
          );
        }
      }
      if (i !== 4 && i !== 1) {
        const rect = await page.$eval("iframe", (f) => {
          const r = f.getBoundingClientRect();
          return [r.left + r.width / 2, r.top + r.height / 2];
        });
        const embedded = page
          .frames()
          .find((f) => f.parentFrame() === page.mainFrame());
        const paused = await embedded?.evaluate(
          () => document.querySelector("video")?.paused ?? true,
        );
        if (paused) await page.mouse.click(...rect);
        await wait(i === 5 ? 42000 : i === 2 ? 39000 : 6000);
      }
      if (i === 1) {
        await page.addScriptTag({ url: "https://www.youtube.com/iframe_api" });
        await page.waitForFunction(() => window.YT?.Player);
        await page.evaluate(() => {
          const start = document.createElement("button");
          start.id = "start";
          start.textContent = "Смотреть со звуком";
          new YT.Player(document.querySelector("iframe"), {
            events: {
              onReady: ({ target }) => {
                window.player = target;
                start.onclick = () => {
                  target.unMute();
                  target.playVideo();
                };
                document.querySelector("nav").append(start);
              },
              onError: ({ data }) => {
                window.youtubeError = data;
              },
            },
          });
        });
        await page.waitForSelector("#start");
        await page.click("#start");
        await page.waitForFunction(
          () =>
            window.youtubeError ||
            (player.getPlayerState() === 1 && player.getCurrentTime() > 2),
          { timeout: 45000 },
        );
        const result = await page.evaluate(async () => {
          if (window.youtubeError)
            throw Error("YouTube " + window.youtubeError);
          const p = window.player;
          const delay = (ms) =>
            new Promise((resolve) => setTimeout(resolve, ms));
          const before = p.getCurrentTime();
          p.pauseVideo();
          await delay(1200);
          const paused = p.getPlayerState();
          p.playVideo();
          await delay(1200);
          const resumed = p.getCurrentTime();
          p.seekTo(10, true);
          await delay(3500);
          const near = p.getCurrentTime();
          p.seekTo(60, true);
          for (let n = 0; n < 35; n++) {
            await delay(1000);
            if (
              window.youtubeError ||
              (p.getPlayerState() === 1 && p.getCurrentTime() > 61)
            )
              break;
          }
          return {
            before,
            paused,
            resumed,
            near,
            error: window.youtubeError,
            state: p.getPlayerState(),
            time: p.getCurrentTime(),
            mute: p.isMuted(),
          };
        });
        console.log("YouTube API", result);
        if (result.state !== 1 || result.time < 61) {
          console.log("Повторный запуск с 60 с");
          await page.evaluate(
            (id) =>
              window.player.loadVideoById({ videoId: id, startSeconds: 60 }),
            videoId,
          );
          await wait(12000);
          console.log(
            await page.evaluate(() => [
              player.getPlayerState(),
              player.getCurrentTime(),
              window.youtubeError,
            ]),
          );
        }
      }
      if (i === 5) {
        console.log(
          "Kodik API",
          await page.evaluate(async () => {
            const events = [];
            const origin = "https://kodikplayer.com";
            const player = document.querySelector("iframe").contentWindow;
            const record = (e) => {
              if (
                e.origin === origin &&
                e.source === player &&
                /^kodik_player_(time_update|play|pause|duration_update)$/.test(
                  e.data?.key,
                )
              )
                events.push([
                  e.data.key,
                  typeof e.data.value === "number" ? e.data.value : null,
                ]);
            };
            window.addEventListener("message", record);
            for (const method of ["pause", "seek", "play"]) {
              player.postMessage(
                { key: "kodik_player_api", value: { method, seconds: 60 } },
                origin,
              );
              await new Promise((r) => setTimeout(r, 2500));
            }
            window.removeEventListener("message", record);
            return events;
          }),
        );
      }
      for (const frame of page.frames().slice(1)) {
        if (
          frame.parentFrame() !== page.mainFrame() &&
          !(
            i === 4 &&
            frame.parentFrame()?.url().startsWith("https://animego.me/") &&
            frame.url().startsWith("https://kodikplayer.com/")
          )
        )
          continue;
        console.log(
          i,
          frame.url().split("?")[0].slice(0, 60),
          await frame
            .evaluate(async () => {
              const videos = Array.from(document.querySelectorAll("video"));
              const v = videos.find((item) => !item.paused) ?? videos[0];
              const state = () => [
                v.currentTime,
                v.paused,
                v.muted,
                v.volume,
                v.videoWidth,
                v.webkitAudioDecodedByteCount,
                v.mozHasAudio,
                v.duration,
              ];
              const result = [document.body?.innerText.slice(0, 140)];
              if (v) {
                result.push(state());
                v.muted = false;
                await Promise.race([
                  v.play().catch((e) => result.push(e.name)),
                  new Promise((r) => setTimeout(r, 2000)),
                ]);
                await new Promise((r) => setTimeout(r, 3000));
                result.push(state());
                v.pause();
                result.push(v.paused);
                if (
                  v.duration > 60 &&
                  v.duration < 86400 &&
                  Number.isFinite(v.duration)
                ) {
                  v.currentTime = 20;
                  await new Promise((r) => setTimeout(r, 1500));
                  result.push(state());
                }
              }
              return result;
            })
            .catch((e) => e.message),
        );
      }
    }
  }
} finally {
  await app.close();
}
