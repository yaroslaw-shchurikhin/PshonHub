import { ClockSync } from "./clock_sync.js";
import {
  formatError,
  helloMsg,
  itemEndedMsg,
  joinRoomMsg,
  leaveRoomMsg,
  listRoomsMsg,
  pauseMsg,
  pingMsg,
  playMsg,
  queueAddMsg,
  queueMoveMsg,
  queueNextMsg,
  queuePlayMsg,
  queueRemoveMsg,
  queueUpdateMsg,
  resumeMsg,
  seekMsg,
  setRateMsg,
  statusMsg,
} from "./protocol.js";
import {
  applyMemberStatus,
  applyMembers,
  applyPlayback,
  applyQueue,
  applyReload,
  applySettings,
  applySnapshot,
  applyStreams,
  createRoomState,
} from "./room_state.js";

const RECONNECT_DELAYS_MS = [1000, 2000, 4000, 8000, 15000];
const PING_BURST_COUNT = 6;
const PING_BURST_INTERVAL_MS = 150;
const PING_INTERVAL_MS = 2000;
const LEAVE_CLOSE_TIMEOUT_MS = 400;

function sessionKey(roomId) {
  return `pshonhub_web_session_${roomId}`;
}

export class RoomClient {
  constructor({
    wsUrl,
    roomId,
    WebSocketCtor = globalThis.WebSocket,
    storage = null,
    local = null,
    timers = globalThis,
    now = () => Date.now(),
    onChange = () => {},
    onStream = () => {},
    onCommandError = () => {},
  }) {
    this.wsUrl = wsUrl;
    this.roomId = roomId || "";
    this.WebSocketCtor = WebSocketCtor;
    this.storage = storage;
    this.local = local;
    this.timers = timers;
    this.now = now;
    this.onChange = onChange;
    this.onStream = onStream;
    this.onCommandError = onCommandError;

    this.phase = this.roomId ? "join" : "invalid_link";
    this.error = null;
    this.passwordRequired = false;
    this.savedName = this.readSavedName();
    this.state = createRoomState();
    this.clock = new ClockSync();
    this.features = [];
    this.leaveReason = "";

    this._ws = null;
    this._probeWs = null;
    this._welcomed = false;
    this._seq = 0;
    this._pendingJoin = null;
    this._pendingResume = null;
    this._credentials = null;
    this._reconnectAttempt = 0;
    this._reconnectTimer = null;
    this._pingTimer = null;
    this._burstLeft = 0;
    this._leaveTimer = null;
    this._destroyed = false;
  }

  readSavedName() {
    try {
      return this.local?.getItem("pshonhub_web_name") || "";
    } catch {
      return "";
    }
  }

  saveName(name) {
    this.savedName = name;
    try {
      this.local?.setItem("pshonhub_web_name", name);
    } catch {
      // ignore storage quota/privacy errors
    }
  }

  readSession() {
    if (!this.roomId || !this.storage) return null;
    try {
      const raw = this.storage.getItem(sessionKey(this.roomId));
      if (!raw) return null;
      const parsed = JSON.parse(raw);
      if (parsed?.room === this.roomId && parsed?.memberId && parsed?.token) {
        return parsed;
      }
    } catch {
      // ignore corrupt session
    }
    return null;
  }

  writeSession(creds) {
    if (!this.roomId || !this.storage) return;
    try {
      this.storage.setItem(sessionKey(this.roomId), JSON.stringify(creds));
    } catch {
      // ignore storage errors
    }
  }

  clearSession() {
    if (!this.roomId || !this.storage) return;
    try {
      this.storage.removeItem(sessionKey(this.roomId));
    } catch {
      // ignore
    }
  }

  emit() {
    if (!this._destroyed) {
      this.onChange(this.snapshotView());
    }
  }

  snapshotView() {
    return {
      phase: this.phase,
      roomId: this.roomId,
      error: this.error,
      passwordRequired: this.passwordRequired,
      savedName: this.savedName,
      state: this.state,
      serverOffsetMs: this.clock.offsetMs,
      rttMs: this.clock.rttMs,
      hasClockSync: this.clock.synced,
      leaveReason: this.leaveReason,
      commandsEnabled: this.phase === "in_room",
    };
  }

  serverNowMs() {
    return this.clock.serverNowMs(this.now());
  }

  sendRoomCommand(msg) {
    if (this.phase !== "in_room" || !this._welcomed || !this._ws) {
      return false;
    }
    this.sendRaw(msg);
    return true;
  }

  watchStream(stream, decode) {
    const seq = ++this._seq;
    return this.sendRoomCommand({ type: "stream_watch", stream, decode, seq }) ? seq : null;
  }

  play(itemId, pos) {
    return this.sendRoomCommand(playMsg(itemId, pos, ++this._seq));
  }

  pause(itemId, pos) {
    return this.sendRoomCommand(pauseMsg(itemId, pos, ++this._seq));
  }

  seek(itemId, pos) {
    return this.sendRoomCommand(seekMsg(itemId, pos, ++this._seq));
  }

  setRate(itemId, rate) {
    return this.sendRoomCommand(setRateMsg(itemId, rate, ++this._seq));
  }

  itemEnded(itemId) {
    return this.sendRoomCommand(itemEndedMsg(itemId));
  }

  sendStatus(status) {
    return this.sendRoomCommand(statusMsg({ ...status, rtt: this.clock.rttMs }));
  }

  queueAdd(items, mode = "end") {
    return this.sendRoomCommand(queueAddMsg(items, mode, ++this._seq));
  }

  queueRemove(itemId) {
    return this.sendRoomCommand(queueRemoveMsg(itemId, ++this._seq));
  }

  queueMove(itemId, index) {
    return this.sendRoomCommand(queueMoveMsg(itemId, index, ++this._seq));
  }

  queuePlay(itemId) {
    return this.sendRoomCommand(queuePlayMsg(itemId, ++this._seq));
  }

  queueNext(fromItemId) {
    return this.sendRoomCommand(queueNextMsg(fromItemId, ++this._seq));
  }

  queueUpdate(item) {
    return this.sendRoomCommand(queueUpdateMsg(item, ++this._seq));
  }

  start() {
    if (!this.roomId) {
      this.phase = "invalid_link";
      this.emit();
      return;
    }
    const existing = this.readSession();
    if (existing) {
      this._credentials = existing;
      this._pendingResume = existing;
      this.phase = "connecting";
      this.error = null;
      this.emit();
      this.openSocket(existing.name || this.savedName || "Гость");
      return;
    }
    this.phase = "join";
    this.emit();
    this.probePublicRoom();
  }

  probePublicRoom() {
    if (!this.WebSocketCtor || !this.roomId) return;
    let ws;
    try {
      ws = new this.WebSocketCtor(this.wsUrl);
    } catch {
      return;
    }
    this._probeWs = ws;
    const closeProbe = () => {
      if (this._probeWs === ws) {
        this._probeWs = null;
      }
      try {
        ws.close();
      } catch {
        // ignore
      }
    };
    ws.onopen = () => {
      try {
        ws.send(JSON.stringify(helloMsg("Гость")));
      } catch {
        closeProbe();
      }
    };
    ws.onmessage = (ev) => {
      let msg;
      try {
        msg = JSON.parse(ev.data);
      } catch {
        closeProbe();
        return;
      }
      if (msg.type === "welcome") {
        ws.send(JSON.stringify(listRoomsMsg(++this._seq)));
        return;
      }
      if (msg.type === "room_list" && Array.isArray(msg.rooms)) {
        const match = msg.rooms.find((r) => r.id === this.roomId);
        if (match?.has_password && this.phase === "join") {
          this.passwordRequired = true;
          this.emit();
        }
        closeProbe();
      }
    };
    ws.onerror = closeProbe;
  }

  stopProbe() {
    if (this._probeWs) {
      try {
        this._probeWs.close();
      } catch {
        // ignore
      }
      this._probeWs = null;
    }
  }

  join(name, password = "") {
    if (!this.roomId) return;
    this.stopProbe();
    this.clearTimers();
    this.closeSocket();

    const cleanName = String(name || "").trim() || "Гость";
    this.saveName(cleanName);
    this._credentials = null;
    this._pendingResume = null;
    this._pendingJoin = { name: cleanName, password: String(password || "") };
    this._reconnectAttempt = 0;
    this.error = null;
    this.phase = "connecting";
    this.emit();
    this.openSocket(cleanName);
  }

  reconnectNow() {
    if (this.phase !== "reconnecting" || !this._credentials) return;
    this.clearReconnectTimer();
    this.closeSocket();
    this._pendingResume = this._credentials;
    this.openSocket(this._credentials.name || this.savedName || "Гость");
  }

  leave() {
    this.clearTimers();
    this.clearSession();
    this._credentials = null;
    this._pendingJoin = null;
    this._pendingResume = null;
    this.leaveReason = "left";
    this.error = null;

    const ws = this._ws;
    if (ws && ws.readyState === 1 && this._welcomed) {
      try {
        ws.send(JSON.stringify(leaveRoomMsg()));
      } catch {
        // ignore
      }
      this.phase = "left";
      this.state = createRoomState();
      this.emit();
      this._leaveTimer = this.timers.setTimeout(() => {
        this._leaveTimer = null;
        this.closeSocket();
      }, LEAVE_CLOSE_TIMEOUT_MS);
      return;
    }
    this.closeSocket();
    this.phase = "left";
    this.state = createRoomState();
    this.emit();
  }

  destroy() {
    this._destroyed = true;
    this.stopProbe();
    this.clearTimers();
    this.closeSocket();
  }

  clearReconnectTimer() {
    if (this._reconnectTimer !== null) {
      this.timers.clearTimeout(this._reconnectTimer);
      this._reconnectTimer = null;
    }
  }

  clearPingTimer() {
    if (this._pingTimer !== null) {
      this.timers.clearTimeout(this._pingTimer);
      this._pingTimer = null;
    }
  }

  scheduleNextPing() {
    this.clearPingTimer();
    if (!this._welcomed || this._destroyed) return;
    const delay = this._burstLeft > 0 ? PING_BURST_INTERVAL_MS : PING_INTERVAL_MS;
    this._pingTimer = this.timers.setTimeout(() => {
      this._pingTimer = null;
      if (!this._welcomed || this._destroyed) return;
      if (this._burstLeft > 0) this._burstLeft -= 1;
      this.sendPing();
      this.scheduleNextPing();
    }, delay);
  }

  clearTimers() {
    this.clearReconnectTimer();
    this.clearPingTimer();
    if (this._leaveTimer !== null) {
      this.timers.clearTimeout(this._leaveTimer);
      this._leaveTimer = null;
    }
  }

  closeSocket() {
    if (this._ws) {
      const ws = this._ws;
      this._ws = null;
      this._welcomed = false;
      ws.onopen = null;
      ws.onmessage = null;
      ws.onerror = null;
      ws.onclose = null;
      try {
        ws.close();
      } catch {
        // ignore
      }
    }
  }

  openSocket(displayName) {
    this.closeSocket();
    let ws;
    try {
      ws = new this.WebSocketCtor(this.wsUrl);
    } catch {
      this.handleTransportDrop();
      return;
    }
    this._ws = ws;
    this._welcomed = false;

    ws.onopen = () => {
      if (this._ws !== ws) return;
      this.sendRaw(helloMsg(displayName));
    };
    ws.onmessage = (ev) => {
      if (this._ws !== ws) return;
      this.handleMessage(ev.data);
    };
    ws.onerror = () => {
      // onclose handles the transition
    };
    ws.onclose = () => {
      if (this._ws !== ws) return;
      this._ws = null;
      this._welcomed = false;
      this.clearPingTimer();
      this.handleTransportDrop();
    };
  }

  sendRaw(obj) {
    if (!this._ws) return;
    try {
      this._ws.send(JSON.stringify(obj));
    } catch {
      // ignore; onclose will trigger
    }
  }

  handleTransportDrop() {
    if (this.phase === "left" || this.phase === "invalid_link" || this.phase === "join") {
      return;
    }
    if (this._credentials && (this.phase === "in_room" || this.phase === "reconnecting" || this._pendingResume)) {
      this.phase = "reconnecting";
      this._pendingResume = this._credentials;
      const delay = RECONNECT_DELAYS_MS[Math.min(this._reconnectAttempt, RECONNECT_DELAYS_MS.length - 1)];
      this._reconnectAttempt += 1;
      this.clearReconnectTimer();
      this._reconnectTimer = this.timers.setTimeout(() => {
        this._reconnectTimer = null;
        if (this.phase === "reconnecting" && this._credentials) {
          this.openSocket(this._credentials.name || this.savedName || "Гость");
        }
      }, delay);
      this.emit();
      return;
    }

    this._pendingJoin = null;
    this._pendingResume = null;
    this.phase = "join";
    this.error = formatError("connection_failed");
    this.emit();
  }

  handleMessage(raw) {
    let msg;
    try {
      msg = JSON.parse(raw);
    } catch {
      return;
    }
    if (!msg || typeof msg.type !== "string") return;

    switch (msg.type) {
      case "welcome": {
        this._welcomed = true;
        this._reconnectAttempt = 0;
        this.features = Array.isArray(msg.features) ? [...msg.features] : [];
        this.state = { ...this.state, features: this.features };
        this.clock.reset();
        this._burstLeft = PING_BURST_COUNT - 1;
        this.sendPing();
        this.scheduleNextPing();

        if (this._pendingResume) {
          const { room, memberId, token } = this._pendingResume;
          this.sendRaw(resumeMsg(room, memberId, token, ++this._seq));
        } else if (this._pendingJoin) {
          const { password } = this._pendingJoin;
          this.sendRaw(joinRoomMsg(this.roomId, password, ++this._seq));
        }
        return;
      }

      case "pong": {
        this.clock.addSample(Number(msg.t0), Number(msg.server_us), this.now());
        return;
      }

      case "joined": {
        const name = this._pendingResume?.name || this._pendingJoin?.name || this.savedName || "Гость";
        this._credentials = {
          room: msg.snapshot?.room || this.roomId,
          memberId: msg.member_id,
          token: msg.token,
          name,
        };
        this.writeSession(this._credentials);
        this._pendingJoin = null;
        this._pendingResume = null;
        this._reconnectAttempt = 0;
        this.error = null;
        this.passwordRequired = false;
        this.phase = "in_room";
        this.state = applySnapshot(this.state, msg.member_id, msg.snapshot, this.features);
        this.emit();
        return;
      }

      case "left":
      case "kicked": {
        this.clearTimers();
        this.clearSession();
        this._credentials = null;
        this._pendingJoin = null;
        this._pendingResume = null;
        this.leaveReason = msg.type === "kicked" ? "kicked" : "left";
        this.phase = "left";
        this.state = createRoomState();
        this.closeSocket();
        this.emit();
        return;
      }

      case "error": {
        if (msg.code === "resume_failed") {
          this.clearTimers();
          this.clearSession();
          this._credentials = null;
          this._pendingResume = null;
          this._pendingJoin = null;
          this.closeSocket();
          this.phase = "join";
          this.error = formatError("resume_failed");
          this.emit();
          return;
        }
        if (this.phase === "connecting") {
          const passwordSubmitted = Boolean(this._pendingJoin?.password);
          if (msg.code === "wrong_password") {
            this.passwordRequired = true;
          }
          this._pendingJoin = null;
          this.closeSocket();
          this.phase = "join";
          this.error = formatError(msg.code, msg.message, { passwordSubmitted });
          this.emit();
          return;
        }
        const errInfo = formatError(msg.code, msg.message);
        this.onCommandError(errInfo, msg);
        return;
      }

      case "reload":
        this.state = applyReload(this.state, msg);
        this.emit();
        return;

      case "queue":
        this.state = applyQueue(this.state, msg.queue);
        this.emit();
        return;

      case "playback":
        this.state = applyPlayback(this.state, msg.playback);
        this.emit();
        return;

      case "members":
        this.state = applyMembers(this.state, msg.members);
        this.emit();
        return;

      case "member_status":
        this.state = applyMemberStatus(this.state, msg.status);
        this.emit();
        return;

      case "settings":
        this.state = applySettings(this.state, msg.settings);
        this.emit();
        return;

      case "stream_session":
      case "stream_signal":
      case "stream_ended":
        this.onStream(msg);
        return;

      case "streams":
        this.state = applyStreams(this.state, msg.streams);
        this.emit();
        return;

      default:
        return;
    }
  }

  sendPing() {
    if (this._welcomed) {
      this.sendRaw(pingMsg(this.now()));
    }
  }
}
