import { createServer } from "node:http";
import { pathToFileURL } from "node:url";
import { episodeLink } from "./public/src/episodes.js";

const cache = new Map();
const inFlight = new Map();
const maxBytes = 2 * 1024 * 1024;
const attr = (tag, name) => tag.match(new RegExp('\\s' + name + '\\s*=\\s*["\']([^"\']*)["\']', "i"))?.[1]
  ?.replaceAll("&amp;", "&").replaceAll("&quot;", '"').replaceAll("&#039;", "'") || "";

async function readPage(url, referer) {
  const headers = referer ? { Referer: referer, "X-Requested-With": "XMLHttpRequest" } : {};
  const response = await fetch(url, { headers, redirect: "error", signal: AbortSignal.timeout(12000) });
  if (!response.ok || !/^(?:text\/html|application\/json)/i.test(response.headers.get("content-type") || "")) {
    await response.body?.cancel();
    throw Error("Source unavailable");
  }
  let length = 0;
  const chunks = [];
  for await (const chunk of response.body) {
    length += chunk.length;
    if (length > maxBytes) throw Error("Page too large");
    chunks.push(chunk);
  }
  const text = Buffer.concat(chunks).toString();
  return text.trimStart().startsWith("{") ? JSON.parse(text).data.content : text;
}

function page(url, referer = "") {
  const entry = cache.get(url);
  if (entry?.expires > Date.now()) return entry.html;
  if (inFlight.has(url)) return inFlight.get(url);
  if (inFlight.size >= 8) throw Error("Busy");
  const task = readPage(url, referer).then(html => {
    if (cache.size >= 32) cache.delete(cache.keys().next().value);
    cache.set(url, { html, expires: Date.now() + 300000 });
    return html;
  }).finally(() => inFlight.delete(url));
  inFlight.set(url, task);
  return task;
}

function tags(html) {
  return html.match(/<[^<>]{1,4096}>/g) || [];
}

function number(value) {
  return /^[1-9]\d{0,9}$/.test(value) ? Number(value) : 0;
}

function voices(html) {
  const choices = [];
  for (const tag of tags(html)) {
    if (choices.length === 100) break;
    const link = episodeLink(attr(tag, "data-player"));
    const id = number(attr(tag, "data-translation-id"));
    if (link && !link.anime && id && !choices.some(v => v.id === id)) {
      choices.push({ id, name: attr(tag, "data-translation-title").slice(0, 30) || "Kodik", locator: link.locator });
    }
  }
  return choices;
}

export async function catalog(link, requested, load = page) {
  const url = new URL(link.locator);
  if (!link.anime) {
    if (requested && url.pathname.startsWith("/serial/")) url.searchParams.set("episode", requested);
    const html = await load(url.href);
    const options = tags(html).filter(tag => /^<option\s/i.test(tag));
    const choices = [{ id: 0, name: html.match(/var translationTitle\s*=\s*"([^"]{1,30})"/)?.[1] || "Оригинал ссылки", locator: url.href }];
    const episodes = [];
    for (const tag of options) {
      const type = attr(tag, "data-media-type");
      const id = number(attr(tag, "data-media-id"));
      const hash = attr(tag, "data-media-hash");
      if (type && id && hash && choices.length < 100) {
        const alt = episodeLink(url.origin + "/" + type + "/" + id + "/" + hash + "/720p" + url.search);
        if (alt && !choices.some(v => new URL(v.locator).pathname.split("/")[2] === String(id))) {
          choices.push({ id, name: attr(tag, "data-title").slice(0, 30) || String(id), locator: alt.locator });
        }
      } else if (url.pathname.startsWith("/serial/") && attr(tag, "data-hash") && number(attr(tag, "value"))) {
        episodes.push(number(attr(tag, "value")));
      }
    }
    return { title: "Kodik", episodes, episode: requested || episodes[0] || 0, voices: choices };
  }
  url.search = "";
  const html = await load(url.href);
  const meta = tags(html).find(tag => attr(tag, "property") === "og:title");
  const title = attr(meta || "", "content").replace(/ смотреть онлайн.*$/i, "").slice(0, 66) || "AnimeGO";
  const loader = html.match(/data-anime-player-loader-url-value=["'](\/player\/\d{1,10})["']/)?.[1];
  if (!loader) throw Error("No player");
  const player = await load(url.origin + loader, url.href);
  const ids = new Map();
  for (const tag of tags(player)) {
    const n = number(attr(tag, "data-episode-number"));
    const id = number(attr(tag, "data-episode"));
    if (n && id) ids.set(n, id);
  }
  const episodes = [...ids.keys()].sort((a, b) => a - b);
  const episode = requested || episodes[0] || 0;
  if (episode && !ids.has(episode)) throw Error("Unknown episode");
  const content = episode ? await load(url.origin + "/player/videos/" + ids.get(episode), url.href) : player;
  return { title, episodes, episode, voices: voices(content) };
}

export async function serveEpisodes(req, res) {
  res.setHeader("Content-Type", "application/json; charset=utf-8");
  res.setHeader("X-Content-Type-Options", "nosniff");
  if (!req.url.startsWith("/api/episodes?")) {
    res.writeHead(404).end("{}");
    return;
  }
  const params = new URLSearchParams(req.url.slice(req.url.indexOf("?") + 1));
  const link = episodeLink(params.get("url"));
  if (req.method !== "GET" || !link || !/^\d{1,6}$/.test(params.get("episode") || "0")) {
    res.writeHead(400).end("{}");
    return;
  }
  try {
    const result = await catalog(link, number(params.get("episode")) || link.episode);
    res.end(JSON.stringify(result));
  } catch {
    res.writeHead(502).end("{}");
  }
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  const server = createServer(serveEpisodes);
  server.listen(Number(process.env.PORT || 8081), "127.0.0.1", () => {
    console.log("Episode metadata on http://127.0.0.1:" + server.address().port);
  });
}
