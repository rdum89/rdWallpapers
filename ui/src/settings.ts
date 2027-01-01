// The settings page.

import { invoke } from "@tauri-apps/api/core";
import { $, app, change, el, key, leftOut, monitors, NAME, say, toggle, type Json } from "./model";

type Look = { name: string; preset: string; style?: string; wall: string; frame: Json };

const LOOKS: Look[] = [
  { name: "Wood", preset: "picture_frame", style: "wood", wall: "#262038", frame: { border: "4px solid #7A4E2D", outline: "3px solid #FFF6FA", outlineOffset: "-7px" } },
  { name: "Black", preset: "picture_frame", style: "matte_black", wall: "#262038", frame: { border: "4px solid #1B1B1D", outline: "3px solid #FFF6FA", outlineOffset: "-7px" } },
  { name: "Gold", preset: "picture_frame", style: "brushed_gold", wall: "#262038", frame: { border: "4px solid #B8963E", outline: "3px solid #FFF6FA", outlineOffset: "-7px" } },
  { name: "Museum", preset: "picture_frame", style: "museum_mat", wall: "#262038", frame: { border: "8px solid #FFF6FA", outline: "2px solid #2A2420", width: "34px", height: "20px" } },
  { name: "Fine line", preset: "clean_matte", wall: "#1E1A2E", frame: { outline: "1px solid #FF7EB6", outlineOffset: "4px" } },
  { name: "Match edges", preset: "sampled_edge", wall: "#7b4a25", frame: {} },
  { name: "Plain", preset: "solid", wall: "#1E1A2E", frame: {} },
];
// A small evening scene, so the choices do not depend on the person's own pictures.
const SAMPLE = "linear-gradient(#e9a15b, #b4545a 52%, #2c3a57 53%, #1b2438)";

const presetSettings = (preset: string): Json => ((app.config.border_presets ??= {})[preset] ??= {});

function colour(label: string, preset: string, field: string, fallback: string) {
  const now = String(presetSettings(preset)[field] ?? "");
  const input = el("input", { type: "color", value: /^#[0-9a-f]{6}$/i.test(now) ? now : fallback });
  input.addEventListener("change", () => void change(() => (presetSettings(preset)[field] = input.value.toUpperCase())));
  return el("label", { class: "colour" }, label, input);
}

function slider(label: string, value: number, max: number, unit: string, put: (value: number) => void) {
  const show = el("output", {}, `${value}${unit}`);
  const input = el("input", { type: "range", min: 0, max, "aria-label": label });
  input.value = String(value);
  input.addEventListener("input", () => (show.textContent = `${input.value}${unit}`));
  input.addEventListener("change", () => void change(() => put(Number(input.value))));
  return el("span", { class: "slide" }, input, show);
}

const line = (title: string, note: string, control: HTMLElement) =>
  el("div", { class: "line" }, el("div", {}, title, !!note && el("p", {}, note)), control);

function frameOptions(preset: string): HTMLElement {
  if (preset === "sampled_edge") {
    return line("Darker", "How much darker the background is than the picture's edges.",
      slider("Darker", presetSettings(preset).darken_percent ?? 15, 100, "%", (value) => (presetSettings(preset).darken_percent = value)));
  }
  return el("div", { class: "line" }, "Colours", el("span", { class: "colours" },
    preset === "picture_frame" && colour("Mat", preset, "mat_color", "#FFF6FA"),
    preset === "clean_matte" && colour("Line", preset, "border_color", "#FF7EB6"),
    colour("Background", preset, "bg_color", preset === "picture_frame" ? "#262038" : "#1E1A2E")));
}

export async function changeFolder() {
  if (app.error) return;
  const folders: string[] = app.config.library_folders ?? [];
  try {
    const picked = await invoke<string | null>("pick_folder", { initial: folders[0] ?? null });
    if (!picked || (folders[0] && key(folders[0]) === key(picked))) return;
    const others = folders.slice(1).filter((folder) => key(folder) !== key(picked));
    if (await change(() => (app.config.library_folders = [picked, ...others]), { rescan: true })) say("Looking for pictures…");
  } catch (error) {
    say(String(error), { bad: true });
  }
}

let built = "";
export function renderSettings() {
  if ($("settings").hidden) return;
  const signature = JSON.stringify([app.config, app.error, leftOut(), monitors().length]);
  // Leave the page alone while nothing on it has changed: a control may be in use.
  if (signature === built) return;
  built = signature;
  const page = $("cards");
  const controls = () => [...page.querySelectorAll<HTMLButtonElement>("button, input")];
  const focused = controls().indexOf(document.activeElement as HTMLButtonElement);

  const { config } = app;
  const preset: string = config.default_border_preset ?? "picture_frame";
  const style: string = presetSettings("picture_frame").style ?? "wood";
  const chosen = (look: Look) => look.preset === preset && (!look.style || look.style === style);
  const gap = Number(config.bezel_offset_px ?? 0);
  const folders: string[] = config.library_folders ?? [];

  page.replaceChildren(
    el("section", {},
      line("Start with Windows", "Your wallpaper keeps changing after you restart the PC.",
        toggle("Start with Windows", !!config.start_with_windows, (on) => void change(() => (config.start_with_windows = on)), true)),
      line("Pictures folder", [folders.join("\n") || "None chosen yet", ...leftOut()].join("\n"),
        el("button", { class: "btn", onclick: () => void changeFolder() }, folders.length ? "Change folder" : "Choose folder")),
      monitors().length > 1 &&
        line("Gap between screens", "Hides the part of a wide picture that falls behind the edges of your screens.",
          slider("Gap between screens", gap, Math.max(300, gap), " px", (value) => (config.bezel_offset_px = value))),
    ),
    el("section", {},
      el("h2", {}, "Frame for small pictures"),
      el("p", {}, "A picture smaller than your screen keeps its real size and gets a frame."),
      el("div", { class: "looks", role: "radiogroup", "aria-label": "Frame for small pictures" },
        ...LOOKS.map((look) =>
          el("button", {
            role: "radio",
            "aria-checked": String(chosen(look)),
            tabindex: chosen(look) ? 0 : -1,
            onclick: () => {
              if (chosen(look)) return;
              void change(() => {
                config.default_border_preset = look.preset;
                if (look.style) presetSettings(look.preset).style = look.style;
              });
            },
          },
          el("span", { class: "sample", style: { background: look.wall } },
            el("span", { style: { background: SAMPLE, ...look.frame } })),
          look.name)),
      ),
      frameOptions(preset),
    ),
    ...(app.version ? [el("p", { class: "version" }, `${NAME} ${app.version}`)] : []),
  );
  if (app.error) for (const control of controls()) control.disabled = true;
  if (focused >= 0) controls()[focused]?.focus();
}

export function startSettings() {
  $("cards").addEventListener("keydown", (event) => {
    const step = { ArrowRight: 1, ArrowDown: 1, ArrowLeft: -1, ArrowUp: -1 }[event.key];
    if (!step || !(event.target as HTMLElement).matches('[role="radio"]')) return;
    // One Tab stop for the group; the arrow keys choose within it, as with ordinary radio buttons.
    event.preventDefault();
    const choices = () => [...$("cards").querySelectorAll<HTMLElement>('[role="radio"]')];
    const next = (choices().indexOf(event.target as HTMLElement) + step + LOOKS.length) % LOOKS.length;
    choices()[next].click();
    choices()[next].focus();
  });
}
