export function screenId(item) {
  return item?.source === "live" && item.locator?.startsWith("stream:") ? item.locator.slice(7) : "";
}

export function screenDecoders(codecs) {
  const high = codecs.some(c => c.mimeType.toLowerCase() === "video/h264" &&
    /profile-level-id=6400/i.test(c.sdpFmtpLine) && /packetization-mode=1/.test(c.sdpFmtpLine));
  const av1 = codecs.some(c => c.mimeType.toLowerCase() === "video/av1");
  return [high && "h264", av1 && "av1"].filter(Boolean).map(codec => ({ codec, hw: false }));
}

export class ScreenPlayer {
  constructor(client, stream, timers, update) {
    this.client = client;
    this.stream = stream;
    this.timers = timers;
    this.update = update;
    this.queue = Promise.resolve();
    this.status = "Подключение…";
  }

  start(host, volume, muted) {
    try {
      const decode = screenDecoders(globalThis.RTCRtpReceiver?.getCapabilities("video")?.codecs || []);
      if (!decode.length) return this.fail("Браузер не поддерживает H.264 High или AV1.");
      const video = this.video = document.createElement("video");
      video.playsInline = true;
      video.volume = volume / 100;
      video.muted = muted;
      video.srcObject = new MediaStream();
      video.onplaying = () => {
        if (video.videoWidth) this.playing();
      };
      video.onresize = () => {
        if (!video.paused && video.videoWidth) this.playing();
      };
      video.onerror = () => this.fail();
      host.replaceChildren(video);
      this.seq = this.client.watchStream(this.stream, decode);
      if (!this.seq) return this.fail();
      this.armTimeout();
    } catch {
      this.fail();
    }
  }

  armTimeout() {
    this.timers.clearTimeout(this.timeout);
    this.timeout = this.timers.setTimeout(() => this.fail(), 20000);
  }

  playing() {
    if (this.closed) return;
    this.timers.clearTimeout(this.timeout);
    this.ready = true;
    this.status = "В эфире";
    this.update();
  }

  play() {
    this.blocked = false;
    this.armTimeout();
    this.video.play().catch(error => {
      if (this.closed) return;
      if (error.name !== "NotAllowedError") return this.fail();
      this.timers.clearTimeout(this.timeout);
      this.blocked = true;
      this.status = "Ожидание запуска";
      this.update();
    });
  }

  receive(msg) {
    if (this.closed) return;
    if (msg.type === "error") {
      if (msg.seq !== this.seq) return;
      return this.fail(msg.code === "limit" ? "Достигнут лимит зрителей." : undefined);
    }
    if (msg.stream !== this.stream) return;
    if (msg.type === "stream_ended") return this.destroy(false);
    this.queue = this.queue.then(() => this.handle(msg)).catch(() => this.fail());
  }

  signal(data) {
    if (!this.closed) this.client.sendRoomCommand({ type: "stream_signal", stream: this.stream, data });
  }

  async handle(msg) {
    if (this.closed) return;
    if (msg.type === "stream_session") {
      if (this.pc || (msg.seq != null && msg.seq !== this.seq)) return;
      const iceServers = (msg.ice || []).map(server => ({
        ...server, urls: server.urls.replace(/^stun::/, "stun:" + location.hostname + ":"),
      }));
      const pc = this.pc = new RTCPeerConnection({ iceServers });
      pc.ontrack = ({ track }) => {
        if (this.closed) return;
        this.video.srcObject.addTrack(track);
        track.onended = () => this.fail();
        if (!this.started) {
          this.started = true;
          this.play();
        }
      };
      pc.onicecandidate = ({ candidate: c }) => this.signal({
        type: "candidates", list: c ? [{ c: c.candidate, mid: c.sdpMid }] : [], done: !c,
      });
      pc.onconnectionstatechange = () => {
        if (this.closed) return;
        if (pc.connectionState === "failed") this.fail();
        if (pc.connectionState === "disconnected") {
          this.status = "Восстановление связи…";
          this.ready = false;
          this.armTimeout();
          this.update();
        }
        if (pc.connectionState === "connected" && this.video.videoWidth && !this.video.paused) this.playing();
      };
      return;
    }
    const pc = this.pc;
    if (!pc || msg.type !== "stream_signal") return;
    const data = msg.data;
    if (data.type === "offer") {
      await pc.setRemoteDescription(data);
      if (this.closed) return;
      await pc.setLocalDescription(await pc.createAnswer());
      this.signal(pc.localDescription.toJSON());
    } else if (data.type === "candidates") {
      for (const c of data.list) await pc.addIceCandidate({ candidate: c.c, sdpMid: c.mid });
    }
  }

  fail(message = "Не удалось подключиться к экрану ведущего.") {
    if (this.closed) return;
    this.destroy();
    this.status = "Ошибка подключения";
    this.update(message);
  }

  destroy(unwatch = true) {
    if (this.closed) return;
    this.closed = true;
    this.ready = this.blocked = false;
    this.timers.clearTimeout(this.timeout);
    if (unwatch && this.seq) this.client.sendRoomCommand({ type: "stream_unwatch", stream: this.stream });
    this.pc?.close();
    if (this.video) {
      this.video.srcObject = null;
      this.video.remove();
    }
  }
}
