import { episodeLink } from "./episodes.js";
const VIDEO_ID_RE = /^[A-Za-z0-9_-]{11}$/;
const YOUTUBE_HOSTS = new Set([
  "youtube.com",
  "www.youtube.com",
  "m.youtube.com",
  "music.youtube.com",
  "youtu.be",
  "youtube-nocookie.com",
  "www.youtube-nocookie.com",
]);

function cleanInput(raw) {
  let s = String(raw || "").trim();
  if ((s.startsWith("<") && s.endsWith(">")) || (s.startsWith('"') && s.endsWith('"')) || (s.startsWith("'") && s.endsWith("'"))) {
    s = s.slice(1, -1).trim();
  }
  return s;
}

function parseUrlLoose(text) {
  try {
    return new URL(text);
  } catch {
    if (/^[a-z0-9.-]+\.[a-z]{2,}(?:[/:?#]|$)/i.test(text)) {
      try {
        return new URL(`https://${text}`);
      } catch {
        return null;
      }
    }
    return null;
  }
}

export function extractYouTubeVideoId(raw) {
  const input = cleanInput(raw);
  if (!input) return null;
  if (VIDEO_ID_RE.test(input)) {
    return input;
  }
  const url = parseUrlLoose(input);
  if (!url || (url.protocol !== "https:" && url.protocol !== "http:")) {
    return null;
  }
  const host = url.hostname.toLowerCase();
  if (!YOUTUBE_HOSTS.has(host)) {
    return null;
  }
  if (host === "youtu.be") {
    const id = url.pathname.slice(1, 12);
    return VIDEO_ID_RE.test(id) ? id : null;
  }
  const v = url.searchParams.get("v");
  if (v && VIDEO_ID_RE.test(v)) {
    return v;
  }
  for (const prefix of ["/shorts/", "/live/", "/embed/", "/v/"]) {
    if (url.pathname.startsWith(prefix)) {
      const id = url.pathname.slice(prefix.length, prefix.length + 11);
      if (VIDEO_ID_RE.test(id)) {
        return id;
      }
    }
  }
  return null;
}

export function parseWebMediaInput(raw) {
  const input = cleanInput(raw);
  if (!input) {
    return { ok: false, reason: "Вставьте ссылку на видео, канал или серию." };
  }
  const videoId = extractYouTubeVideoId(input);
  if (videoId) {
    return {
      ok: true,
      videoId,
      item: {
        source: "youtube",
        locator: `https://www.youtube.com/watch?v=${videoId}`,
        title: "",
        thumbnail: `https://i.ytimg.com/vi/${videoId}/hqdefault.jpg`,
        duration: 0,
        live: false,
      },
    };
  }
  const url = parseUrlLoose(input);
  const episode = episodeLink(input);
  if (episode) return { ok: true, episode };
  const channel = parseChannel(url);
  if (channel) {
    return {
      ok: true,
      item: {
        source: channel.platform === "kick" ? "web" : "twitch",
        locator: channel.locator,
        title: channel.name,
        duration: 0,
        live: true,
      },
    };
  }
  if (url && YOUTUBE_HOSTS.has(url.hostname.toLowerCase()) && url.searchParams.has("list")) {
    return { ok: false, reason: "В веб-клиенте пока поддерживаются отдельные видео YouTube, а не плейлисты." };
  }
  return { ok: false, reason: "Поддерживаются YouTube, каналы Twitch и Kick, страницы AnimeGO и ссылки Kodik." };
}

export function youtubeVideoIdForItem(item) {
  if (!item || String(item.source || "").toLowerCase() !== "youtube") {
    return null;
  }
  return extractYouTubeVideoId(item.locator);
}

const twitchPages = new Set(["directory", "settings", "search", "p", "downloads", "jobs", "videos", "clip", "clips", "subs", "wallet"]);
const kickPages = new Set(["categories", "category", "browse", "following", "search", "video", "videos", "clips", "api"]);

function parseChannel(url) {
  if (!url || !["http:", "https:"].includes(url.protocol) || url.username || url.password || url.port) return null;
  const name = url.pathname.match(/^\/([a-z0-9_-]{1,64})\/?$/i)?.[1].toLowerCase();
  if (!name) return null;
  if (["twitch.tv", "www.twitch.tv", "m.twitch.tv"].includes(url.hostname) && !twitchPages.has(name)) {
    return { platform: "twitch", name, locator: "https://www.twitch.tv/" + name };
  }
  if (["kick.com", "www.kick.com"].includes(url.hostname) && !kickPages.has(name)) {
    return { platform: "kick", name, locator: "https://kick.com/" + name };
  }
  return null;
}

export function channelForItem(item) {
  if (!["twitch", "kick", "web"].includes(item?.source)) return null;
  const channel = parseChannel(parseUrlLoose(item.locator));
  if (channel && (item.source === channel.platform || (item.source === "web" && channel.platform === "kick"))) {
    return channel;
  }
  return null;
}
