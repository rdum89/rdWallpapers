// What the window knows, the rules it shares with the background program, and saving.

/** The name shown in the window. */
export const NAME = "rdWallpapers";

import { invoke } from "@tauri-apps/api/core";

export type Json = Record<string, any>;

export interface Monitor {
  id: string;
  x: number;
  y: number;
  width: number;
  height: number;
  primary: boolean;
  refresh_hz: number | null;
  picture: string | null;
}

export interface Status {
  pid: number;
  library_revision?: number;
  state: "playing" | "paused" | "stopped";
  next_change_utc: string | null;
  interval_seconds: number;
  can_go_back: boolean;
  last_problem: string | null;
  scanning?: boolean;
  /** Files left out of the library: kept online by OneDrive or similar, or not readable by Windows. */
  cloud_only?: number;
  unreadable?: number;
  monitors: Monitor[];
}

export interface Item {
  path: string;
  width: number;
  height: number;
  animated: boolean;
  created_ticks?: number;
  modified_ticks?: number;
}

export interface Override {
  fit_mode?: string;
  border_preset?: string;
  allow_sub1440p_on_4k?: boolean;
  force_panoramic?: boolean;
  span_both_screens?: boolean;
  excluded?: boolean;
  offset_x?: number;
  offset_y?: number;
}

/** A thumbnail and the picture's main colour in OKLCH. */
export interface Thumb {
  file: string;
  hue?: number;
  chroma?: number;
  light?: number;
}

export interface Snapshot {
  version?: string;
  data_dir: string;
  daemon_found: boolean;
  running: boolean;
  start_with_windows?: boolean | null;
  config: Json | null;
  config_error: string | null;
  overrides: Record<string, Override> | null;
  overrides_error: string | null;
  status: Status | null;
  library: Item[] | null;
  thumbs: Record<string, Thumb> | null;
}

export const DEFAULT_CONFIG: Json = {
  library_folders: [],
  interval_seconds: 1800,
  auto_pause_on_game: true,
  game_process_blacklist: [],
  bezel_offset_px: 0,
  default_border_preset: "picture_frame",
  border_presets: {
    solid: { bg_color: "#1E1A2E" },
    sampled_edge: { darken_percent: 15 },
    picture_frame: { style: "wood", mat_color: "#FFF6FA", bg_color: "#262038" },
    clean_matte: { border_color: "#FF7EB6", thickness_px: 2, bg_color: "#1E1A2E" },
  },
  start_with_windows: true,
};

export const app = {
  config: structuredClone(DEFAULT_CONFIG),
  overrides: {} as Record<string, Override>,
  status: null as Status | null,
  version: "",
  running: false,
  daemonFound: false,
  /** Newest first. */
  library: [] as Item[],
  thumbs: new Map<string, Thumb>(),
  /** Set when a settings file is damaged: nothing may be saved over it. */
  error: null as string | null,
  /** The chosen picture: the bar under the screens is about this one. */
  chosen: null as string | null,
  /** The screens show the chosen picture, instead of what is on the desktop. */
  trying: false,
};

export const key = (path: string) => path.toLowerCase();
export const fileName = (path: string) => path.split(/[\\/]/).pop() || path;
export const folderName = (path: string) => fileName(path.replace(/[\\/]+$/, "")) || path;

export function merge(base: Json, extra: Json): Json {
  const out: Json = structuredClone(base);
  for (const [name, value] of Object.entries(extra)) {
    const both = value && typeof value === "object" && !Array.isArray(value) && out[name] && typeof out[name] === "object";
    out[name] = both ? merge(out[name], value) : value;
  }
  return out;
}

let byPath = new Map<string, Item>();
export const itemAt = (path: string | null | undefined): Item | undefined => (path ? byPath.get(key(path)) : undefined);

export function setLibrary(items: Item[], thumbs: Record<string, Thumb>) {
  const added = (item: Item) => item.created_ticks || item.modified_ticks || 0;
  app.library = [...items].sort((a, b) => added(b) - added(a) || fileName(a.path).localeCompare(fileName(b.path)));
  byPath = new Map(app.library.map((item) => [key(item.path), item]));
  app.thumbs = new Map(Object.entries(thumbs).map(([path, thumb]) => [key(path), thumb]));
  if (!itemAt(app.chosen)) app.chosen = null;
}

export const thumbOf = (path: string | null | undefined): Thumb | undefined =>
  path ? app.thumbs.get(key(path)) : undefined;
export function thumbUrl(path: string | null | undefined): string | null {
  const thumb = thumbOf(path);
  return thumb ? `http://thumb.localhost/${thumb.file}` : null;
}

// ---------- per-picture settings: paths ignore case, and defaults are not stored ----------
const overrideKey = (path: string) => Object.keys(app.overrides).find((name) => key(name) === key(path));
export function overrideFor(path: string): Override {
  const exact = app.overrides[path];
  if (exact) return exact;
  const name = overrideKey(path);
  return name ? app.overrides[name] : {};
}
export function setOverride(path: string, patch: Partial<Override>) {
  const name = overrideKey(path) ?? path;
  const next: Override = { ...app.overrides[name], ...patch };
  for (const field of Object.keys(next) as (keyof Override)[]) {
    const value = next[field];
    // span_both_screens is kept when false: it stops a wide picture from spanning.
    if (value === undefined || (field !== "span_both_screens" && !value)) delete next[field];
    else if (typeof value === "number" && Math.abs(value) < 0.005) delete next[field];
  }
  if (Object.keys(next).length) app.overrides[name] = next;
  else delete app.overrides[name];
}
export function clearOverride(path: string) {
  const name = overrideKey(path);
  if (name) delete app.overrides[name];
}

// ---------- rules shared with the daemon ----------
export const slideshowOn = () => app.running && app.status?.state === "playing";
export const hasSlideshowPictures = () => app.library.some((item) => !overrideFor(item.path).excluded);
/** Pictures that come with the app are not in one of the person's own folders. */
export const isBundled = (item: Item) =>
  !(app.config.library_folders ?? []).some((folder: string) => key(item.path).startsWith(`${key(folder).replace(/[\\/]+$/, "")}\\`));

/** Left to right, as they are shown. */
export function monitors(): Monitor[] {
  return [...(app.status?.monitors ?? [])].sort((a, b) => a.x - b.x || a.y - b.y);
}
export const allScreens = () => (monitors().length === 2 ? "both" : "all");

/** Smaller than the screen, or than 2560 × 1440 on a larger one. */
export const isSmall = (item: Item, monitor: Monitor) =>
  item.width < Math.min(monitor.width, 2560) || item.height < Math.min(monitor.height, 1440);
export function isSpanning(item: Item): boolean {
  if (item.animated) return false;
  const own = overrideFor(item.path);
  if (own.span_both_screens !== undefined) return own.span_both_screens;
  return !!own.force_panoramic || own.fit_mode === "span" || (item.height > 0 && item.width / item.height >= 2.4);
}
/** Whether the daemon frames the picture on this screen instead of filling it. */
export function usesFrame(item: Item, monitor: Monitor): boolean {
  if (item.animated || (isSpanning(item) && monitors().length > 1)) return false;
  const { fit_mode: fit = "", border_preset: border } = overrideFor(item.path);
  return (fit === "" || fit === "center") && (isSmall(item, monitor) || !!border || fit === "center");
}
// ---------- messages and saving ----------
type Toast = (text: string, options?: { bad?: boolean }) => void;
let toast: Toast = () => {};
let changed: () => void = () => {};
export function connect(hooks: { toast: Toast; changed: () => void }) {
  toast = hooks.toast;
  changed = hooks.changed;
}
export const say: Toast = (text, options) => toast(text, options);

let saving: Promise<boolean> = Promise.resolve(true);
let waiting = 0;
/** What is on disk, to go back to when a change cannot be saved. */
let onDisk = "";
export const keepSaved = () => (onDisk = JSON.stringify([app.config, app.overrides]));
/** Resolves once everything changed so far is on disk. */
export const saved = () => saving;

export function save(options: { rescan?: boolean; notify?: boolean } = {}): Promise<boolean> {
  waiting++;
  saving = saving.then(async () => {
    waiting--;
    if (app.error) return false;
    const now = JSON.stringify([app.config, app.overrides]);
    try {
      const told = await invoke<boolean>("save", {
        config: app.config,
        overrides: app.overrides,
        rescan: options.rescan ?? false,
        notify: options.notify ?? true,
      });
      onDisk = now;
      if (!told && app.running) say("Saved, but the wallpaper has not updated yet.", { bad: true });
      return true;
    } catch (error) {
      say(`Not saved. ${error}`, { bad: true });
      // Show what is really in use, unless a later change is about to be saved.
      if (!waiting && onDisk) {
        [app.config, app.overrides] = JSON.parse(onDisk);
        changed();
      }
      return false;
    }
  });
  return saving;
}

/** Makes a change, shows it and saves it. Resolves once it is on disk. */
export function change(edit: () => void, options: { rescan?: boolean } = {}): Promise<boolean> {
  if (app.error) return Promise.resolve(false);
  edit();
  changed();
  return save(options);
}

/** Why some files are missing from the library, in plain words. */
export function leftOut(): string[] {
  const { cloud_only: online = 0, unreadable = 0 } = app.status ?? {};
  const files = (count: number) => (count === 1 ? "1 file is" : `${count} files are`);
  return [
    online > 0 &&
      `${files(online)} left out because ${online === 1 ? "it is" : "they are"} only online. In File Explorer, right-click the folder and choose "Always keep on this device".`,
    unreadable > 0 && `${files(unreadable)} left out because Windows cannot open ${unreadable === 1 ? "it" : "them"}.`,
  ].filter((text): text is string => !!text);
}

/** 2 turns the slideshow on, 3 turns it off, 5 shows the next picture, 7 looks for new pictures. */
export async function command(code: number): Promise<boolean> {
  try {
    if (await invoke<boolean>("command", { code })) return true;
    say(`${NAME} did not answer.`, { bad: true });
  } catch (error) {
    say(String(error), { bad: true });
  }
  return false;
}

/** Small DOM builder. Text is always inserted as text, so file names are safe. */
export function el<K extends keyof HTMLElementTagNameMap>(
  tag: K,
  props: Json = {},
  ...children: (Node | string | null | false | undefined)[]
): HTMLElementTagNameMap[K] {
  const node = document.createElement(tag);
  for (const [name, value] of Object.entries(props)) {
    if (value === undefined || value === null || value === false) continue;
    if (name.startsWith("on")) node.addEventListener(name.slice(2), value);
    else if (name === "class") node.className = value;
    else if (name === "style") Object.assign(node.style, value);
    else if (name === "checked" || name === "value" || name === "disabled") (node as Json)[name] = value;
    else node.setAttribute(name, value === true ? "" : String(value));
  }
  node.append(...children.filter((child): child is Node | string => !!child));
  return node;
}
/** Pixel icons on a 10 × 10 grid, to match the app's own icon. They take the colour of the text beside them. */
const ICONS = {
  folder: [
    "..........",
    ".####.....",
    "#....####.",
    "#........#",
    "##########",
    "#........#",
    "#........#",
    "#........#",
    "##########",
    "..........",
  ],
  next: [
    "..........",
    "##.....##.",
    "####...##.",
    "######.##.",
    "######.##.",
    "######.##.",
    "######.##.",
    "####...##.",
    "##.....##.",
    "..........",
  ],
  search: [
    "..####....",
    ".#....#...",
    "#......#..",
    "#......#..",
    "#......#..",
    "#......#..",
    ".#....#...",
    "..####.##.",
    ".......###",
    "........##",
  ],
  settings: [
    "....##....",
    ".##.##.##.",
    ".########.",
    "..##..##..",
    "###....###",
    "###....###",
    "..##..##..",
    ".########.",
    ".##.##.##.",
    "....##....",
  ],
  close: [
    "..........",
    ".##....##.",
    ".###..###.",
    "..######..",
    "...####...",
    "...####...",
    "..######..",
    ".###..###.",
    ".##....##.",
    "..........",
  ],
  back: [
    "..........",
    "....#.....",
    "...##.....",
    "..##......",
    ".#########",
    ".#########",
    "..##......",
    "...##.....",
    "....#.....",
    "..........",
  ],
};
export function icon(name: keyof typeof ICONS): SVGSVGElement {
  const svg = document.createElementNS("http://www.w3.org/2000/svg", "svg");
  svg.setAttribute("viewBox", "0 0 10 10");
  svg.setAttribute("class", "ic");
  svg.setAttribute("aria-hidden", "true");
  const path = document.createElementNS("http://www.w3.org/2000/svg", "path");
  path.setAttribute("d", ICONS[name].flatMap((row, y) => [...row.matchAll(/#+/g)].map((run) => `M${run.index} ${y}h${run[0].length}v1h-${run[0].length}z`)).join(""));
  svg.append(path);
  return svg;
}
export const $ = <T extends HTMLElement = HTMLElement>(id: string) => document.getElementById(id) as T;

export function picker(label: string, value: string, options: [string, string][], pick: (value: string) => void) {
  const select = el("select", { class: "pick", "aria-label": label });
  for (const [id, text] of options) select.append(el("option", { value: id }, text));
  select.value = value;
  select.addEventListener("change", () => pick(select.value));
  return el("span", { class: "pick-wrap" }, select);
}
export const toggle = (label: string, on: boolean, flip: (on: boolean) => void, bare = false) =>
  el(
    "label",
    { class: "switch" },
    !bare && label,
    el("input", {
      type: "checkbox",
      checked: on,
      "aria-label": bare ? label : undefined,
      onchange: (event: Event) => flip((event.target as HTMLInputElement).checked),
    }),
  );
