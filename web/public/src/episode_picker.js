import { episodeChoices, episodeItem } from "./episodes.js";

export function createEpisodePicker({ form, input, submit, error, add, enabled }) {
  const box = document.createElement("div");
  box.className = "episode-picker";
  box.hidden = true;
  const heading = document.createElement("strong");
  function select(label, testid) {
    const node = document.createElement("select");
    node.ariaLabel = label;
    node.className = "input";
    node.dataset.testid = testid;
    return node;
  }
  const episode = select("Серия", "episode-number");
  const voice = select("Озвучка", "episode-voice");
  const next = document.createElement("input");
  next.type = "checkbox";
  next.dataset.testid = "episode-next";
  const label = document.createElement("label");
  label.append(next, " Добавить и следующую серию");
  box.append(heading, episode, voice, label);
  form.append(box);

  let request, link, catalog;
  function reset() {
    request?.abort();
    request = link = catalog = null;
    box.hidden = true;
    voice.disabled = next.disabled = false;
    episode.replaceChildren();
    voice.replaceChildren();
    next.checked = false;
    submit.textContent = "Добавить";
    error.hidden = true;
  }
  input.oninput = reset;

  async function run(task) {
    request?.abort();
    const current = request = new AbortController();
    error.hidden = true;
    submit.textContent = "Загрузка…";
    try {
      await task(current.signal);
    } catch (e) {
      if (!current.signal.aborted) {
        error.textContent = e.message;
        error.hidden = false;
      }
    } finally {
      if (request === current) {
        request = null;
        voice.disabled = next.disabled = false;
        submit.textContent = "Добавить";
      }
    }
  }

  function load(n) {
    const preferred = voice.value;
    catalog = null;
    voice.replaceChildren();
    label.hidden = true;
    return run(async signal => {
      let result;
      try {
        result = await episodeChoices(link, n, signal);
      } catch (error) {
        if (signal.aborted || link.anime || (n && n !== link.episode)) throw error;
        result = { title: "Kodik", episode: n, episodes: [], voices: [{ name: "Оригинал ссылки", locator: link.locator }] };
      }
      if (signal.aborted || !enabled()) return;
      heading.textContent = result.title;
      episode.replaceChildren(...result.episodes.map(v => new Option("Серия " + v, String(v))));
      episode.hidden = !result.episodes.length;
      episode.value = String(result.episode);
      box.hidden = false;
      if (!result.voices.length) throw Error("Нет доступной озвучки Kodik. Выберите другую серию.");
      voice.replaceChildren(...result.voices.map(v => new Option(v.name, v.name)));
      if (result.voices.some(v => v.name === preferred)) voice.value = preferred;
      label.hidden = !result.episodes.includes(result.episode + 1);
      if (label.hidden) next.checked = false;
      catalog = result;
    });
  }
  episode.onchange = () => load(Number(episode.value));
  voice.onchange = () => { error.hidden = true; };
  async function choose(source) {
    if (request || !enabled()) return;
    if (link?.locator !== source.locator || !catalog) {
      link = source;
      return load(Number(episode.value) || link.episode);
    }
    const selected = catalog.voices[voice.selectedIndex];
    return run(async signal => {
      const items = [episodeItem(catalog, selected)];
      if (next.checked) {
        voice.disabled = next.disabled = true;
        const following = await episodeChoices(link, catalog.episode + 1, signal);
        if (signal.aborted) return;
        const matching = following.voices.find(v => link.anime ? v.id === selected.id : v.name === selected.name);
        if (!matching) throw Error("В следующей серии нет этой озвучки. Добавьте серии отдельно.");
        items.push(episodeItem(following, matching));
      }
      if (!signal.aborted && enabled() && add(items)) {
        input.value = "";
        reset();
      }
    });
  }
  return { choose, reset };
}
