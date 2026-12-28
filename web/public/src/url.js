const ROOM_ID_RE = /^[a-z0-9]{1,64}$/i;

export function parseRoomLocation(pathname) {
  if (typeof pathname !== "string") {
    return { ok: false, reason: "invalid_link" };
  }
  const match = pathname.match(/^\/r\/([^/]+)\/?$/);
  if (!match || !ROOM_ID_RE.test(match[1])) {
    return { ok: false, reason: "invalid_link" };
  }
  return { ok: true, roomId: match[1].toLowerCase() };
}

export function wsUrlForLocation(loc) {
  const scheme = loc.protocol === "https:" ? "wss://" : "ws://";
  return `${scheme}${loc.host}/ws`;
}

export function safeHttpUrl(raw) {
  if (typeof raw !== "string" || !raw.trim()) {
    return null;
  }
  try {
    const parsed = new URL(raw);
    if (parsed.protocol !== "https:" && parsed.protocol !== "http:") {
      return null;
    }
    return parsed.href;
  } catch {
    return null;
  }
}
