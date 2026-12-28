import { createEpisodePicker } from "./episode_picker.js";
import { episodeForItem } from "./episodes.js";
import { channelForItem, parseWebMediaInput, youtubeVideoIdForItem } from "./media_input.js";
import { formatDuration, sourceLabel } from "./protocol.js";
import {
  canControl,
  canEditQueue,
  canPlayOrNext,
  computePositionSec,
  getCurrentItem,
  getHumanMembers,
  getSelfMember,
} from "./room_state.js";

function el(tag, className, text) {
  const node = document.createElement(tag);
  if (className) node.className = className;
  if (text !== undefined && text !== null) node.textContent = String(text);
  return node;
}

function makeLogo() {
  const wrap = el("span", "logo");
  wrap.append("Pshon", el("span", "logo-badge", "Hub"));
  return wrap;
}

function playbackStatusText(state) {
  const item = getCurrentItem(state);
  if (!item) return "Очередь пуста";
  if (state.playback.live && !state.playback.shifted) return "Прямой эфир";
  if (state.playback.hold === "loading") return "Загрузка у участников…";
  if (state.playback.hold === "buffering") return "Буферизация…";
  return state.playback.timeline?.paused ? "На паузе" : "Воспроизводится";
}

function permsLabel(self) {
  if (!self) return "Только просмотр";
  if (self.role === "owner") return "Владелец";
  const c = Boolean(self.perms?.control);
  const q = Boolean(self.perms?.queue);
  if (c && q) return "Управление и очередь";
  if (c) return "Только управление";
  if (q) return "Только очередь";
  return "Только просмотр";
}

export function createUI(root, handlers) {
  let mountedScreen = "";
  let lastRoomView = null;
  let lastPbView = {
    activated: false,
    playable: false,
    unsupported: false,
    error: "",
    adActive: false,
    volume: 100,
    muted: false,
    localPosition: null,
    duration: 0,
  };
  let refs = null;
  let seeking = false;
  let toastTimer = null;

  function showToast(text, kind = "info") {
    const box = refs?.toast;
    if (!box) return;
    box.textContent = text;
    box.dataset.kind = kind;
    box.hidden = false;
    if (toastTimer) window.clearTimeout(toastTimer);
    toastTimer = window.setTimeout(() => {
      box.hidden = true;
    }, 4000);
  }

  function renderInvalid() {
    mountedScreen = "invalid";
    refs = null;
    document.body.classList.remove("in-room");
    const header = el("header", "topbar");
    header.append(makeLogo());

    const main = el("main", "center-screen");
    main.dataset.screen = "invalid";
    const card = el("section", "card auth-card");
    card.append(
      el("p", "eyebrow", "PshonHub Web"),
      el("h1", "card-title", "Недействительная ссылка"),
      el("p", "muted", "Откройте приглашение вида https://<сервер>/r/<код_комнаты> от ведущего комнаты."),
    );
    main.append(card);
    root.replaceChildren(header, main);
  }

  function renderJoin(view) {
    mountedScreen = "join";
    refs = null;
    document.body.classList.remove("in-room");
    const header = el("header", "topbar");
    header.append(makeLogo());

    const main = el("main", "center-screen");
    main.dataset.screen = "join";
    const form = el("form", "card auth-card");

    const idBadge = el("p", "eyebrow", `Комната · ${view.roomId}`);
    const title = el("h1", "card-title", "Вход в комнату");

    const nameLabel = el("label", "field-label", "Ваше имя");
    const nameInput = el("input", "input");
    nameInput.name = "name";
    nameInput.type = "text";
    nameInput.required = true;
    nameInput.maxLength = 64;
    nameInput.autocomplete = "nickname";
    nameInput.placeholder = "Например, Саша";
    nameInput.value = view.savedName || "";
    nameLabel.append(nameInput);

    const passwordWrap = el("div", "password-wrap");
    passwordWrap.hidden = !view.passwordRequired;
    const passLabel = el("label", "field-label", "Пароль комнаты");
    const passInput = el("input", "input");
    passInput.name = "password";
    passInput.type = "password";
    passInput.maxLength = 128;
    passInput.autocomplete = "off";
    passInput.placeholder = "Введите пароль";
    passInput.required = view.passwordRequired;
    passLabel.append(passInput);
    passwordWrap.append(passLabel);

    const togglePassBtn = el("button", "btn-link", "У комнаты есть пароль");
    togglePassBtn.type = "button";
    togglePassBtn.hidden = view.passwordRequired;
    togglePassBtn.onclick = () => {
      passwordWrap.hidden = false;
      togglePassBtn.hidden = true;
      passInput.focus();
    };

    const alertBox = el("div", "alert");
    alertBox.setAttribute("role", "alert");
    if (view.error) {
      alertBox.dataset.errorKind = view.error.kind;
      alertBox.textContent = view.error.text;
    } else {
      alertBox.hidden = true;
    }

    const submit = el(
      "button",
      "btn btn-primary submit-btn",
      view.phase === "connecting" ? "Подключение…" : "Войти в комнату",
    );
    submit.type = "submit";
    submit.disabled = view.phase === "connecting";

    form.onsubmit = (ev) => {
      ev.preventDefault();
      if (!form.reportValidity()) return;
      handlers.onJoin(nameInput.value, passwordWrap.hidden ? "" : passInput.value);
    };

    form.append(idBadge, title, nameLabel, passwordWrap, togglePassBtn, alertBox, submit);
    main.append(form);
    root.replaceChildren(header, main);
  }

  function renderLeft(view) {
    mountedScreen = "left";
    refs = null;
    document.body.classList.remove("in-room");
    const header = el("header", "topbar");
    header.append(makeLogo());

    const main = el("main", "center-screen");
    main.dataset.screen = "left";
    const card = el("section", "card auth-card");
    const heading = view.leaveReason === "kicked" ? "Вас исключили из комнаты" : "Вы вышли из комнаты";
    const again = el("button", "btn btn-primary submit-btn", "Войти снова");
    again.type = "button";
    again.onclick = handlers.onReenter;

    card.append(
      el("p", "eyebrow", `Комната · ${view.roomId}`),
      el("h1", "card-title", heading),
      el("p", "muted", "Подключение закрыто. Можно вернуться в комнату по этой же ссылке."),
      again,
    );
    main.append(card);
    root.replaceChildren(header, main);
  }

  function mountRoomScaffold() {
    mountedScreen = "room";
    document.body.classList.add("in-room");

    const header = el("header", "topbar");
    const leftTop = el("div", "topbar-left");
    leftTop.append(makeLogo());

    const roomBadge = el("div", "room-title-wrap");
    const lockTag = el("span", "lock-tag", "Закрытая");
    lockTag.hidden = true;
    const roomTitle = el("h1", "room-title");
    roomTitle.dataset.testid = "room-title";
    roomBadge.append(lockTag, roomTitle);
    leftTop.append(roomBadge);

    const statusPill = el("div", "conn-pill is-connected");
    statusPill.dataset.testid = "connection-status";
    const statusText = el("span", "", "Подключено");
    statusPill.append(el("span", "conn-dot"), statusText);

    const retryConnBtn = el("button", "btn btn-secondary", "Повторить");
    retryConnBtn.type = "button";
    retryConnBtn.hidden = true;
    retryConnBtn.onclick = handlers.onReconnectNow;

    const countChip = el("span", "members-count");
    countChip.dataset.testid = "members-count";
    const leaveBtn = el("button", "btn btn-secondary", "Выйти");
    leaveBtn.type = "button";
    leaveBtn.dataset.testid = "leave-btn";
    leaveBtn.onclick = handlers.onLeave;

    const rightTop = el("div", "topbar-right");
    rightTop.append(statusPill, retryConnBtn, countChip, leaveBtn);
    header.append(leftTop, rightTop);

    const shell = el("main", "room-shell");
    shell.dataset.screen = "room";

    const reconnectBanner = el(
      "div",
      "reconnect-banner",
      "Соединение потеряно. Восстанавливаем подключение и синхронизируем комнату…",
    );
    reconnectBanner.dataset.banner = "reconnecting";
    reconnectBanner.setAttribute("role", "status");
    reconnectBanner.hidden = true;
    shell.append(reconnectBanner);

    const layout = el("div", "room-grid");

    // Левая колонка: плеер, полоса перемотки, кнопки управления, участники.
    const stageCol = el("section", "stage-col");
    const stage = el("div", "stage-box");
    stage.dataset.testid = "current-stage";

    const playerHost = el("div", "player-host");
    playerHost.dataset.testid = "player-host";

    const adBanner = el("div", "ad-banner", "Идёт реклама YouTube · после неё плеер вернётся к позиции комнаты");
    adBanner.dataset.testid = "ad-banner";
    adBanner.hidden = true;

    const activateOverlay = el("div", "stage-overlay-center");
    activateOverlay.dataset.testid = "activate-overlay";
    const watchBtn = el("button", "btn btn-primary watch-btn", "▶ Смотреть со звуком");
    watchBtn.type = "button";
    watchBtn.dataset.testid = "watch-sound-btn";
    watchBtn.onclick = handlers.onActivatePlayer;
    const watchHint = el("p", "muted", "Вы начнёте с текущего момента комнаты.");
    activateOverlay.append(watchBtn, watchHint);

    const errorOverlay = el("div", "stage-overlay-center");
    errorOverlay.dataset.testid = "player-error-overlay";
    errorOverlay.hidden = true;
    const errorText = el("p", "stage-error-text");
    errorText.dataset.testid = "player-error-text";
    const retryPlayerBtn = el("button", "btn btn-primary", "Повторить попытку");
    retryPlayerBtn.type = "button";
    retryPlayerBtn.dataset.testid = "retry-player-btn";
    retryPlayerBtn.onclick = handlers.onRetryPlayer;
    const openYouTube = el("a", "btn btn-secondary", "Открыть на YouTube ↗");
    openYouTube.dataset.testid = "open-youtube";
    openYouTube.target = "_blank";
    openYouTube.rel = "noopener noreferrer";
    openYouTube.hidden = true;
    errorOverlay.append(errorText, retryPlayerBtn, openYouTube);

    const emptyOverlay = el("div", "stage-overlay-center");
    emptyOverlay.dataset.testid = "stage-empty-overlay";
    emptyOverlay.hidden = true;
    const emptyTitle = el("h2", "stage-title");
    const emptyDesc = el("p", "muted");
    emptyOverlay.append(emptyTitle, emptyDesc);

    stage.append(playerHost, adBanner, activateOverlay, errorOverlay, emptyOverlay);

    const seekWrap = el("div", "seek-wrap");
    const seekBar = el("input", "seek-bar");
    seekBar.type = "range";
    seekBar.min = "0";
    seekBar.max = "100";
    seekBar.step = "0.5";
    seekBar.value = "0";
    seekBar.dataset.testid = "seek-bar";
    seekBar.ariaLabel = "Позиция видео";
    seekBar.oninput = () => {
      seeking = true;
    };
    seekBar.onchange = () => {
      seeking = false;
      handlers.onSeek(Number(seekBar.value));
    };
    seekWrap.append(seekBar);

    const controls = el("div", "controls-bar");
    const playPauseBtn = el("button", "btn btn-primary btn-compact", "Пуск");
    playPauseBtn.type = "button";
    playPauseBtn.dataset.testid = "play-pause-btn";
    playPauseBtn.onclick = handlers.onPlayPause;

    const back10Btn = el("button", "btn btn-secondary btn-compact", "−10 с");
    back10Btn.type = "button";
    back10Btn.dataset.testid = "seek-back-btn";
    back10Btn.onclick = () => handlers.onSeekRelative(-10);

    const fwd10Btn = el("button", "btn btn-secondary btn-compact", "+10 с");
    fwd10Btn.type = "button";
    fwd10Btn.dataset.testid = "seek-fwd-btn";
    fwd10Btn.onclick = () => handlers.onSeekRelative(10);

    const nextBtn = el("button", "btn btn-secondary btn-compact", "Следующее");
    nextBtn.type = "button";
    nextBtn.dataset.testid = "next-btn";
    nextBtn.onclick = handlers.onNext;

    const timeSpan = el("span", "time-readout", "—");
    timeSpan.dataset.testid = "time-readout";

    const muteBtn = el("button", "btn btn-secondary btn-compact", "Звук");
    muteBtn.type = "button";
    muteBtn.dataset.testid = "mute-btn";
    muteBtn.onclick = handlers.onToggleMute;

    const volSlider = el("input", "volume-slider");
    volSlider.type = "range";
    volSlider.min = "0";
    volSlider.max = "100";
    volSlider.value = "100";
    volSlider.ariaLabel = "Громкость";
    volSlider.dataset.testid = "volume-slider";
    volSlider.oninput = () => handlers.onVolume(Number(volSlider.value));

    const fsBtn = el("button", "btn btn-secondary btn-compact", "Полный экран");
    fsBtn.type = "button";
    fsBtn.dataset.testid = "fullscreen-btn";
    fsBtn.onclick = () => {
      if (document.fullscreenElement) {
        void document.exitFullscreen();
      } else {
        void stage.requestFullscreen?.();
      }
    };

    const permsPill = el("span", "perms-pill", "Только просмотр");
    permsPill.dataset.testid = "perms-pill";

    const retryChannel = el("button", "btn btn-secondary btn-compact", "Перезагрузить канал");
    retryChannel.type = "button";
    retryChannel.dataset.testid = "retry-channel";
    retryChannel.onclick = handlers.onRetryPlayer;
    controls.append(playPauseBtn, back10Btn, fwd10Btn, nextBtn, timeSpan, muteBtn, volSlider, fsBtn, permsPill);

    const nowMeta = el("div", "now-meta");
    const nowTitle = el("h2", "now-title");
    nowTitle.dataset.testid = "now-title";
    const nowStatus = el("span", "now-status");
    nowStatus.dataset.testid = "now-status";
    nowMeta.append(nowTitle, nowStatus, retryChannel);

    const membersCard = el("section", "members-strip");
    const membersList = el("ul", "members-list");
    membersList.dataset.testid = "members-list";
    membersCard.append(membersList);

    stageCol.append(stage, seekWrap, controls, nowMeta, membersCard);

    // Правая колонка: форма добавления и прокручиваемая очередь.
    const aside = el("aside", "queue-panel");
    const qHead = el("div", "queue-head");
    const qCount = el("span", "queue-count", "0");
    qCount.dataset.testid = "queue-count";
    qHead.append(el("h2", "queue-heading", "Очередь"), qCount);

    const addForm = el("form", "queue-add-form");
    addForm.dataset.testid = "queue-add-form";
    const addRow = el("div", "queue-add-row");
    const urlInput = el("input", "input queue-url-input");
    urlInput.type = "text";
    urlInput.placeholder = "Ссылка на видео или канал…";
    urlInput.ariaLabel = "YouTube, Twitch, Kick, AnimeGO или Kodik";
    urlInput.dataset.testid = "queue-url-input";
    const addBtn = el("button", "btn btn-primary btn-compact", "Добавить");
    addBtn.type = "submit";
    addBtn.dataset.testid = "queue-add-btn";
    addRow.append(urlInput, addBtn);
    const addErr = el("p", "queue-add-error");
    addErr.dataset.testid = "queue-add-error";
    addErr.hidden = true;
    addForm.append(addRow, addErr);

    const picker = createEpisodePicker({
      form: addForm, input: urlInput, submit: addBtn, error: addErr,
      add: handlers.onQueueAddMany,
      enabled: () => mountedScreen === "room" && refs?.addForm === addForm &&
        lastRoomView.commandsEnabled && canEditQueue(lastRoomView.state),
    });
    addForm.onsubmit = (ev) => {
      ev.preventDefault();
      const parsed = parseWebMediaInput(urlInput.value);
      if (!parsed.ok) {
        addErr.textContent = parsed.reason;
        addErr.hidden = false;
        return;
      }
      addErr.hidden = true;
      if (parsed.episode) {
        void picker.choose(parsed.episode);
        return;
      }
      if (handlers.onQueueAdd(parsed.item)) {
        urlInput.value = "";
      }
    };

    const qList = el("ol", "queue-list");
    qList.dataset.testid = "queue-list";

    aside.append(qHead, addForm, qList);
    layout.append(stageCol, aside);
    shell.append(layout);

    const toast = el("div", "toast");
    toast.dataset.testid = "toast";
    toast.hidden = true;

    root.replaceChildren(header, shell, toast);

    refs = {
      lockTag,
      roomTitle,
      statusPill,
      statusText,
      retryConnBtn,
      countChip,
      reconnectBanner,
      playerHost,
      adBanner,
      activateOverlay,
      errorOverlay,
      errorText,
      openYouTube,
      emptyOverlay,
      emptyTitle,
      emptyDesc,
      seekBar,
      playPauseBtn,
      back10Btn,
      fwd10Btn,
      nextBtn,
      timeSpan,
      muteBtn,
      volSlider,
      retryChannel,
      permsPill,
      nowTitle,
      nowStatus,
      membersList,
      addForm,
      picker,
      urlInput,
      addBtn,
      qCount,
      qList,
      toast,
    };

    handlers.onAttachPlayerHost?.(playerHost);
  }

  function patchRoom() {
    if (!refs || !lastRoomView) return;
    const { state } = lastRoomView;
    const pbView = lastPbView;
    const reconnecting = lastRoomView.phase === "reconnecting";
    const commandsEnabled = lastRoomView.commandsEnabled;
    const humans = getHumanMembers(state);
    const self = getSelfMember(state);
    const current = getCurrentItem(state);
    const ctrl = canControl(state);
    const qEdit = canEditQueue(state);
    const playNext = canPlayOrNext(state);
    const playable = Boolean(current && pbView.playable);

    refs.lockTag.hidden = !state.settings.has_password;
    refs.roomTitle.textContent = state.settings.name || "Комната";
    refs.statusPill.className = `conn-pill ${reconnecting ? "is-reconnecting" : "is-connected"}`;
    refs.statusText.textContent = reconnecting ? "Восстановление связи…" : "Подключено";
    refs.retryConnBtn.hidden = !reconnecting;
    refs.reconnectBanner.hidden = !reconnecting;
    refs.countChip.textContent = `Участники: ${humans.length}`;

    // Оверлеи сцены.
    refs.adBanner.hidden = !pbView.adActive;
    const failedVideo = pbView.error && youtubeVideoIdForItem(current);
    refs.openYouTube.hidden = !failedVideo;
    if (failedVideo) refs.openYouTube.href = "https://www.youtube.com/watch?v=" + failedVideo;
    if (pbView.error) {
      refs.errorText.textContent = pbView.error;
      refs.errorOverlay.hidden = false;
      refs.activateOverlay.hidden = true;
      refs.emptyOverlay.hidden = true;
    } else if (!current) {
      refs.errorOverlay.hidden = true;
      refs.activateOverlay.hidden = true;
      refs.emptyTitle.textContent = "В очереди пока ничего нет";
      refs.emptyDesc.textContent = qEdit
        ? "Добавьте ссылку YouTube, Twitch, Kick, AnimeGO или Kodik в очередь."
        : "Ожидание выбора видео от ведущего комнаты.";
      refs.emptyOverlay.hidden = false;
    } else if (pbView.unsupported) {
      refs.errorOverlay.hidden = true;
      refs.activateOverlay.hidden = true;
      refs.emptyTitle.textContent = current.title || sourceLabel(current.source);
      refs.emptyDesc.textContent = "Эта площадка пока не поддерживается в веб-клиенте.";
      refs.emptyOverlay.hidden = false;
    } else if (!pbView.activated) {
      refs.errorOverlay.hidden = true;
      refs.emptyOverlay.hidden = true;
      refs.activateOverlay.hidden = false;
    } else {
      refs.errorOverlay.hidden = true;
      refs.emptyOverlay.hidden = true;
      refs.activateOverlay.hidden = true;
    }

    // Управление воспроизведением.
    const screen = current?.source === "live";
    const channel = channelForItem(current);
    refs.muteBtn.hidden = refs.volSlider.hidden = refs.timeSpan.hidden = Boolean(channel);
    const episode = episodeForItem(current);
    refs.retryChannel.textContent = episode ? "Повторить" : "Перезагрузить канал";
    refs.retryChannel.hidden = (!channel && !episode) || !pbView.activated || Boolean(pbView.error);
    for (const control of [refs.seekBar.parentElement, refs.playPauseBtn, refs.back10Btn, refs.fwd10Btn]) {
      control.hidden = screen || Boolean(channel);
    }
    const canInteractPlayback = commandsEnabled && ctrl && playable && !state.playback.live;
    refs.seekBar.disabled = !canInteractPlayback;
    refs.playPauseBtn.disabled = !canInteractPlayback;
    refs.playPauseBtn.textContent = state.playback.timeline?.paused ? "Пуск" : "Пауза";
    refs.back10Btn.disabled = !canInteractPlayback;
    refs.fwd10Btn.disabled = !canInteractPlayback;
    refs.nextBtn.disabled = !(commandsEnabled && playNext && current && state.queue.items.length > 0);

    refs.muteBtn.textContent = pbView.muted ? "Вкл. звук" : "Без звука";
    refs.volSlider.value = String(pbView.volume);
    refs.permsPill.textContent = permsLabel(self);

    refs.nowTitle.textContent = current ? current.title || current.locator || "Без названия" : "Очередь пуста";
    refs.nowStatus.textContent = current ? `${sourceLabel(current.source)} · ${playbackStatusText(state)}` : "";

    if (channel) {
      refs.nowTitle.textContent = sourceLabel(channel.platform) + " · " + channel.name;
      refs.nowStatus.textContent = !pbView.activated ? "Ожидание запуска" :
        pbView.channelLoaded ? "Звук и пауза в плеере канала" : "Загрузка плеера…";
    }
    if (episode) {
      refs.nowStatus.textContent = pbView.waitingForEpisode ? "Ожидание запуска Kodik" :
        "Kodik · " + playbackStatusText(state);
    }
    if (screen) {
      const stream = state.streams.find(s => "stream:" + s.id === current.locator);
      const owner = state.members.find(m => m.id === stream?.owner);
      refs.nowTitle.textContent = owner ? "Экран · " + owner.name : current.title || "Экран ведущего";
      refs.nowStatus.textContent = reconnecting ? "Восстановление связи…" : pbView.screenStatus || "Ожидание запуска";
    }

    if (pbView.error) refs.nowStatus.textContent = "Ошибка воспроизведения";

    // Участники.
    const memberNodes = humans.map((m) => {
      const li = el("li", `member-chip${m.connected ? "" : " is-offline"}`);
      li.dataset.memberId = m.id;
      li.append(el("span", "member-dot"), el("span", "member-name", m.name || "Гость"));
      if (m.id === state.memberId) li.append(el("span", "member-tag", "вы"));
      if (m.role === "owner") li.append(el("span", "member-tag is-owner", "ведущий"));
      if (!m.connected) li.append(el("span", "member-tag", "не в сети"));
      return li;
    });
    refs.membersList.replaceChildren(...memberNodes);

    // Очередь.
    if (!qEdit || !commandsEnabled) refs.picker.reset();
    refs.addForm.hidden = !qEdit;
    refs.urlInput.disabled = !commandsEnabled;
    refs.addBtn.disabled = !commandsEnabled;
    refs.qCount.textContent = String(state.queue.items.length);

    if (state.queue.items.length === 0) {
      refs.qList.replaceChildren(el("li", "queue-empty muted", "Очередь пуста"));
    } else {
      const rows = [];
      let lastGroup = "";
      state.queue.items.forEach((item, idx) => {
        if (item.group_title && item.group_title !== lastGroup) {
          lastGroup = item.group_title;
          rows.push(el("li", "queue-group-title", item.group_title));
        } else if (!item.group_title) {
          lastGroup = "";
        }
        const isCurrent = item.id === state.playback?.timeline?.item;
        const row = el("li", `queue-item${isCurrent ? " is-current" : ""}`);
        row.dataset.itemId = item.id;

        const body = el("div", "queue-item-body");
        body.append(el("div", "queue-item-title", item.title || item.locator || "Без названия"));
        const platform = channelForItem(item)?.platform;
        const meta = item.live || platform
          ? `${sourceLabel(platform || item.source)} · Эфир`
          : `${sourceLabel(item.source)}${item.duration > 0 ? ` · ${formatDuration(item.duration)}` : ""}`;
        body.append(el("div", "queue-item-meta", meta));

        const actions = el("div", "queue-item-actions");
        if (playNext && !isCurrent) {
          const playBtn = el("button", "btn-mini", "Включить");
          playBtn.type = "button";
          playBtn.dataset.action = "play";
          playBtn.disabled = !commandsEnabled;
          playBtn.onclick = () => handlers.onQueuePlay(item.id);
          actions.append(playBtn);
        }
        if (qEdit) {
          if (idx > 0) {
            const upBtn = el("button", "btn-mini", "↑");
            upBtn.type = "button";
            upBtn.ariaLabel = "Выше";
            upBtn.dataset.action = "up";
            upBtn.disabled = !commandsEnabled;
            upBtn.onclick = () => handlers.onQueueMove(item.id, idx - 1);
            actions.append(upBtn);
          }
          if (idx + 1 < state.queue.items.length) {
            const downBtn = el("button", "btn-mini", "↓");
            downBtn.type = "button";
            downBtn.ariaLabel = "Ниже";
            downBtn.dataset.action = "down";
            downBtn.disabled = !commandsEnabled;
            downBtn.onclick = () => handlers.onQueueMove(item.id, idx + 1);
            actions.append(downBtn);
          }
          const rmBtn = el("button", "btn-mini btn-mini-danger", "×");
          rmBtn.type = "button";
          rmBtn.ariaLabel = "Удалить";
          rmBtn.dataset.action = "remove";
          rmBtn.disabled = !commandsEnabled;
          rmBtn.onclick = () => handlers.onQueueRemove(item.id);
          actions.append(rmBtn);
        }
        if (actions.childElementCount > 0) {
          body.append(actions);
        }
        row.append(el("span", "queue-index", `${idx + 1}`), body);
        rows.push(row);
      });
      refs.qList.replaceChildren(...rows);
    }

    updateTimeReadout();
  }

  function updateTimeReadout() {
    if (!refs || !lastRoomView || (lastRoomView.phase !== "in_room" && lastRoomView.phase !== "reconnecting")) {
      return;
    }
    const { state, serverOffsetMs } = lastRoomView;
    const item = getCurrentItem(state);
    if (!item) {
      refs.timeSpan.textContent = "—";
      refs.seekBar.max = "100";
      if (!seeking) refs.seekBar.value = "0";
      return;
    }
    if (state.playback.live && !state.playback.shifted) {
      refs.timeSpan.textContent = "В эфире";
      return;
    }
    const dur = Number(item.duration || 0) || Number(lastPbView.duration || 0);
    const pos = computePositionSec(state, Date.now(), serverOffsetMs);
    refs.timeSpan.textContent = dur > 0 ? `${formatDuration(pos)} / ${formatDuration(dur)}` : formatDuration(pos);
    refs.seekBar.max = String(dur > 0 ? dur : Math.max(100, Math.ceil(pos + 30)));
    if (!seeking) {
      refs.seekBar.value = String(pos);
    }
  }

  function render(view) {
    if (view.phase !== "in_room") refs?.picker?.reset();
    if (view.phase === "invalid_link") {
      renderInvalid();
      return;
    }
    if (view.phase === "join" || view.phase === "connecting") {
      renderJoin(view);
      return;
    }
    if (view.phase === "left") {
      renderLeft(view);
      return;
    }
    lastRoomView = view;
    if (mountedScreen !== "room") {
      mountRoomScaffold();
    }
    patchRoom();
  }

  function updatePlaybackView(pbView) {
    lastPbView = pbView;
    if (mountedScreen === "room") {
      patchRoom();
    }
  }

  return { render, updatePlaybackView, updateTimeReadout, showToast };
}
