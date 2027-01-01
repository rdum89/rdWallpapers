// The window: your screens at the top, the chosen picture below them, and your wallpapers.

import "./style.css";

import { invoke } from "@tauri-apps/api/core";
import { getCurrentWindow } from "@tauri-apps/api/window";
import { focusPicture, renderLibrary, startLibrary, syncTiles } from "./library";
import {
  $, allScreens, app, change, clearOverride, command, connect, DEFAULT_CONFIG, el, fileName, hasSlideshowPictures, icon, isBundled,
  isSpanning, itemAt, keepSaved, key,
  leftOut, merge, monitors, NAME, overrideFor, picker, save, saved, say, setLibrary, setOverride, slideshowOn, toggle,
  usesFrame, type Item, type Monitor, type Override, type Snapshot, type Status,
} from "./model";
import { changeFolder, renderSettings, startSettings } from "./settings";
import { movable, renderStage, settle, startStage } from "./stage";

const win = getCurrentWindow();
const SPAN = "*span*";

// ---------- messages ----------
let toastTimer = 0;
function toast(text: string, options: { bad?: boolean } = {}) {
  const box = $("toast");
  box.textContent = text;
  box.classList.toggle("bad", !!options.bad);
  box.hidden = false;
  // Screen readers miss text that appears together with its box, so it also goes in a place that is always there.
  $("announce").textContent = text;
  window.clearTimeout(toastTimer);
  toastTimer = window.setTimeout(() => (box.hidden = true), options.bad ? 8000 : 3000);
}

// ---------- putting pictures on the desktop ----------
/** Shown as done at once; the background program confirms it a moment later. */
let expected: { pictures: Map<string, string>; until: number } | null = null;
function withExpected(status: Status | null): Status | null {
  if (!expected || !status) return status;
  const { pictures, until } = expected;
  const done = status.monitors.every((monitor) => !pictures.has(monitor.id) || key(monitor.picture ?? "") === key(pictures.get(monitor.id)!));
  if (done || Date.now() > until) expected = null;
  else for (const monitor of status.monitors) monitor.picture = pictures.get(monitor.id) ?? monitor.picture;
  return status;
}

async function put(item: Item, monitor: Monitor | null) {
  if (!app.running || app.error) return;
  settle();
  const several = monitors().length > 1;
  // The picture is redrawn from its own settings later, so whether it spans has to be one of them.
  if (several && isSpanning(item) !== !monitor) {
    const fit = overrideFor(item.path).fit_mode;
    const ready = await change(() =>
      setOverride(item.path, { span_both_screens: !monitor, force_panoramic: false, fit_mode: fit === "span" ? undefined : fit }));
    if (!ready) return;
  } else if (!(await saved())) return;
  const targets = monitor ? [monitor] : monitors();
  try {
    if (!(await invoke<boolean>("assign", { path: item.path, target: monitor?.id ?? SPAN }))) {
      return say(`${NAME} did not answer.`, { bad: true });
    }
  } catch (error) {
    return say(String(error), { bad: true });
  }
  expected = { pictures: new Map(targets.map((target) => [target.id, item.path])), until: Date.now() + 5000 };
  app.status = withExpected(app.status);
  // The screens go back to showing the desktop, which now has the picture.
  if (itemAt(app.chosen) === item) app.trying = false;
  renderAll();
  const number = monitor ? monitors().findIndex((other) => other.id === monitor.id) + 1 : 0;
  say(!several ? "Wallpaper set" : monitor ? `Set on screen ${number}` : `Set across ${allScreens()} screens`);
  refreshSoon();
}

function choose(item: Item | null) {
  const before = app.chosen;
  const again = !!item && itemAt(before) === item && app.trying;
  app.chosen = item && !again ? item.path : null;
  app.trying = !!app.chosen;
  renderAll();
  if (!app.chosen && before && $("bar").contains(document.activeElement)) focusPicture(before);
}

// ---------- the bar under the screens ----------
const own = (item: Item, patch: Partial<Override>) => void change(() => setOverride(item.path, patch));

function nextChange(): string {
  const next = app.status?.next_change_utc ? new Date(app.status.next_change_utc) : null;
  if (!slideshowOn() || !hasSlideshowPictures()) return "Your wallpaper stays as it is until you change it.";
  if (!next || Number.isNaN(next.getTime())) return "";
  if (next.getTime() <= Date.now()) return "The next picture comes soon.";
  const far = next.getTime() - Date.now() > 20 * 3600 * 1000;
  const time = next.toLocaleTimeString([], { hour: "numeric", minute: "2-digit" });
  return `The next picture comes ${far ? `on ${next.toLocaleDateString([], { weekday: "long" })} ` : ""}at ${time}.`;
}

function barText(): [string, string, boolean?] {
  if (app.error) {
    return [app.error, `Right-click the ${NAME} icon near the clock, choose Exit, then open ${NAME} again. It keeps the damaged file and starts with fresh settings.`, true];
  }
  if (!app.daemonFound) return [`Part of ${NAME} is missing`, "Install it again to change your wallpaper.", true];
  if (!app.running) return [`${NAME} is not running`, "Your wallpaper will not change until it is.", true];
  const item = itemAt(app.chosen);
  if (item) {
    const note = movable()
      ? "Drag it on a screen to move it. Double-click to centre it."
      : item.animated ? `Moving, ${item.width} × ${item.height}` : `${item.width} × ${item.height}`;
    return [fileName(item.path), note];
  }
  if (app.status?.last_problem) return [app.status.last_problem, nextChange(), true];
  if (!(app.config.library_folders ?? []).length) return ["Welcome", "Choose a folder of your own pictures, or try an example below."];
  if (!app.library.length) return [app.status?.scanning ? "Looking for pictures…" : "No pictures yet", "Choose a folder with pictures in it."];
  return [monitors().length > 1 ? "Choose a picture to see it on your screens" : "Choose a picture to see it on your screen", nextChange()];
}

function barControls(): Node[] {
  const item = itemAt(app.chosen);
  if (app.error || !app.daemonFound) return [];
  if (!app.running) {
    const start = async () => {
      try {
        await invoke("start_daemon");
        refreshSoon();
      } catch (error) {
        say(String(error), { bad: true });
      }
    };
    return [el("button", { class: "btn main", "data-id": "start", onclick: () => void start() }, `Start ${NAME}`)];
  }
  if (!item) return [];
  const settings = overrideFor(item.path);
  const spanning = isSpanning(item) && monitors().length > 1;
  const nodes: (Node | false)[] = [
    monitors().length > 1 &&
      el("button", { class: "btn main", "data-id": "span", onclick: () => void put(item, null) }, `Set across ${allScreens()}`),
    !spanning && !item.animated &&
      picker("Fit", settings.fit_mode ?? "", [
        ["", "Fit: Automatic"], ["fill", "Fit: Fill the screen"], ["fit", "Fit: Whole picture"], ["center", "Fit: Real size"],
        ["stretch", "Fit: Stretch"], ["tile", "Fit: Tile"],
      ], (fit) => own(item, { fit_mode: fit || undefined })),
    !spanning && monitors().some((monitor) => usesFrame(item, monitor)) &&
      picker("Frame", settings.border_preset ?? "", [
        ["", "Frame: Usual"], ["picture_frame", "Frame: Picture frame"], ["clean_matte", "Frame: Fine line"],
        ["sampled_edge", "Frame: Match edges"], ["solid", "Frame: Plain"],
      ], (frame) => own(item, { border_preset: frame || undefined })),
    toggle("In slideshow", !settings.excluded, (on) => own(item, { excluded: !on })),
    el("button", {
      class: "btn bare square", title: "Show what is on your desktop", "aria-label": "Show what is on your desktop",
      onclick: () => choose(null),
    }, icon("close")),
  ];
  return nodes.filter((node): node is Node => !!node);
}

let barBuilt = "";
function renderBar() {
  const [title, note, problem] = barText();
  if ($("bar-title").textContent !== title) $("bar-title").textContent = title;
  if ($("bar-note").textContent !== note) $("bar-note").textContent = note;
  $("bar-title").title = title;
  $("bar-note").title = note;
  $("bar").classList.toggle("problem", !!problem);
  const item = itemAt(app.chosen);
  // Building the controls again would close an open list, so only do it when something they show has changed.
  const signature = JSON.stringify([
    item?.path, item && overrideFor(item.path), app.running, app.daemonFound, app.error,
    monitors().map((monitor) => [monitor.id, monitor.width, monitor.height]),
  ]);
  if (signature === barBuilt) return;
  barBuilt = signature;
  const box = $("controls");
  const name = (node: Element) => node.getAttribute("aria-label") ?? node.closest("label")?.textContent ?? node.textContent;
  const focused = box.contains(document.activeElement) ? name(document.activeElement!) : null;
  box.replaceChildren(...barControls());
  if (focused) [...box.querySelectorAll<HTMLElement>("button, input, select")].find((node) => name(node) === focused)?.focus();
}

// ---------- the row above the wallpapers ----------
const TIMES: [number, string][] = [
  [60, "minute"], [300, "5 minutes"], [600, "10 minutes"], [1800, "30 minutes"], [3600, "hour"], [7200, "2 hours"],
  [21600, "6 hours"], [43200, "12 hours"], [86400, "day"], [604800, "week"],
];
let everyBuilt = "";
function renderHead() {
  const on = slideshowOn();
  const seconds = Number(app.config.interval_seconds ?? 1800);
  const signature = JSON.stringify([on, seconds, app.running, app.error]);
  $<HTMLButtonElement>("next").disabled = !app.running || !!app.error || !hasSlideshowPictures();
  $<HTMLButtonElement>("folder").disabled = !!app.error;
  $("folder").title = (app.config.library_folders ?? []).join("\n");
  // With damaged settings there may well be a folder, so do not ask for one.
  const ask = !app.error && !(app.config.library_folders ?? []).length;
  $("folder").lastChild!.textContent = ask ? "Choose folder" : "Change folder";
  $("folder").classList.toggle("main", ask);
  if (signature === everyBuilt) return;
  everyBuilt = signature;
  const times = TIMES.some(([value]) => value === seconds)
    ? TIMES
    // A time that was set by hand in the settings file.
    : [...TIMES, [seconds, `${Math.round(seconds / 6) / 10} minutes`] as [number, string]].sort((a, b) => a[0] - b[0]);
  const box = $("every");
  const focused = box.contains(document.activeElement);
  const every = picker("When the wallpaper changes", on ? String(seconds) : "never", [
    ["never", "Never change"], ...times.map(([value, text]): [string, string] => [String(value), `Change every ${text}`]),
  ], (value) => void setEvery(value));
  every.querySelector("select")!.disabled = !app.running || !!app.error;
  box.replaceChildren(every);
  if (focused) box.querySelector("select")!.focus();
}
async function setEvery(value: string) {
  const on = value !== "never";
  if (on && !(await change(() => (app.config.interval_seconds = Number(value))))) return;
  if (on !== slideshowOn() && (await command(on ? 2 : 3)) && app.status) app.status.state = on ? "playing" : "paused";
  everyBuilt = ""; // puts the choice back if the command failed
  renderAll();
  refreshSoon();
}

function renderAll() {
  renderStage();
  renderBar();
  renderHead();
  syncTiles();
}

// ---------- right-click menu ----------
let menuOpener: HTMLElement | null = null;
function closeMenu() {
  const menu = $("menu");
  if (menu.hidden) return;
  const focused = menu.contains(document.activeElement);
  menu.hidden = true;
  menu.replaceChildren();
  if (focused) menuOpener?.focus({ preventScroll: true });
}
function openMenu(item: Item, x: number, y: number) {
  const menu = $("menu");
  menuOpener = (document.activeElement as HTMLElement | null)?.closest<HTMLElement>(".tile") ?? null;
  const entry = (text: string, run: () => void, disabled = false) =>
    el("button", {
      role: "menuitem",
      disabled,
      onclick: () => {
        closeMenu();
        run();
      },
    }, text);
  const list = monitors();
  const stuck = !app.running || !!app.error;
  const out = !!overrideFor(item.path).excluded;
  menu.replaceChildren(
    ...list.map((monitor, index) =>
      entry(list.length > 1 ? `Set on screen ${index + 1}` : "Set as wallpaper", () => void put(item, monitor), stuck)),
    ...(list.length > 1 ? [entry(`Set across ${allScreens()} screens`, () => void put(item, null), stuck)] : []),
    el("hr"),
    entry(out ? "Put back in the slideshow" : "Leave out of the slideshow", () => own(item, { excluded: !out }), !!app.error),
    entry("Move to the Recycle Bin", () => void remove(item), !!app.error),
  );
  menu.hidden = false;
  const box = menu.getBoundingClientRect();
  menu.style.left = `${Math.max(8, Math.min(x, window.innerWidth - box.width - 8))}px`;
  menu.style.top = `${Math.max(8, Math.min(y, window.innerHeight - box.height - 8))}px`;
  menu.querySelector<HTMLElement>("button:enabled")?.focus();
}

function ask(question: string, note: string, yes: string): Promise<boolean> {
  return new Promise((resolve) => {
    const box = $<HTMLDialogElement>("ask");
    box.replaceChildren(
      el("h2", { id: "ask-title" }, question),
      el("p", {}, note),
      el("div", { class: "row" },
        el("button", { class: "btn main", onclick: () => box.close("yes") }, yes),
        el("button", { class: "btn", autofocus: true, onclick: () => box.close("") }, "Keep it")),
    );
    box.returnValue = "";
    box.addEventListener("close", () => resolve(box.returnValue === "yes"), { once: true });
    box.showModal();
  });
}
async function remove(item: Item) {
  const name = fileName(item.path);
  const bundled = isBundled(item);
  const note = bundled
    ? "You can restore it from the Recycle Bin. It also comes back when you install or update the app."
    : "The file leaves your pictures folder. You can restore it from the Recycle Bin.";
  if (!(await ask(`Move ${name} to the Recycle Bin?`, note, "Move it"))) return;
  try {
    await invoke<boolean>("delete_wallpaper", { path: item.path });
  } catch (error) {
    return say(String(error), { bad: true });
  }
  setLibrary(app.library.filter((other) => other.path !== item.path), Object.fromEntries(app.thumbs));
  clearOverride(item.path);
  // An example that comes back with an update still stays out of the slideshow.
  if (bundled) setOverride(item.path, { excluded: true });
  void save();
  renderLibrary();
  renderAll();
  say(`Moved ${name} to the Recycle Bin`);
  refreshSoon();
}

// ---------- keeping up with the background program ----------
let libraryPending = false;
let libraryTries = 0;
function takeLibrary(snapshot: Snapshot) {
  // These files may be being replaced right now; try again on the next round.
  if (snapshot.library && snapshot.thumbs) {
    setLibrary(snapshot.library, snapshot.thumbs);
    libraryPending = false;
    libraryTries = 0;
  } else {
    libraryPending = ++libraryTries < 6;
  }
}
function takeStatus(running: boolean, status: Status | null) {
  // Keep the last status if the file could not be read for a moment.
  if (status || !running || !app.running) app.status = withExpected(status);
  app.running = running;
}
function takeSettings(snapshot: Snapshot) {
  app.error = snapshot.config_error ?? snapshot.overrides_error;
  app.config = merge(DEFAULT_CONFIG, snapshot.config ?? {});
  if (typeof snapshot.start_with_windows === "boolean") app.config.start_with_windows = snapshot.start_with_windows;
  app.overrides = snapshot.overrides ?? {};
  keepSaved();
}

let refreshing = false;
async function refresh() {
  if (document.hidden || refreshing) return;
  refreshing = true;
  try {
    const about = () => JSON.stringify([app.status?.scanning, leftOut()]);
    const before = about();
    const live = await invoke<{ running: boolean; status: Status | null }>("live");
    const newLibrary =
      live.status &&
      (live.status.pid !== app.status?.pid || live.status.library_revision !== app.status?.library_revision);
    if (live.running && (newLibrary || !app.running || libraryPending || app.error)) {
      const snapshot = await invoke<Snapshot>("load");
      // Damaged settings are put aside when the background program starts.
      if (app.error && !snapshot.config_error && !snapshot.overrides_error) takeSettings(snapshot);
      app.daemonFound = snapshot.daemon_found;
      takeStatus(snapshot.running, snapshot.status);
      takeLibrary(snapshot);
      renderLibrary();
    } else {
      takeStatus(live.running, live.status);
      if (before !== about()) renderLibrary();
    }
    renderAll();
    renderSettings();
  } catch (error) {
    say(String(error), { bad: true });
  } finally {
    refreshing = false;
  }
}
function refreshSoon() {
  for (const wait of [350, 1200]) setTimeout(() => void refresh(), wait);
}

/** Looks for new pictures when the window is opened or come back to, but not again within a minute. */
let looked = 0;
function lookForPictures() {
  if (!app.running || app.error || Date.now() - looked < 60_000) return;
  looked = Date.now();
  void invoke<boolean>("command", { code: 7 }).catch(() => {});
}

// ---------- the accent colour chosen in Windows ----------
async function takeAccent() {
  const colours = await invoke<{ dark: string; light: string } | null>("accent").catch(() => null);
  if (!colours) return;
  const brightness = (hex: string) =>
    [1, 3, 5].reduce((sum, at, i) => {
      const v = parseInt(hex.slice(at, at + 2), 16) / 255;
      return sum + [0.2126, 0.7152, 0.0722][i] * (v <= 0.04045 ? v / 12.92 : ((v + 0.055) / 1.055) ** 2.4);
    }, 0);
  for (const [theme, back] of [["dark", 0.0144], ["light", 0.896]] as const) {
    const colour = colours[theme];
    const own = brightness(colour);
    const root = document.documentElement.style;
    root.setProperty(`--accent-${theme}`, colour);
    // Black or white, whichever is easier to read on it.
    root.setProperty(`--on-accent-${theme}`, own > 0.179 ? "#000" : "#fff");
    // An outline needs three to one against the window behind it.
    const ratio = (Math.max(own, back) + 0.05) / (Math.min(own, back) + 0.05);
    root.setProperty(`--ring-${theme}`, ratio >= 3 ? colour : theme === "dark" ? "#fff" : "#1b1b1b");
  }
}

// ---------- start ----------
function openSettings(open: boolean) {
  $("settings").hidden = !open;
  $("home").hidden = open;
  if (open) renderSettings();
  else {
    renderAll();
    renderLibrary();
  }
  (open ? $("close-settings") : $("open-settings")).focus();
}

function wire() {
  $("folder").append(icon("folder"), "Change folder");
  $("next").append(icon("next"), "Next");
  $("search-box").prepend(icon("search"));
  $("open-settings").append(icon("settings"));
  $("close-settings").append(icon("back"));

  connect({
    toast,
    changed: () => {
      renderAll();
      renderSettings();
    },
  });
  startStage({
    put: (monitor) => {
      const item = itemAt(app.chosen);
      if (item) void put(item, monitor);
    },
    choose,
  });
  startLibrary({ choose, menu: openMenu });
  startSettings();

  $("folder").addEventListener("click", () => void changeFolder());
  $("next").addEventListener("click", () => {
    choose(null);
    void command(5).then(refreshSoon);
  });
  $("open-settings").addEventListener("click", () => openSettings(true));
  $("close-settings").addEventListener("click", () => openSettings(false));
  $("scroller").addEventListener("scroll", closeMenu, { passive: true });

  document.addEventListener("pointerdown", (event) => {
    if (!(event.target as HTMLElement).closest("#menu")) closeMenu();
  });
  document.addEventListener("contextmenu", (event) => {
    if ((event.target as HTMLElement).closest("input")) return;
    event.preventDefault();
    closeMenu();
  });
  document.addEventListener("keydown", (event) => {
    const target = event.target as HTMLElement;
    if (event.key === "Escape") {
      // Escape in an open list or a question only closes that.
      if (target.closest("select, dialog")) return;
      if (!$("menu").hidden) closeMenu();
      else if (!$("settings").hidden) openSettings(false);
      else if (app.chosen && !target.closest("#search")) choose(null);
    } else if (event.ctrlKey && event.key.toLowerCase() === "f") {
      event.preventDefault();
      if ($("settings").hidden) $("search").focus();
    } else if (!$("menu").hidden && (event.key === "ArrowDown" || event.key === "ArrowUp")) {
      event.preventDefault();
      const entries = [...$("menu").querySelectorAll<HTMLElement>("button:enabled")];
      const at = entries.indexOf(document.activeElement as HTMLElement);
      entries[(at + (event.key === "ArrowDown" ? 1 : -1) + entries.length) % entries.length]?.focus();
    } else if (!$("menu").hidden && event.key === "Tab") {
      closeMenu();
    }
  });
  const back = () => {
    if (document.hidden) return;
    void refresh();
    void takeAccent();
    lookForPictures();
  };
  document.addEventListener("visibilitychange", back);
  window.addEventListener("focus", back);

  let frame = 0;
  window.addEventListener("resize", () => {
    closeMenu();
    frame ||= requestAnimationFrame(() => {
      frame = 0;
      if ($("home").hidden) return;
      renderAll();
      renderLibrary();
    });
  });
  // Changes are saved as they are made; closing only waits for one still being written.
  void win.onCloseRequested(async () => {
    settle();
    await saved();
  });
}

async function main() {
  wire();
  void takeAccent();
  try {
    const snapshot = await invoke<Snapshot>("load");
    takeSettings(snapshot);
    app.version = snapshot.version ?? "";
    app.daemonFound = snapshot.daemon_found;
    takeStatus(snapshot.running, snapshot.status);
    takeLibrary(snapshot);
  } catch (error) {
    app.error = `The settings could not be loaded: ${error}`;
  }
  renderAll();
  renderLibrary();
  await win.show();
  await win.setFocus();
  // The sizes are only right once the window is showing.
  requestAnimationFrame(() => {
    renderAll();
    renderLibrary();
  });
  lookForPictures();
  setInterval(() => void refresh(), 1500);
}

void main();
