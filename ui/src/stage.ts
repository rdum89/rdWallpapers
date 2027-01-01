// The screens at the top: what is on the desktop, or the chosen picture on them before it is set.

import {
  $, app, change, el, fileName, isSpanning, itemAt, monitors, overrideFor, setOverride, thumbOf, thumbUrl, usesFrame,
  type Item, type Monitor,
} from "./model";

interface Hooks {
  /** Puts the chosen picture on one screen, or across all of them. */
  put(monitor: Monitor): void;
  /** A screen was clicked: choose the picture it shows. */
  choose(item: Item): void;
}

const FRAMES: Record<string, string> = {
  wood: "#7A4E2D",
  matte_black: "#1B1B1D",
  brushed_gold: "#B8963E",
  museum_mat: "#2A2420",
};
/** Space between the screens, and the room a button under a screen needs. */
const GAP = 14;
const LABEL = 136;

interface Shown {
  monitor: Monitor;
  item: Item | undefined;
  width: number;
  height: number;
  box: HTMLElement;
  wall: HTMLElement;
  frame: HTMLElement;
  image: HTMLImageElement;
  missing: HTMLElement;
  /** How far the picture can move, in pixels: negative when it is larger than the screen. */
  slack: [number, number];
}

let shown: Shown[] = [];
let built = "";
let hooks: Hooks;

function pictureOn(monitor: Monitor): Item | undefined {
  const chosen = itemAt(app.chosen);
  return chosen && app.trying ? chosen : itemAt(monitor.picture);
}
/** One picture across every screen, instead of a whole one on each. */
function across(item: Item): boolean {
  return monitors().length > 1 && isSpanning(item) && monitors().every((monitor) => pictureOn(monitor) === item);
}

function wallColour(preset: string, item: Item): string {
  const settings = app.config.border_presets?.[preset] ?? {};
  if (preset !== "sampled_edge") return settings.bg_color ?? "#1E1A2E";
  const thumb = thumbOf(item.path);
  if (thumb?.light === undefined) return "#181d2b";
  const light = thumb.light * (1 - (settings.darken_percent ?? 15) / 100);
  return `oklch(${light.toFixed(3)} ${thumb.chroma} ${thumb.hue})`;
}

/** Puts the picture where the background program would, at the scale of the small screen. */
function place(screen: Shown) {
  const { monitor, item, width: W, height: H, wall, frame, image } = screen;
  screen.slack = [0, 0];
  frame.removeAttribute("style");
  image.removeAttribute("style");
  wall.style.background = item ? "#000" : "";
  if (!item || !thumbUrl(item.path)) return;
  const own = overrideFor(item.path);
  const scale = W / monitor.width;
  const set = (left: number, top: number, width: number, height: number) =>
    Object.assign(frame.style, { left: `${left}px`, top: `${top}px`, width: `${width}px`, height: `${height}px` });

  const all = monitors();
  if (across(item)) {
    const index = all.findIndex((other) => other.id === monitor.id);
    const shape = item.width / item.height;
    const inOneRow = all.every((other, i) => i === 0 || all[i - 1].x + all[i - 1].width <= other.x);
    if (inOneRow) {
      // Every screen is a slice of one strip of equal height, less the gap behind the bezels.
      const tallest = Math.max(...all.map((other) => other.height));
      const gap = Math.max(0, app.config.bezel_offset_px ?? 0) / tallest;
      const shapes = all.map((other) => other.width / other.height);
      const total = shapes.reduce((sum, other) => sum + other, gap * (all.length - 1));
      const before = shapes.slice(0, index).reduce((sum, other) => sum + other + gap, 0);
      const wide = Math.max(total, shape);
      const high = wide / shape;
      set(-((wide - total) / 2 + before) * H, (-(high - 1) / 2) * H, wide * H, high * H);
    } else {
      // Stacked screens each show the part of the picture they sit in front of.
      const left = Math.min(...all.map((other) => other.x));
      const top = Math.min(...all.map((other) => other.y));
      const wideAll = Math.max(...all.map((other) => other.x + other.width)) - left;
      const down = Math.max(...all.map((other) => other.y + other.height)) - top;
      const ratio = Math.max(wideAll / item.width, down / item.height);
      const [w, h] = [item.width * ratio, item.height * ratio];
      set(-((w - wideAll) / 2 + monitor.x - left) * scale, -((h - down) / 2 + monitor.y - top) * scale, w * scale, h * scale);
    }
    return;
  }

  const fit = own.fit_mode || "fill";
  let width = W;
  let height = H;
  let edge = 0;
  if (usesFrame(item, monitor)) {
    const preset = own.border_preset ?? app.config.default_border_preset ?? "picture_frame";
    const settings = app.config.border_presets?.[preset] ?? {};
    wall.style.background = wallColour(preset, item);
    if (preset === "picture_frame") {
      const museum = settings.style === "museum_mat";
      // The real widths in real pixels (make_frame_style in layout.cpp), at the small screen's scale.
      const mat = (museum ? 96 : 24) * scale;
      const wood = (museum ? 8 : 40) * scale;
      edge = mat + wood;
      frame.style.padding = `${mat}px`;
      frame.style.background = settings.mat_color ?? "#FFF6FA";
      frame.style.border = `${wood}px solid ${FRAMES[settings.style] ?? FRAMES.wood}`;
      frame.style.boxShadow = "0 4px 16px rgb(0 0 0 / 0.55)";
    } else if (preset === "clean_matte") {
      // Two lines with 16 pixels between them. A line never gets too thin to see here.
      const line = settings.thickness_px === 0 ? 0 : Math.max(1, (settings.thickness_px ?? 2) * scale);
      const paint = `${line}px solid ${settings.border_color ?? "#FF7EB6"}`;
      edge = line * 2 + 16 * scale;
      frame.style.padding = `${line + 16 * scale}px`;
      frame.style.border = paint;
      image.style.outline = paint;
    }
    const fits = Math.min(1, (W - edge * 2) / (item.width * scale), (H - edge * 2) / (item.height * scale));
    width = item.width * scale * fits;
    height = item.height * scale * fits;
  } else if (fit === "tile") {
    frame.style.background = `url("${image.src}") 0 0 / ${item.width * scale}px ${item.height * scale}px`;
    image.style.visibility = "hidden";
  } else if (fit !== "stretch" || item.animated) {
    const pick = fit === "fit" && !item.animated ? Math.min : Math.max;
    const ratio = pick(W / item.width, H / item.height);
    width = item.width * ratio;
    height = item.height * ratio;
  }
  const outer = [width + edge * 2, height + edge * 2];
  const slack = [W - outer[0], H - outer[1]];
  const at = (offset: number, room: number) => ((offset + 1) / 2) * room;
  const [x, y] = item.animated ? [0, 0] : [own.offset_x ?? 0, own.offset_y ?? 0];
  set(at(x, slack[0]), at(y, slack[1]), outer[0], outer[1]);
  if (!item.animated && fit !== "stretch" && fit !== "tile") screen.slack = [slack[0], slack[1]];
}

const canMove = (screen: Shown) =>
  !app.error && !!screen.item && screen.item === itemAt(app.chosen) && screen.slack.some((room) => Math.abs(room) > 2);
/** Whether the chosen picture can be moved on at least one screen. */
export const movable = () => shown.some(canMove);

function moveTo(item: Item, x: number, y: number) {
  const tidy = (value: number) => Math.round(Math.max(-1, Math.min(1, value)) * 100) / 100;
  setOverride(item.path, { offset_x: tidy(x), offset_y: tidy(y) });
  shown.forEach(place);
}

/** The arrow keys do what dragging does, for anyone not using a mouse. */
let nudging = 0;
function nudge(screen: Shown, event: KeyboardEvent) {
  const step = { ArrowLeft: [-1, 0], ArrowRight: [1, 0], ArrowUp: [0, -1], ArrowDown: [0, 1] }[event.key];
  if (!step || !canMove(screen)) return;
  event.preventDefault();
  const own = overrideFor(screen.item!.path);
  const [x, y] = [own.offset_x ?? 0, own.offset_y ?? 0].map((from, axis) => {
    const room = screen.slack[axis];
    return Math.abs(room) <= 2 ? from : from + step[axis] * Math.sign(room) * 0.05;
  });
  moveTo(screen.item!, x, y);
  window.clearTimeout(nudging);
  nudging = window.setTimeout(settle, 500);
}
/** Saves a move made with the arrow keys now, instead of a moment later. */
export function settle() {
  if (!nudging) return;
  window.clearTimeout(nudging);
  nudging = 0;
  void change(() => {});
}

let dragging = false;
function drag(screen: Shown, start: PointerEvent) {
  if (start.button !== 0 || !canMove(screen)) return;
  const item = screen.item!;
  const own = overrideFor(item.path);
  const from = [own.offset_x ?? 0, own.offset_y ?? 0];
  let moved = false;
  const move = (event: PointerEvent) => {
    const by = [event.clientX - start.clientX, event.clientY - start.clientY];
    if (!moved && Math.hypot(by[0], by[1]) < 4) return;
    moved = dragging = true;
    const [x, y] = [0, 1].map((axis) => {
      const room = screen.slack[axis];
      return Math.abs(room) <= 2 ? from[axis] : from[axis] + (by[axis] / room) * 2;
    });
    moveTo(item, x, y);
  };
  const end = () => {
    dragging = false;
    screen.box.removeEventListener("pointermove", move);
    screen.box.removeEventListener("pointerup", end);
    screen.box.removeEventListener("pointercancel", end);
    if (moved) void change(() => {});
  };
  screen.box.setPointerCapture(start.pointerId);
  screen.box.addEventListener("pointermove", move);
  screen.box.addEventListener("pointerup", end);
  screen.box.addEventListener("pointercancel", end);
}

// ---------- building ----------
/** Shown before the background program has said which screens there are. */
const NO_SCREENS: Monitor = { id: "", x: 0, y: 0, width: 2560, height: 1440, primary: true, refresh_hz: null, picture: null };

function build(list: Monitor[]) {
  const root = $("screens");
  const room = { width: root.clientWidth, height: Math.max(96, Math.min(320, window.innerHeight * 0.27)) };
  const left = Math.min(...list.map((m) => m.x));
  const top = Math.min(...list.map((m) => m.y));
  const high = Math.max(...list.map((m) => m.y + m.height)) - top;
  // Side by side, every screen has its button below it. Screens above one another share a row of buttons.
  const row = list.every((m, i) => i === 0 || list[i - 1].x + list[i - 1].width <= m.x);
  const wide = row ? list.reduce((sum, m) => sum + m.width, 0) : Math.max(...list.map((m) => m.x + m.width)) - left;
  const scale = Math.min((room.width - GAP * (list.length - 1)) / wide, room.height / high);
  const [across, down] = [wide * scale, high * scale];

  let x = 0;
  shown = list.map((monitor, index) => {
    // Screens that touch are drawn a little smaller, so there is a gap between them.
    const size = row ? scale : scale * 0.965;
    const width = monitor.width * size;
    const height = monitor.height * size;
    const image = el("img", { alt: "", draggable: "false" });
    const frame = el("span", { class: "frame" }, image);
    const wall = el("span", { class: "wall" }, frame);
    const missing = el("span", { class: "missing", hidden: true });
    wall.append(missing);
    const column = row ? Math.max(width, list.length > 1 ? Math.min(LABEL, room.width / list.length - GAP) : width) : width;
    const at = row ? x + (column - width) / 2 : (monitor.x - left) * scale;
    const box = el(
      "div",
      {
        class: "screen",
        "data-monitor": monitor.id,
        style: { left: `${at}px`, top: `${(monitor.y - top) * scale}px`, width: `${width}px`, height: `${height}px` },
      },
      wall,
    );
    const screen: Shown = { monitor, item: undefined, width, height, box, wall, frame, image, missing, slack: [0, 0] };
    box.addEventListener("pointerdown", (event) => drag(screen, event));
    box.addEventListener("keydown", (event) => nudge(screen, event));
    box.addEventListener("click", () => screen.item && screen.item !== itemAt(app.chosen) && hooks.choose(screen.item));
    box.addEventListener("dblclick", () => canMove(screen) && void change(() => moveTo(screen.item!, 0, 0)));

    const name = list.length > 1 ? `Screen ${index + 1}` : "Your screen";
    const label = !monitor.id
      ? null
      : app.chosen
        ? el("button", {
            class: list.length > 1 ? "btn" : "btn main",
            "data-put": monitor.id,
            disabled: !app.running || !!app.error,
            onclick: () => hooks.put(monitor),
          }, list.length > 1 ? `Set on screen ${index + 1}` : "Set as wallpaper")
        : el("span", { class: "name" }, name);
    const under = el("div", { class: "under" }, label);
    if (row) Object.assign(under.style, { left: `${x}px`, width: `${column}px`, top: `${down + 10}px` });
    x += column + GAP;
    return Object.assign(screen, { under });
  });

  const total = row ? x - GAP : across;
  const inner = el("div", { class: "inner", style: { width: `${total}px`, height: `${down + 44}px` } });
  inner.append(...shown.map((screen) => screen.box));
  const unders = shown.map((screen) => (screen as Shown & { under: HTMLElement }).under);
  if (row) inner.append(...unders);
  else inner.append(el("div", { class: "unders", style: { top: `${down + 10}px` } }, ...unders));
  root.replaceChildren(inner);
}

/** Draws the screens. They are only made again when their layout has changed, so a button keeps the keyboard. */
export function renderStage() {
  if (dragging) return;
  const named = monitors();
  const list = named.length ? named : [NO_SCREENS];
  const signature = JSON.stringify([
    $("screens").clientWidth, window.innerHeight, !!app.chosen, app.running, !!app.error,
    list.map((m) => [m.id, m.x, m.y, m.width, m.height]),
  ]);
  if (signature !== built) {
    built = signature;
    const focused = $("screens").contains(document.activeElement)
      ? document.activeElement!.closest<HTMLElement>("[data-put], [data-monitor]")
      : null;
    const again = focused?.dataset.put ? `[data-put="${CSS.escape(focused.dataset.put)}"]` : focused ? `[data-monitor="${CSS.escape(focused.dataset.monitor!)}"]` : null;
    build(list);
    if (again) $("screens").querySelector<HTMLElement>(again)?.focus({ preventScroll: true });
  }
  shown.forEach((screen, index) => {
    screen.monitor = list[index];
    screen.item = pictureOn(screen.monitor);
    const url = thumbUrl(screen.item?.path);
    screen.image.hidden = !url;
    // Until a picture is set here, Windows shows whatever was there before.
    screen.missing.textContent = screen.monitor.picture ? "This picture is not in your folder" : "Your Windows wallpaper";
    screen.missing.hidden = !!screen.item || !screen.monitor.id || !app.library.length;
    if (url && screen.image.getAttribute("src") !== url) screen.image.src = url;
  });
  shown.forEach((screen, index) => {
    place(screen);
    const { box, item } = screen;
    const move = canMove(screen);
    box.classList.toggle("movable", move);
    box.classList.toggle("choosable", !!item && !move && item !== itemAt(app.chosen));
    const name = shown.length > 1 ? `Screen ${index + 1}` : "Your screen";
    const what = item ? `showing ${fileName(item.path)}` : "no picture";
    box.setAttribute("role", move ? "group" : "img");
    box.setAttribute("aria-label", `${name}, ${what}.${move ? " Use the arrow keys to move the picture." : ""}`);
    if (move) box.tabIndex = 0;
    else box.removeAttribute("tabindex");
  });
}

export function startStage(with_: Hooks) {
  hooks = with_;
}
