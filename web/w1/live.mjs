export async function check(page) {
  await page.waitForFunction(() => window.streams?.length);
  await page.evaluate(() => {
    const capabilities = RTCRtpReceiver.getCapabilities("video").codecs;
    const high = capabilities.some(
      (c) =>
        c.mimeType.toLowerCase() === "video/h264" &&
        /profile-level-id=6400/i.test(c.sdpFmtpLine) &&
        /packetization-mode=1/.test(c.sdpFmtpLine),
    );
    const av1 = capabilities.some(
      (c) => c.mimeType.toLowerCase() === "video/av1",
    );
    if (!high && !av1) throw Error("Нет H.264 High или AV1");
    const codec = high ? "h264" : "av1";
    const { ws, send } = window.guest;
    const stream = window.streams.find(
      (s) => s.name === "Испытательная трансляция",
    ).id;
    const signal = (data) => send({ type: "stream_signal", stream, data });
    const video = document.createElement("video");
    video.srcObject = new MediaStream();
    const play = document.createElement("button");
    play.id = "play";
    play.textContent = "Смотреть со звуком";
    play.onclick = () => video.play().catch((e) => window.events.push(e.name));
    document.querySelector("main").replaceChildren(play, video);
    window.events = [codec];
    let queue = Promise.resolve();
    ws.onmessage = (event) => {
      queue = queue
        .then(async () => {
          const { type, data, ice, code } = JSON.parse(event.data);
          if (type === "error") window.events.push(code);
          if (type === "stream_session") {
            const pc = (window.pc = new RTCPeerConnection({
              iceServers: ice.map((server) => ({
                ...server,
                urls: server.urls.replace(
                  /^stun::/,
                  "stun:" + location.hostname + ":",
                ),
              })),
            }));
            pc.ontrack = (e) => video.srcObject.addTrack(e.track);
            pc.onicecandidate = ({ candidate: c }) =>
              signal({
                type: "candidates",
                list: c ? [{ c: c.candidate, mid: c.sdpMid }] : [],
                done: !c,
              });
          }
          if (type !== "stream_signal") return;
          window.events.push(data.type);
          if (data.type === "offer") {
            await window.pc.setRemoteDescription(data);
            window.events.push(data.sdp.match(/^(m=|a=mid:|a=group:).*$/gm));
            await window.pc.setLocalDescription(await window.pc.createAnswer());
            window.events.push(
              window.pc.localDescription.sdp.match(
                /^(m=|a=mid:|a=group:|a=fmtp:).*$/gm,
              ),
            );
            signal(window.pc.localDescription.toJSON());
          } else if (data.type === "candidates") {
            for (const c of data.list)
              await window.pc.addIceCandidate({
                candidate: c.c,
                sdpMid: c.mid,
              });
          }
        })
        .catch((e) => window.events.push(e.message.slice(0, 200)));
    };
    send({
      type: "stream_watch",
      stream,
      decode: [{ codec, hw: false }],
    });
  });
  await new Promise((r) => setTimeout(r, 3500));
  await page.click("#play");
  await new Promise((r) => setTimeout(r, 8000));
  const result = await page.evaluate(async () => {
    const v = document.querySelector("video");
    const stats = window.pc
      ? Array.from((await window.pc.getStats()).values())
      : [];
    return [
      window.events,
      window.pc?.connectionState,
      v.currentTime,
      v.videoWidth,
      v.muted,
      stats
        .filter((s) => s.type === "inbound-rtp")
        .map((s) => [
          s.kind,
          s.framesDecoded,
          s.totalAudioEnergy,
          s.bytesReceived,
        ]),
    ];
  });
  console.log(result);
  const [, state, time, width, muted, tracks] = result;
  if (
    state !== "connected" ||
    !(time > 0 && width > 0) ||
    muted ||
    !tracks.some(([kind, frames]) => kind === "video" && frames > 0) ||
    !tracks.some(([kind, , energy]) => kind === "audio" && energy > 0)
  ) {
    throw Error("Нет подтверждения приёма видео и звука WebRTC");
  }
}
