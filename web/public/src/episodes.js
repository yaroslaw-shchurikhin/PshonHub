const kodikHosts = new Set(["kodikplayer.com", "kodik.info", "kodik.cc", "kodik.biz", "kodikdb.com",
  "aniqit.com", "anivod.com", "kodik-storage.com"]);

export function episodeLink(raw) {
  const text = String(raw || "").trim();
  if (!text || text.length > 2048) return null;
  let url;
  try {
    url = new URL(/^https?:\/\//i.test(text) ? text : "https://" + text.replace(/^\/\//, ""));
  } catch {
    return null;
  }
  if (url.port || url.username || url.password) return null;
  const host = url.hostname.replace(/^www\./, "");
  const path = url.pathname.replace(/\/$/, "");
  const anime = host === "animego.me" && /^\/anime\/[a-z\d-]{1,250}-\d{1,10}$/i.test(path);
  const direct = kodikHosts.has(host) && /^\/(?:video|seria|serial)\/\d{1,12}\/[a-z0-9]{16,96}(?:\/\d{3,4}p)?$/i.test(path);
  if (!anime && !direct) return null;
  const clean = new URL("https://" + host + path);
  const hash = new URLSearchParams(url.hash.slice(1));
  for (const key of ["season", "episode"]) {
    for (const alias of key === "episode" ? ["episode", "ep", "seria"] : ["season"]) {
      const n = url.searchParams.get(alias) || hash.get(alias);
      if (n && /^[1-9]\d{0,5}$/.test(n)) {
        clean.searchParams.set(key, n);
        break;
      }
    }
  }
  const age = url.searchParams.get("min_age");
  if (direct && /^\d{1,2}$/.test(age)) clean.searchParams.set("min_age", age);
  return { anime, locator: clean.href, episode: Number(clean.searchParams.get("episode")) || 0 };
}

export function episodeForItem(item) {
  if (!["kodik", "animego"].includes(item?.source)) return null;
  return episodeLink(item.locator);
}

export async function episodeChoices(link, episode = link.episode, signal) {
  const params = new URLSearchParams({ url: link.locator, episode: String(episode) });
  const response = await fetch("/api/episodes?" + params, { signal, credentials: "omit" });
  if (!response.ok || !response.headers.get("content-type")?.includes("application/json")) {
    throw new Error("Список серий недоступен. Повторите попытку или вставьте прямую ссылку Kodik.");
  }
  return response.json();
}

export function episodeItem(catalog, voice) {
  const link = episodeLink(voice?.locator);
  if (!link || link.anime) throw new Error("Для серии нет прямой ссылки Kodik.");
  const parts = [catalog.title, catalog.episode && "Серия " + catalog.episode, voice.name].filter(Boolean);
  return {
    source: "kodik", locator: link.locator, title: parts.join(" · ") || "Kodik",
    author: voice.name || "", duration: 0, live: false,
  };
}
