export function createChannelPlayer(host, channel, muted, onLoad, onError) {
  let url;
  if (channel.platform === "twitch") {
    const parent = location.hostname;
    if (!parent || parent.includes(":") || /^[0-9.]+$/.test(parent)) {
      throw new Error("Для Twitch откройте приглашение по доменному имени вместо IP-адреса.");
    }
    url = new URL("https://player.twitch.tv/");
    url.searchParams.set("channel", channel.name);
    url.searchParams.set("parent", parent);
  } else {
    url = new URL("https://player.kick.com/" + channel.name);
  }
  url.searchParams.set("autoplay", "true");
  url.searchParams.set("muted", String(muted));
  const frame = document.createElement("iframe");
  frame.title = (channel.platform === "kick" ? "Kick" : "Twitch") + " · " + channel.name;
  frame.allow = "autoplay; fullscreen; encrypted-media; picture-in-picture";
  frame.onload = onLoad;
  frame.onerror = onError;
  frame.src = url.href;
  host.replaceChildren(frame);
  return {
    destroy() {
      frame.onload = frame.onerror = null;
      frame.remove();
    },
  };
}
