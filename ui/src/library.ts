// The wallpapers in the folder. Only the rows near the view exist, so thousands of pictures scroll smoothly.

import {
  $, app, el, fileName, isSpanning, itemAt, key, leftOut, monitors, overrideFor, thumbUrl, type Item,
} from "./model";

interface Hooks {
  choose(item: Item): void;
  menu(item: Item, x: number, y: number): void;
}

const GAP = 10;
let hooks: Hooks;
let search = "";
let list: Item[] = [];
let grid = { columns: 1, width: 0, height: 0 };
const tiles = new Map<string, HTMLButtonElement>();
let current = 0; // the picture Tab goes to; arrow keys move it

/** Every scan makes new items, so a tile looks its own up by path. */
function makeTile(path: string): HTMLButtonElement {
  const run = (use: (item: Item) => void) => {
    const item = itemAt(path);
    if (item) use(item);
  };
  const tile: HTMLButtonElement = el("button", {
    class: "tile",
    onclick: () => run(hooks.choose),
    oncontextmenu: (event: MouseEvent) => {
      event.preventDefault();
      event.stopPropagation();
      const box = tile.getBoundingClientRect();
      // The menu key has no pointer position.
      const [x, y] = event.button === 2 ? [event.clientX, event.clientY] : [box.left + 20, box.top + 20];
      run((item) => hooks.menu(item, x, y));
    },
  });
  return tile;
}

function tagsFor(item: Item): string[] {
  const screens = monitors();
  const on = screens.flatMap((monitor, index) =>
    monitor.picture && key(monitor.picture) === key(item.path) ? [index + 1] : []);
  const tags: string[] = [];
  if (on.length && screens.length === 1) tags.push("On screen");
  else if (on.length > 1 && on.length === screens.length) tags.push(isSpanning(item) ? "Across screens" : "All screens");
  else tags.push(...on.map((number) => `Screen ${number}`));
  if (item.animated) tags.push(Math.min(item.width, item.height) >= 2160 ? "Moving, 4K" : "Moving");
  if (overrideFor(item.path).excluded) tags.push("Left out");
  return tags;
}

function dress(tile: HTMLButtonElement, item: Item, index: number) {
  Object.assign(tile.style, {
    left: `${(index % grid.columns) * (grid.width + GAP)}px`,
    top: `${Math.floor(index / grid.columns) * (grid.height + GAP)}px`,
    width: `${grid.width}px`,
    height: `${grid.height}px`,
  });
  const url = thumbUrl(item.path);
  let image = tile.querySelector("img");
  if (url && image?.getAttribute("src") !== url) {
    image?.remove();
    image = el("img", { src: url, alt: "", draggable: "false", decoding: "async" });
    tile.prepend(image);
  }
  const tags = tagsFor(item);
  if ((tile.dataset.tags ?? "") !== tags.join()) {
    tile.dataset.tags = tags.join();
    tile.querySelector(".tags")?.remove();
    if (tags.length) tile.append(el("span", { class: "tags" }, ...tags.map((tag) => el("span", {}, tag))));
  }
  const chosen = itemAt(app.chosen) === item;
  tile.title = `${fileName(item.path)}\n${item.width} × ${item.height}`;
  // The middle of a very wide picture can be empty, so show all of it.
  tile.classList.toggle("wide", item.width / Math.max(1, item.height) >= 2.2);
  tile.classList.toggle("out", !!overrideFor(item.path).excluded);
  tile.classList.toggle("chosen", chosen);
  tile.setAttribute("aria-pressed", String(chosen));
  tile.setAttribute("aria-label", [fileName(item.path), ...tags].join(", "));
  tile.tabIndex = index === current ? 0 : -1;
  tile.dataset.index = String(index);
}

/** Keeps only the pictures near the view in the page. */
export function syncTiles() {
  const scroller = $("scroller");
  const step = grid.height + GAP;
  const from = Math.max(0, Math.floor((scroller.scrollTop - 400) / step) * grid.columns);
  const to = Math.ceil((scroller.scrollTop + scroller.clientHeight + 400) / step) * grid.columns;
  const wanted = new Set<string>();
  const show = (index: number) => {
    const item = list[index];
    if (!item) return;
    const id = key(item.path);
    if (wanted.has(id)) return;
    wanted.add(id);
    let tile = tiles.get(id);
    if (!tile) {
      tile = makeTile(item.path);
      tiles.set(id, tile);
      $("tiles").append(tile);
    }
    dress(tile, item, index);
  };
  show(current);
  for (let index = from; index < Math.min(to, list.length); index++) show(index);
  for (const [id, tile] of tiles) {
    if (wanted.has(id)) continue;
    tile.remove();
    tiles.delete(id);
  }
}

export function renderLibrary() {
  list = search ? app.library.filter((item) => fileName(item.path).toLowerCase().includes(search)) : app.library;
  const width = $("tiles").clientWidth;
  const columns = Math.max(2, Math.floor((width + GAP) / (width > 1500 ? 230 : 180)));
  const across = (width - GAP * (columns - 1)) / columns;
  grid = { columns, width: across, height: Math.round(across * 0.63) };
  current = Math.min(current, Math.max(0, list.length - 1));
  $("tiles").style.height = `${Math.ceil(list.length / columns) * (grid.height + GAP)}px`;
  const total = app.library.length;
  $("count").textContent = !total ? "" : list.length === total ? String(total) : `${list.length} of ${total}`;

  const missing = leftOut();
  const empty = $("empty");
  let text = missing.join(" ");
  if (!list.length) {
    text = total
      ? "No wallpaper has that in its name."
      : !(app.config.library_folders ?? []).length
        ? "Choose a folder of pictures to start."
        : app.status?.scanning
          ? "Looking for pictures…"
          : [app.running && "There are no pictures in this folder.", ...missing].filter(Boolean).join(" ");
  }
  empty.hidden = !text;
  empty.classList.toggle("note", list.length > 0);
  if (empty.textContent !== text) empty.textContent = text;
  syncTiles();
}

function step(event: KeyboardEvent) {
  if (!(event.target as HTMLElement).classList.contains("tile")) return;
  const by: Record<string, number> = {
    ArrowRight: 1, ArrowLeft: -1, ArrowDown: grid.columns, ArrowUp: -grid.columns, Home: -current, End: list.length - 1 - current,
  };
  if (!(event.key in by)) return;
  event.preventDefault();
  const next = current + by[event.key];
  if (next < 0 || next >= list.length) return;
  current = next;
  syncTiles();
  const tile = tiles.get(key(list[current].path));
  tile?.focus({ preventScroll: true });
  tile?.scrollIntoView({ block: "nearest" });
}

export function startLibrary(with_: Hooks) {
  hooks = with_;
  let waiting = 0;
  $<HTMLInputElement>("search").addEventListener("input", (event) => {
    window.clearTimeout(waiting);
    waiting = window.setTimeout(() => {
      search = (event.target as HTMLInputElement).value.trim().toLowerCase();
      current = 0;
      $("scroller").scrollTop = 0;
      renderLibrary();
    }, 100);
  });
  let frame = 0;
  $("scroller").addEventListener("scroll", () => {
    frame ||= requestAnimationFrame(() => {
      frame = 0;
      syncTiles();
    });
  }, { passive: true });
  $("tiles").addEventListener("keydown", step);
  $("tiles").addEventListener("focusin", (event) => {
    const index = Number((event.target as HTMLElement).dataset.index);
    if (Number.isInteger(index)) current = index;
  });
}

/** Moves the keyboard to a picture in the list. */
export function focusPicture(path: string) {
  tiles.get(key(path))?.focus({ preventScroll: true });
}
