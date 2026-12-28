import { PlaybackController } from "./playback_controller.js";
import { RoomClient } from "./room_client.js";
import { getCurrentItem } from "./room_state.js";
import { createUI } from "./ui.js";
import { parseRoomLocation, wsUrlForLocation } from "./url.js";

const root = document.getElementById("app");
const parsed = parseRoomLocation(window.location.pathname);

let client = null;
let playback = null;

const ui = createUI(root, {
  onJoin: (name, password) => client?.join(name, password),
  onLeave: () => {
    playback?.reset();
    client?.leave();
  },
  onReconnectNow: () => client?.reconnectNow(),
  onReenter: () => client?.start(),
  onAttachPlayerHost: (hostEl) => playback?.attachHost(hostEl),
  onActivatePlayer: () => void playback?.activate(),
  onRetryPlayer: () => void playback?.retry(),
  onPlayPause: () => playback?.userPlayPause(),
  onSeek: (pos) => playback?.userSeek(pos),
  onSeekRelative: (delta) => playback?.userSeekRelative(delta),
  onNext: () => {
    const cur = getCurrentItem(client?.state);
    if (cur) client?.queueNext(cur.id);
  },
  onToggleMute: () => playback?.toggleMute(),
  onVolume: (v) => playback?.setVolume(v),
  onQueueAddMany: (items) => Boolean(client?.queueAdd(items, "end")),
  onQueueAdd: (item) => Boolean(client?.queueAdd([item], "end")),
  onQueuePlay: (id) => client?.queuePlay(id),
  onQueueMove: (id, idx) => client?.queueMove(id, idx),
  onQueueRemove: (id) => client?.queueRemove(id),
});

client = new RoomClient({
  wsUrl: wsUrlForLocation(window.location),
  roomId: parsed.ok ? parsed.roomId : "",
  storage: window.sessionStorage,
  local: window.localStorage,
  onChange: (view) => {
    ui.render(view);
    playback?.onRoomStateChanged(view);
  },
  onStream: (msg) => playback?.screen?.receive(msg),
  onCommandError: (errInfo, msg) => {
    if (msg.seq && msg.seq === playback?.screen?.seq) {
      playback.screen.receive(msg);
      return;
    }
    playback?.onCommandError(errInfo);
  },
});

playback = new PlaybackController({
  client,
  local: window.localStorage,
  onViewChange: (pbView) => ui.updatePlaybackView(pbView),
  onToast: (text, kind) => ui.showToast(text, kind),
});

client.start();
window.setInterval(() => ui.updateTimeReadout(), 1000);
