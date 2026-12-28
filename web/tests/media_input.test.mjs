import assert from "node:assert/strict";
import test from "node:test";
import { channelForItem, extractYouTubeVideoId, parseWebMediaInput, youtubeVideoIdForItem } from "../public/src/media_input.js";

test("extractYouTubeVideoId parses all standard YouTube URL forms", () => {
  assert.equal(extractYouTubeVideoId("aqz-KE-bpKQ"), "aqz-KE-bpKQ");
  assert.equal(extractYouTubeVideoId("https://www.youtube.com/watch?v=M7lc1UVf-VE"), "M7lc1UVf-VE");
  assert.equal(extractYouTubeVideoId("youtube.com/watch?v=aqz-KE-bpKQ&t=15"), "aqz-KE-bpKQ");
  assert.equal(extractYouTubeVideoId("<https://youtu.be/M7lc1UVf-VE?si=abc>"), "M7lc1UVf-VE");
  assert.equal(extractYouTubeVideoId('"https://m.youtube.com/shorts/aqz-KE-bpKQ"'), "aqz-KE-bpKQ");
  assert.equal(extractYouTubeVideoId("https://www.youtube.com/live/M7lc1UVf-VE"), "M7lc1UVf-VE");
  assert.equal(extractYouTubeVideoId("https://www.youtube-nocookie.com/embed/aqz-KE-bpKQ"), "aqz-KE-bpKQ");
});

test("parseWebMediaInput rejects unsupported sites and playlists cleanly", () => {
  const ok = parseWebMediaInput("youtu.be/aqz-KE-bpKQ");
  assert.equal(ok.ok, true);
  assert.equal(ok.item.source, "youtube");
  assert.equal(ok.item.locator, "https://www.youtube.com/watch?v=aqz-KE-bpKQ");
  assert.equal(youtubeVideoIdForItem(ok.item), "aqz-KE-bpKQ");

  const pl = parseWebMediaInput("https://www.youtube.com/playlist?list=PL123456");
  assert.equal(pl.ok, false);

  const twitch = parseWebMediaInput("https://www.twitch.tv/directory");
  assert.equal(twitch.ok, false);

  assert.equal(youtubeVideoIdForItem({ source: "twitch", locator: "https://www.twitch.tv/stray228" }), null);
});

test("W5: channel links match desktop source IDs and strip private parameters", () => {
  for (const [input, source, locator, platform] of [
    ["<m.twitch.tv/Some_One/?ref=share#secret>", "twitch", "https://www.twitch.tv/some_one", "twitch"],
    ["http://www.kick.com/Test-1?token=secret", "web", "https://kick.com/test-1", "kick"],
  ]) {
    const { item } = parseWebMediaInput(input);
    assert.deepEqual(item, { source, locator, title: locator.split("/").at(-1), duration: 0, live: true });
    assert.equal(channelForItem(item).platform, platform);
  }
  assert.equal(channelForItem({ source: "kick", locator: "https://kick.com/test" }).name, "test");
  assert.equal(channelForItem({ source: "twitch", locator: "https://kick.com/test" }), null);
  for (const input of ["twitch.tv/videos/123", "twitch.tv/user/clip/slug", "kick.com/categories",
    "kick.com/user/videos/123", "kick.com.evil.example/user", "https://user:pass@kick.com/test",
    "https://kick.com/test%2Fname", "ftp://twitch.tv/user", "kick.com/" + "a".repeat(65)]) {
    assert.equal(parseWebMediaInput(input).ok, false, input);
  }
});
