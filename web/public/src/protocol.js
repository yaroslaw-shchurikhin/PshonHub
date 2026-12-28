export const PROTOCOL_VERSION = 1;
export const CLIENT_ID = "pshonhub-web/0.1";
export const MAX_NAME_BYTES = 64;
export const MAX_PASSWORD_BYTES = 128;

export function helloMsg(name) {
  return {
    type: "hello",
    protocol: PROTOCOL_VERSION,
    client: CLIENT_ID,
    name: String(name || "").trim() || "Гость",
  };
}

export function listRoomsMsg(seq) {
  return seq ? { type: "list_rooms", seq } : { type: "list_rooms" };
}

export function joinRoomMsg(room, password = "", seq) {
  const msg = { type: "join_room", room };
  if (password) {
    msg.password = password;
  }
  if (seq) {
    msg.seq = seq;
  }
  return msg;
}

export function resumeMsg(room, memberId, token, seq) {
  const msg = { type: "resume", room, member_id: memberId, token };
  if (seq) {
    msg.seq = seq;
  }
  return msg;
}

export function leaveRoomMsg() {
  return { type: "leave_room" };
}

export function pingMsg(t0) {
  return { type: "ping", t0 };
}

export function playMsg(item, pos, seq) {
  const msg = { type: "play", item };
  if (Number.isFinite(pos) && pos >= 0) msg.pos = pos;
  if (seq) msg.seq = seq;
  return msg;
}

export function pauseMsg(item, pos, seq) {
  const msg = { type: "pause", item, pos: Math.max(0, Number(pos) || 0) };
  if (seq) msg.seq = seq;
  return msg;
}

export function seekMsg(item, pos, seq) {
  const msg = { type: "seek", item, pos: Math.max(0, Number(pos) || 0) };
  if (seq) msg.seq = seq;
  return msg;
}

export function setRateMsg(item, rate, seq) {
  const msg = { type: "set_rate", item, rate };
  if (seq) msg.seq = seq;
  return msg;
}

export function itemEndedMsg(item) {
  return { type: "item_ended", item };
}

export function statusMsg({ state, item = "", pos = 0, rev = 0, rtt = 0, drift = 0, error = "", away = false }) {
  const status = {
    state,
    item,
    pos: Math.max(0, Number(pos) || 0),
    rev: Number(rev) || 0,
    rtt: Math.max(0, Math.round(Number(rtt) || 0)),
    drift: Number.isFinite(drift) ? Number(drift.toFixed(3)) : 0,
  };
  if (away) status.away = true;
  if (state === "error" && error) status.error = String(error).slice(0, 160);
  return { type: "status", status };
}

export function queueAddMsg(items, mode = "end", seq) {
  const msg = { type: "queue_add", items, mode };
  if (seq) msg.seq = seq;
  return msg;
}

export function queueRemoveMsg(item, seq) {
  const msg = { type: "queue_remove", item };
  if (seq) msg.seq = seq;
  return msg;
}

export function queueMoveMsg(item, index, seq) {
  const msg = { type: "queue_move", item, index };
  if (seq) msg.seq = seq;
  return msg;
}

export function queuePlayMsg(item, seq) {
  const msg = { type: "queue_play", item };
  if (seq) msg.seq = seq;
  return msg;
}

export function queueNextMsg(from, seq) {
  const msg = { type: "queue_next", from };
  if (seq) msg.seq = seq;
  return msg;
}

export function queueUpdateMsg(item, seq) {
  const msg = { type: "queue_update", item };
  if (seq) msg.seq = seq;
  return msg;
}

export function formatYouTubeError(code) {
  switch (Number(code)) {
    case 2:
      return "Неверная ссылка на видео YouTube.";
    case 5:
      return "Плеер YouTube не смог воспроизвести видео (код 5). Откройте ролик на YouTube в этом браузере. Если потребуется, войдите и повторите попытку здесь.";
    case 100:
      return "Видео YouTube удалено или скрыто автором.";
    case 101:
    case 150:
      return `YouTube не разрешил воспроизведение во встроенном плеере (код ${code}). Проверьте доступ на YouTube. Если потребуется, войдите и повторите попытку здесь.`;
    default:
      return `Не удалось воспроизвести видео YouTube (код ${code}).`;
  }
}

export function formatError(code, message, { passwordSubmitted = false } = {}) {
  switch (code) {
    case "room_not_found":
      return {
        kind: "room_not_found",
        text: "Комната не найдена. Проверьте ссылку или уточните у ведущего, не закрыта ли она.",
      };
    case "wrong_password":
      if (passwordSubmitted) {
        return { kind: "wrong_password", text: "Неверный пароль комнаты." };
      }
      return {
        kind: "password_required",
        text: "Комната защищена паролем. Введите пароль для входа.",
      };
    case "room_full":
      return { kind: "room_full", text: "В комнате больше нет свободных мест." };
    case "rate_limited":
      return { kind: "rate_limited", text: "Слишком много попыток. Подождите немного и попробуйте снова." };
    case "resume_failed":
      return {
        kind: "resume_failed",
        text: "Сеанс в комнате истёк или был закрыт. Войдите в комнату заново.",
      };
    case "unsupported_protocol":
      return {
        kind: "unsupported_protocol",
        text: "Версия протокола сервера несовместима с веб-клиентом.",
      };
    case "server_full":
      return { kind: "server_full", text: "Сервер сейчас перегружен. Попробуйте чуть позже." };
    case "permission_denied":
      return { kind: "permission_denied", text: "Недостаточно прав для этого действия." };
    case "connection_failed":
      return {
        kind: "connection_failed",
        text: "Не удалось подключиться к серверу. Проверьте соединение и повторите попытку.",
      };
    default:
      return {
        kind: code || "error",
        text: message || "Не удалось выполнить запрос.",
      };
  }
}

export function formatDuration(seconds) {
  if (!Number.isFinite(seconds) || seconds < 0) {
    return "0:00";
  }
  const total = Math.floor(seconds);
  const h = Math.floor(total / 3600);
  const m = Math.floor((total % 3600) / 60);
  const s = total % 60;
  if (h > 0) {
    return `${h}:${String(m).padStart(2, "0")}:${String(s).padStart(2, "0")}`;
  }
  return `${m}:${String(s).padStart(2, "0")}`;
}

const SOURCE_LABELS = {
  youtube: "YouTube",
  twitch: "Twitch",
  kick: "Kick",
  kodik: "Kodik",
  animego: "AnimeGO",
  live: "Экран ведущего",
  direct: "Ссылка",
};

export function sourceLabel(source) {
  const key = String(source || "").toLowerCase();
  return SOURCE_LABELS[key] || (key ? key : "Видео");
}
