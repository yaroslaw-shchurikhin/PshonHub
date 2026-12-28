export function createRoomState() {
  return {
    roomId: "",
    memberId: "",
    settings: {
      name: "",
      visibility: "private",
      has_password: false,
      buffering: "pause_all",
      default_perms: { control: true, queue: true, stream: true },
      auto_advance: true,
      repeat: "off",
    },
    members: [],
    statuses: [],
    queue: { items: [], rev: 0 },
    playback: {
      timeline: { item: "", paused: true, pos: 0, ref: 0, rate: 1 },
      hold: "none",
      rev: 0,
      live: false,
      shifted: false,
    },
    streams: [],
    features: [],
    reload: { serial: 0, item: "", by: "" },
  };
}

export function applySnapshot(state, memberId, snapshot, features = state.features) {
  const next = createRoomState();
  next.roomId = snapshot?.room || "";
  next.memberId = memberId || "";
  next.features = Array.isArray(features) ? [...features] : [];
  next.reload = { ...state.reload };
  if (snapshot?.settings) {
    next.settings = { ...next.settings, ...snapshot.settings };
  }
  next.members = Array.isArray(snapshot?.members) ? [...snapshot.members] : [];
  next.statuses = Array.isArray(snapshot?.statuses) ? [...snapshot.statuses] : [];
  if (snapshot?.queue) {
    next.queue = {
      items: Array.isArray(snapshot.queue.items) ? [...snapshot.queue.items] : [],
      rev: Number(snapshot.queue.rev || 0),
    };
  }
  if (snapshot?.playback) {
    next.playback = {
      ...next.playback,
      ...snapshot.playback,
      timeline: { ...next.playback.timeline, ...(snapshot.playback.timeline || {}) },
    };
  }
  return next;
}

export function applyQueue(state, queue) {
  if (!queue) return state;
  const rev = Number(queue.rev || 0);
  if (rev < state.queue.rev) return state;
  return {
    ...state,
    queue: {
      items: Array.isArray(queue.items) ? [...queue.items] : [],
      rev,
    },
  };
}

export function applyPlayback(state, playback) {
  if (!playback) return state;
  const rev = Number(playback.rev || 0);
  if (rev < state.playback.rev) return state;
  return {
    ...state,
    playback: {
      ...state.playback,
      ...playback,
      timeline: { ...state.playback.timeline, ...(playback.timeline || {}) },
      rev,
    },
  };
}

export function applyMembers(state, members) {
  if (!Array.isArray(members)) return state;
  const ids = new Set(members.map((m) => m.id));
  return {
    ...state,
    members: [...members],
    statuses: state.statuses.filter((s) => ids.has(s.member)),
  };
}

export function applyMemberStatus(state, status) {
  if (!status || !status.member) return state;
  const rest = state.statuses.filter((s) => s.member !== status.member);
  rest.push(status);
  return { ...state, statuses: rest };
}

export function applySettings(state, settings) {
  if (!settings) return state;
  return {
    ...state,
    settings: { ...state.settings, ...settings },
  };
}

export function applyStreams(state, streams) {
  if (!Array.isArray(streams)) return state;
  return { ...state, streams: [...streams] };
}

export function applyReload(state, msg) {
  if (!msg) return state;
  return {
    ...state,
    reload: {
      serial: (state.reload?.serial || 0) + 1,
      item: msg.item || "",
      by: msg.by || "",
    },
  };
}

export function canControl(state) {
  const self = getSelfMember(state);
  return Boolean(self && (self.role === "owner" || self.perms?.control));
}

export function canEditQueue(state) {
  const self = getSelfMember(state);
  return Boolean(self && (self.role === "owner" || self.perms?.queue));
}

export function canPlayOrNext(state) {
  return canControl(state) && canEditQueue(state);
}

export function serverSupports(state, feature) {
  return Array.isArray(state.features) && state.features.includes(feature);
}

export function getCurrentItem(state) {
  const id = state.playback?.timeline?.item;
  if (!id) return null;
  return state.queue.items.find((item) => item.id === id) || null;
}

export function getSelfMember(state) {
  return state.members.find((m) => m.id === state.memberId) || null;
}

export function getHumanMembers(state) {
  return state.members.filter((m) => !m.companion);
}

export function computePositionSec(state, nowMs, serverOffsetMs = 0) {
  const pb = state.playback;
  const tl = pb?.timeline;
  if (!tl || !tl.item) return 0;
  if (pb.live && !pb.shifted) return 0;
  let pos = Number(tl.pos || 0);
  if (!tl.paused && pb.hold === "none") {
    const serverNow = nowMs + serverOffsetMs;
    const elapsedMs = Math.max(0, serverNow - Number(tl.ref || 0));
    pos += (elapsedMs / 1000) * Number(tl.rate || 1);
  }
  const item = getCurrentItem(state);
  if (item && Number(item.duration) > 0) {
    pos = Math.min(pos, Number(item.duration));
  }
  return Math.max(0, pos);
}
