import assert from "node:assert/strict";
import { channelForItem, parseWebMediaInput } from "../public/src/media_input.js";
import { getCurrentItem } from "../public/src/room_state.js";

export async function checkChannels(guests, until) {
  const links = ["youtu.be/aqz-KE-bpKQ", "twitch.tv/First", "m.twitch.tv/Second", "kick.com/test-1?ref=share"];
  const items = links.map(link => parseWebMediaInput(link).item);
  assert.ok(guests[0].queueAdd(items));
  await until(() => guests.every(c => c.state.queue.items.length === items.length), "channel queue");
  const queue = guests[0].state.queue.items;
  for (const index of [0, 1, 2, 3, 0]) {
    const next = queue[index];
    if (getCurrentItem(guests[0].state)?.id !== next.id) {
      assert.ok(guests[0].queuePlay(next.id));
    }
    await until(() => guests.every(c => getCurrentItem(c.state)?.id === next.id), next.locator);
    for (const guest of guests) {
      const current = getCurrentItem(guest.state);
      assert.equal(current.locator, items[index].locator);
      assert.equal(current.source, items[index].source);
      assert.equal(guest.state.playback.live, index !== 0);
      assert.deepEqual(channelForItem(current), channelForItem(items[index]));
    }
  }
  console.log("W5 OK: two guests, YouTube → Twitch → Twitch → Kick → YouTube");
}
