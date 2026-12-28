import { readFileSync } from "node:fs";
import { pathToFileURL } from "node:url";

// Строка замера: [время Unix в мс, число участников, ...плееры].
// Плеер: [домен, currentTime, videoWidth, paused, muted, volume, audio, duration].
export function measure(rows, startMs, host, guests = 5, seconds = 600) {
  if (!Number.isSafeInteger(startMs) || !host || !Number.isInteger(guests) || guests < 2 ||
      !Number.isInteger(seconds) || seconds < 1) throw Error("Invalid measurement parameters");
  const slots = new Map();
  for (const [time, , ...players] of rows) {
    const index = Math.floor((time - startMs) / 1000);
    if (!Number.isSafeInteger(time) || index < 0 || index >= seconds || slots.has(index)) continue;
    slots.set(index, players);
  }

  const spreads = [];
  let within = 0;
  let previous;
  let first = null;
  for (let i = 0; i < seconds; i++) {
    const players = slots.get(i);
    if (players?.length !== guests || !players.every(p => p?.[0] === host &&
        Number.isFinite(p[1]) && p[1] >= 0 && p[2] > 0 && p[3] === false)) {
      previous = null;
      continue;
    }
    const positions = players.map(p => p[1]);
    const advancing = !previous || positions.every((v, j) => v > previous[j]);
    previous = positions;
    if (!advancing) continue;
    const spread = Math.max(...positions) - Math.min(...positions);
    if (i === 0) first = spread;
    spreads.push(spread);
    if (spread <= 1) within++;
  }
  spreads.sort((a, b) => a - b);
  return {
    seconds, missing: seconds - slots.size, invalid: slots.size - spreads.length,
    within, percent: 100 * within / seconds, first,
    p95Valid: spreads[Math.ceil(spreads.length * .95) - 1] ?? null,
    maxValid: spreads.at(-1) ?? null,
    passed: first !== null && first <= 1 && within >= Math.ceil(seconds * .95),
  };
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  const [, , file, seek, host, count = "5"] = process.argv;
  if (!file || !seek || !host) throw Error("Usage: node web/tests/w7_drift.mjs samples.jsonl seekUnixMs hostname [guests]");
  const rows = readFileSync(file, "utf8").trim().split(/\r?\n/).map(line => JSON.parse(line));
  const result = measure(rows, Number(seek) + 5000, host, Number(count));
  console.log(JSON.stringify(result, null, 2));
  if (!result.passed) process.exitCode = 1;
}
