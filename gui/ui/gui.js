// gui.js: loaded first in the miner's dashboard page when it runs inside the
// DGBMiner GPU app (build.rs injects it). In a plain browser it does nothing.
//  1. The page's fetch("/1/...") goes through the app, which talks to the
//     miner on loopback and adds the API token, so the controls just work.
//  2. Turns the page into the app: one Start/Stop button in the top bar and
//     Dashboard / Settings / Log tabs. The algorithm is chosen in Settings
//     only; the top bar shows it and opens Settings when clicked.
(() => {
"use strict";
const T = window.__TAURI__;
if (!T || !T.core) return;
const invoke = T.core.invoke;
window.__dgbApp = true;   // the dashboard leaves the top-bar state to us

const nativeFetch = window.fetch.bind(window);
let plRefused = false;   // set from /1/summary: a card's power limit was not set
window.fetch = async (input, init) => {
  init = init || {};
  const url = typeof input === "string" ? input : input.url;
  if (!url.startsWith("/1/")) return nativeFetch(input, init);
  const [status, body] = await invoke("api", {
    method: (init.method || "GET").toUpperCase(), path: url,
    body: typeof init.body === "string" ? init.body : null });
  if (status === 200 && url.startsWith("/1/summary")) {
    // did the miner fail to set a card's power limit? (the admin banner)
    try { plRefused = (JSON.parse(body).gpus || []).some(g => g.power_limit_error); } catch (e) { /* keep */ }
  }
  return new Response(body, { status, headers: { "Content-Type": "application/json" } });
};

const CSS = `
#tokenRow, #poolSwitch { display: none !important; }
#algoBtn { font-weight: 600; border-radius: 999px; padding: 3px 12px; }
.view-pad { max-width: 860px; }
.banner { display: flex; flex-wrap: wrap; align-items: center; gap: 10px 16px; }
.banner .grow { flex: 1 1 240px; }
.form { display: grid; grid-template-columns: max-content minmax(0, 1fr); gap: 8px 14px; align-items: center; }
.form > label { color: var(--text-secondary); }
.form h3 { grid-column: 1 / -1; font-size: 13px; font-weight: 600; margin: 14px 0 0; padding-top: 12px;
           border-top: 1px solid var(--grid); }
.form h3:first-child { margin-top: 0; padding-top: 0; border-top: 0; }
.power { display: flex; align-items: center; gap: 12px; }
.power input { flex: 1; }
.power-out { min-width: 3.5em; font-variant-numeric: tabular-nums; }
.power label.inline { display: flex; align-items: center; gap: 6px; white-space: nowrap; }
.gpu-pick { grid-column: auto; }
.gpu-note { display: flex; align-items: center; gap: 8px; margin-top: 6px; }
.gpu-note .hint { margin: 0; }
.linkish { background: none; border: 0; padding: 0; color: var(--accent); cursor: pointer; text-decoration: underline; }
.adv-note { grid-column: 1 / -1; margin: 0 0 4px; }
dialog.dlg { max-width: 540px; border: 1px solid var(--border); border-radius: 10px; padding: 20px 22px;
             background: var(--surface-1); color: var(--text-primary); }
dialog.dlg::backdrop { background: rgba(0, 0, 0, .45); }
dialog.dlg h2 { font-size: 16px; margin: 0 0 10px; }
dialog.dlg p, dialog.dlg li { line-height: 1.45; }
dialog.dlg ul { padding-left: 20px; }
dialog.dlg .actions { display: flex; justify-content: flex-end; gap: 10px; margin-top: 16px; }
.hint.admin { display: flex; flex-wrap: wrap; align-items: center; gap: 6px 10px; }
.hint { grid-column: 2; margin-top: -4px; font-size: 12px; color: var(--text-secondary); overflow-wrap: anywhere; }
.hint.err, .hint .err { color: var(--critical); }
.form select { justify-self: start; }
.form input[type=number] { justify-self: start; width: 110px; }
.checks { grid-column: 2; display: flex; flex-wrap: wrap; gap: 6px 20px; }
.checks label { display: inline-flex; gap: 6px; align-items: center; }
.actions { grid-column: 2; display: flex; flex-wrap: wrap; gap: 8px; align-items: center; margin-top: 6px; }
.form details { grid-column: 1 / -1; }
.form details > .form { margin-top: 10px; }
#logCard { display: flex; flex-direction: column; height: calc(100vh - 150px); min-height: 240px; margin-bottom: 0; }
pre.log { margin: 0; flex: 1; overflow: auto; background: var(--page); border: 1px solid var(--grid);
          border-radius: 6px; padding: 8px 10px; font: 12px/1.45 ui-monospace, Consolas, monospace;
          white-space: pre-wrap; overflow-wrap: anywhere; }
@media (max-width: 600px) {
  .form { grid-template-columns: 1fr; }
  .hint, .checks, .actions { grid-column: 1; }
}`;

function el(tag, props, ...kids) {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(props || {})) {
    if (k === "text") e.textContent = v;
    else if (k === "class") e.className = v;
    else if (k.startsWith("on")) e.addEventListener(k.slice(2), v);
    else if (v === true) e.setAttribute(k, "");
    else if (v !== false && v != null) e.setAttribute(k, v);
  }
  for (const k of kids) if (k != null) e.append(k);
  return e;
}
function dot(kind, sym, label) {
  return el("span", { class: "status" }, el("span", { class: "dot " + kind, "aria-hidden": "true", text: sym }), el("span", { text: label }));
}
function fmtUp(s) {
  const d = Math.floor(s / 86400), h = Math.floor(s % 86400 / 3600), m = Math.floor(s % 3600 / 60);
  return d ? `${d}d ${h}h` : h ? `${h}h ${m}m` : m ? `${m}m` : `${s}s`;
}

// Settings form: [key, label, hint, kind, group]
const FIELDS = [
  ["algo", "Algorithm", null, "select", "Mining"],
  ["address", "Wallet", "Your DigiByte address. Add .name to name this rig, e.g. dgb1q….rig1", "text", "Mining"],
  ["pools", "Pool", "Filled in with the DigiHash pool (digihash.digibyte.io) for the chosen algorithm, and kept on that algorithm's port when you change it. DigiHash keeps a 10% pool fee (odo 9.5%); this miner takes no fee. Or your own host:port or stratum+ssl://host:port (left as typed); backups after commas.", "text", "Mining"],
  ["password", "Pool password", "Leave it as x unless your pool asks for something else.", "text", "Mining"],
  ["devices", "GPUs", "The cards that mine. All of them unless you untick some.", "gpus", "GPUs"],
  ["power_limit", "Power limit", "Less power, heat and fan noise for a little less hashrate; 85-90% is a good start. Windows lets only an administrator change it. The cards' own limits come back when the miner stops.", "power", "GPUs"],
  ["smooth_desktop", "Desktop", "The card that runs your monitor works in shorter bursts, so windows stay smooth while it mines. Costs a little hashrate on that card.", "check", "GPUs"],
  ["intensity", "Intensity", "Empty = auto (recommended). Or N (8-26), or one N per GPU. Too high can make the desktop lag or a card fail.", "text", "Advanced"],
  ["api_port", "API port", "Local port for the dashboard; change it to run two miners.", "number", "Advanced"],
  ["extra_args", "Extra options", "Passed to the miner as is, e.g. --testnet", "text", "Advanced"],
  ["miner_path", "Miner program", null, "text", "Advanced"],
];

let state = null, form = {}, logSeq = 0, lastRunning = false, minerHint = null, view = "dash";
let gpuInfo = null;   // miner --list-gpus: { driver, gpus: [{ device, name, sm, power_default_w, ... }] }
const sn = n => typeof shortName === "function" ? shortName(n) : n;
const $g = {};
const byId = id => document.getElementById(id);

function build() {
  document.head.append(el("style", { text: CSS }));
  const main = byId("main"), tabs = byId("tabs");
  if (!main || !tabs || !byId("view-dash")) return false;

  // top bar: the algorithm (click to change it in Settings), one main button.
  // The plain pill stays for a miner started outside the app.
  $g.algo = el("button", { id: "algoBtn", type: "button", title: "Algorithm: change it in Settings",
                           onclick: () => { show("settings"); form.algo.focus(); } });
  byId("algoSlot").append($g.algo);
  $g.main = el("button", { type: "button", class: "primary", text: "Start", onclick: mainAction });
  byId("actions").append($g.main);

  // tabs
  for (const [v, label] of [["dash", "Dashboard"], ["settings", "Settings"], ["log", "Log"]]) {
    $g["tab_" + v] = el("button", { type: "button", role: "tab", text: label, "aria-selected": "false",
                                     "aria-controls": "view-" + v, onclick: () => show(v) });
    tabs.append($g["tab_" + v]);
  }
  tabs.hidden = false;

  // dashboard: a banner when nothing is mining, one when the power limit
  // cannot be set
  $g.banner = el("section", { class: "card banner", hidden: true });
  $g.adminBanner = el("section", { class: "card banner", hidden: true });
  byId("view-dash").prepend($g.adminBanner, $g.banner);
  byId("poolActions").append(el("button", { type: "button", text: "Change pool", onclick: () => show("settings") }));

  // settings view
  const grid = el("form", { class: "form", autocomplete: "off", onsubmit: e => { e.preventDefault(); save(true); } });
  let group = null, adv = null;
  for (const [key, label, hint, kind, g] of FIELDS) {
    if (g !== group) {
      group = g;
      if (g === "Advanced") {
        adv = el("div", { class: "form" });
        adv.append(el("div", { class: "hint adv-note", text: "Change these only if you know why. \"Restore defaults\" below puts them back." }));
        grid.append(el("details", {}, el("summary", { text: "Advanced" }), adv));
      } else grid.append(el("h3", { text: g }));
    }
    const box = adv || grid;
    const id = "gui_" + key;
    const input = kind === "select" ? el("select", { id })
      : kind === "power" ? el("input", { id, type: "range", min: "50", max: "100", step: "1" })
      : kind === "check" ? el("input", { id, type: "checkbox" })
      : el("input", { id, type: kind === "gpus" ? "text" : kind, spellcheck: "false", ...(kind === "number" ? { min: "1024", max: "65535" } : {}) });
    form[key] = input;
    if (kind === "gpus") {
      // a tick box per card once the miner has listed them; the text box
      // (device numbers) is the fallback when it could not
      $g.gpuPick = el("div", { class: "checks gpu-pick", hidden: true });
      $g.gpuNote = el("div", { class: "gpu-note", hidden: true });
      box.append(el("label", { for: id, text: label }), el("div", {}, $g.gpuPick, input, $g.gpuNote));
    } else if (kind === "check") {
      box.append(el("label", { for: id, text: label }),
        el("div", { class: "checks" }, el("label", {}, input, "Keep the desktop smooth (recommended)")));
    } else if (kind === "power") {
      // Off, or 50-100% of each card's default: lower is rarely worth it
      $g.powerOn = el("input", { type: "checkbox", id: "gui_power_on", onchange: showPower });
      $g.powerOut = el("output", { for: id, class: "power-out" });
      $g.powerWatts = el("div", { class: "hint" });
      input.oninput = showPower;
      box.append(el("label", { for: id, text: label }),
        el("div", { class: "power" }, el("label", { class: "inline" }, $g.powerOn, "Limit"), input, $g.powerOut));
      box.append($g.powerWatts);
      // shown when a limit is chosen but the app is not running as administrator
      $g.powerAdmin = el("div", { class: "hint admin", hidden: true },
        el("span", { class: "err", text: "The app is not running as administrator, so the miner cannot set this limit. " }),
        adminButton());
    } else
      box.append(el("label", { for: id, text: label }), input);
    if (key === "miner_path") { minerHint = el("div", { class: "hint" }); box.append(minerHint); }
    else if (hint) {
      const h = el("div", { class: "hint", text: hint });
      if (kind === "gpus") $g.gpuHint = h;
      box.append(h);
    }
    if (kind === "power") box.append($g.powerAdmin);
    if (key === "smooth_desktop") {
      // app options sit with the GPU group, before Advanced
      form.autostart = el("input", { type: "checkbox", id: "gui_autostart" });
      form.restart = el("input", { type: "checkbox", id: "gui_restart" });
      grid.append(el("h3", { text: "App" }), el("span"), el("div", { class: "checks" },
        el("label", {}, form.autostart, "Start mining when the app opens"),
        el("label", {}, form.restart, "Restart the miner if it stops")));
    }
  }
  $g.saveRun = el("button", { type: "submit", class: "primary", text: "Save and start" });
  $g.formMsg = el("span", { role: "status" });
  $g.file = el("div", { class: "hint" });
  grid.append(el("span"), el("div", { class: "actions" },
    $g.saveRun, el("button", { type: "button", text: "Save", onclick: () => save(false) }),
    el("button", { type: "button", text: "Restore defaults", onclick: restoreDefaults }), $g.formMsg), $g.file);

  // dialogs: the driver note for older cards, and confirmations
  $g.dlg = el("dialog", { class: "dlg" });
  // inside .viz-root, which carries the theme (colours, font, dark mode)
  (document.querySelector(".viz-root") || document.body).append($g.dlg);
  $g.settings = el("div", { id: "view-settings", role: "tabpanel", hidden: true },
    el("section", { class: "card view-pad" }, grid));

  // log view
  $g.log = el("pre", { class: "log", tabindex: "0", "aria-label": "Miner log" });
  $g.logView = el("div", { id: "view-log", role: "tabpanel", hidden: true },
    el("section", { class: "card", id: "logCard" },
      el("div", { class: "cardhead" }, el("h2", { text: "Miner log" }),
        el("span", {},
          el("button", { type: "button", text: "Copy", onclick: () => navigator.clipboard.writeText($g.log.textContent) }), " ",
          el("button", { type: "button", text: "Clear", onclick: () => { $g.log.textContent = ""; } }))),
      $g.log));
  main.append($g.settings, $g.logView);

  // links to the pool site open in the browser, not in this window
  document.addEventListener("click", e => {
    const a = e.target.closest && e.target.closest("a.ext");
    if (!a) return;
    e.preventDefault();
    invoke("open_url", { url: a.href }).catch(() => {});
  });
  return true;
}

function show(v) {
  view = v;
  byId("view-dash").hidden = v !== "dash";
  $g.settings.hidden = v !== "settings";
  $g.logView.hidden = v !== "log";
  for (const t of ["dash", "settings", "log"]) $g["tab_" + t].setAttribute("aria-selected", String(t === v));
  if (v === "settings") fillForm();
  if (v === "log") { logSeq = 0; $g.log.textContent = ""; pollLog(); }
  if (v === "dash") window.dispatchEvent(new Event("resize"));   // the chart sizes itself to the visible width
}

function fillForm() {
  if (!state) return;
  const s = state.settings;
  form.algo.replaceChildren(...state.algos.map(a => el("option", { value: a, text: a })));
  for (const [key, , , kind] of FIELDS) {
    if (kind === "check") form[key].checked = !!s[key];
    else if (kind !== "power") form[key].value = s[key] ?? "";
  }
  $g.powerOn.checked = s.power_limit > 0;
  form.power_limit.value = s.power_limit > 0 ? Math.max(50, s.power_limit) : 90;
  renderGpuPick();
  form.algo.onchange = onAlgoChange;
  form.pools.onchange = onPoolChange;
  form.autostart.checked = !!s.autostart;
  form.restart.checked = !!s.restart;
  showPower();
  $g.file.textContent = "Saved in " + state.settings_file;
  $g.formMsg.textContent = "";
}

// Each DigiHash port serves one algorithm. Changing the algorithm moves any
// DigiHash pool (with or without a stratum+ scheme) to that algorithm's
// port; typing a DigiHash port picks its algorithm. Any other pool is left
// exactly as typed, and the algorithm stays as chosen. The app applies the
// same rule when saving.
const DH = /^(stratum\+[a-z]+:\/\/)?digihash\.digibyte\.io(?=$|[:/])/i;
function defaults() { return Object.fromEntries((state && state.default_pools) || []); }
function poolFor(algo, cur) {
  const def = defaults()[algo];
  const list = (cur || "").split(",").map(p => p.trim()).filter(Boolean);
  if (!def) return list.join(",");
  if (!list.length) return def;
  return list.map(p => { const m = p.match(DH); return m ? (m[1] || "") + def : p; })
             .filter((p, i, a) => a.indexOf(p) === i).join(",");
}
// Every DigiHash port, by algorithm (the default is one of them).
const DH_PORTS = { sha256d: [3008, 3032, 3256], scrypt: [3009, 3033, 3257],
                   skein: [3011, 3035, 3259], qubit: [3012, 3036, 3260], odo: [3013, 3037, 3261] };
function algoForPool(pool) {
  const first = (pool || "").split(",")[0].trim();
  if (!DH.test(first)) return null;
  const port = Number((first.replace(/^stratum\+[a-z]+:\/\//i, "").split(/[:/]/)[1]) || 0);
  const hit = Object.entries(DH_PORTS).find(([, ports]) => ports.includes(port));
  return hit ? hit[0] : null;
}
function onAlgoChange() { form.pools.value = poolFor(form.algo.value, form.pools.value); }
function onPoolChange() {
  const a = algoForPool(form.pools.value);
  if (a && a !== form.algo.value) { form.algo.value = a; formMsg("Algorithm set to " + a + " to match that DigiHash port.", true); }
  form.pools.value = poolFor(form.algo.value, form.pools.value);
}

// The GPUs the form has chosen (all listed ones when the box is empty).
function chosenGpus() {
  const all = (gpuInfo && gpuInfo.gpus) || [];
  const t = form.devices.value.trim();
  if (!t) return all;
  const ids = t.split(",").map(Number);
  return all.filter(g => ids.includes(g.device));
}

function showPower() {
  const on = $g.powerOn.checked, v = Number(form.power_limit.value) || 90;
  form.power_limit.disabled = !on;
  $g.powerOut.textContent = on ? v + "%" : "Off";
  // watts per card model, from the card's own default and minimum
  const seen = new Map();
  for (const g of chosenGpus())
    if (g.power_default_w > 0 && !seen.has(g.name)) {
      const w = Math.max(g.power_min_w > 0 ? g.power_min_w : 0, Math.round(g.power_default_w * v / 100));
      seen.set(g.name, on ? `about ${w} W per ${sn(g.name)} (default ${g.power_default_w} W)`
                          : `${sn(g.name)}: default ${g.power_default_w} W`);
    }
  $g.powerWatts.textContent = [...seen.values()].join(" · ") ||
    (on ? "Each card's limit becomes this share of its default." : "The cards keep their own limit.");
  $g.powerAdmin.hidden = !on || !state || state.elevated;
}

function renderGpuPick() {
  const list = (gpuInfo && gpuInfo.gpus) || [];
  const text = form.devices;
  if (!list.length) {
    $g.gpuPick.hidden = true; text.hidden = false;
    $g.gpuHint.textContent = "Empty = all GPUs. Or card numbers, e.g. 0,2";
    return;
  }
  $g.gpuPick.hidden = false; text.hidden = true;
  $g.gpuHint.textContent = "The cards that mine. All of them unless you untick some.";
  const t = text.value.trim(), ids = t ? t.split(",").map(Number) : null;
  $g.gpuPick.replaceChildren(...list.map(g => {
    const cb = el("input", { type: "checkbox", onchange: syncDevices });
    cb.checked = !ids || ids.includes(g.device);
    cb.dataset.dev = String(g.device);
    return el("label", {}, cb, `GPU ${g.device} · ${sn(g.name)}${g.display ? " (monitor)" : ""}`);
  }));
  const old = legacyGpus();
  $g.gpuNote.hidden = !old.length;
  if (old.length)
    $g.gpuNote.replaceChildren(el("span", { class: "hint", text: "Older card: stay on the NVIDIA 580 driver series. " }),
      el("button", { type: "button", class: "linkish", text: "Why?", onclick: () => driverNote(true) }));
}

function syncDevices() {
  const cbs = [...$g.gpuPick.querySelectorAll("input")];
  const on = cbs.filter(c => c.checked).map(c => c.dataset.dev);
  form.devices.value = on.length === cbs.length ? "" : on.join(",");
  if (!on.length) formMsg("Tick at least one GPU.", false);
  else $g.formMsg.textContent = "";
  showPower();
}

function noGpuTicked() {
  return !$g.gpuPick.hidden && ![...$g.gpuPick.querySelectorAll("input")].some(c => c.checked);
}

// --- dialogs ---
function dialog(title, body, buttons) {
  const d = $g.dlg;
  d.replaceChildren(el("h2", { text: title }), ...body,
    el("div", { class: "actions" }, ...buttons.map(([text, cls, fn]) =>
      el("button", { type: "button", class: cls || "", text, onclick: () => { d.close(); if (fn) fn(); } }))));
  d.showModal();
}

// GTX 900 / GTX 10 / Titan V (sm 5.x-7.0): NVIDIA's 580 series is their last driver.
function legacyGpus() { return ((gpuInfo && gpuInfo.gpus) || []).filter(g => g.sm > 0 && g.sm <= 70); }

function driverNote(force) {
  const old = legacyGpus();
  if (!old.length || !state || (state.settings.driver_note_seen && !force)) return;
  const names = [...new Set(old.map(g => sn(g.name)))].join(", ");
  const drv = (gpuInfo && gpuInfo.driver) || "", major = parseInt(drv, 10) || 0;
  const mine = !major ? "The app could not read your driver version."
    : major >= 580 ? `Your driver is ${drv}: good, keep it.`
    : `Your driver is ${drv}. Install the newest 580.xx driver from nvidia.com (Drivers, then choose your card); older drivers mine odo more slowly.`;
  dialog("About your NVIDIA driver", [
    el("p", { text: `NVIDIA's 580 driver series is the last one that supports ${names}. That is the same for every GTX 900 and GTX 10 card and the Titan V.` }),
    el("ul", {},
      el("li", { text: "Stay on a 580.xx driver. Drivers from 590 on no longer support this card: after such an update Windows no longer finds it for mining." }),
      el("li", { text: "If Windows Update or the NVIDIA app offers a newer driver, skip it." }),
      el("li", { text: mine }))
  ], [
    ["Don't show again", "", () => {
      const s = { ...state.settings, driver_note_seen: true };
      invoke("save_settings", { settings: s }).then(() => { state.settings.driver_note_seen = true; }).catch(() => {});
    }],
    ["OK", "primary", null],
  ]);
}

// Back to the defaults for everything but the wallet, pool and algorithm.
function restoreDefaults() {
  dialog("Restore defaults?", [
    el("p", { text: "GPUs, power limit, desktop and Advanced settings go back to their defaults. Your wallet, pool and algorithm stay as they are. Nothing is saved until you press Save." })
  ], [
    ["Cancel", "", null],
    ["Restore defaults", "primary", () => {
      form.devices.value = "";
      $g.powerOn.checked = false;
      form.power_limit.value = 90;
      form.smooth_desktop.checked = true;
      form.intensity.value = "";
      form.api_port.value = 4048;
      form.extra_args.value = "";
      form.miner_path.value = "";
      form.restart.checked = true;
      renderGpuPick();
      showPower();
      formMsg("Defaults restored. Press Save to keep them.", true);
    }],
  ]);
}

function adminButton() {
  return el("button", { type: "button", text: "Restart as administrator", onclick: restartAsAdmin });
}

async function restartAsAdmin() {
  // keep what is on the form (e.g. a power limit just chosen): the new copy
  // reads settings.json
  if (noGpuTicked()) { formMsg("Tick at least one GPU.", false); return; }
  try {
    await invoke("save_settings", { settings: readForm() });
    await invoke("restart_as_admin");
  } catch (e) { formMsg(String(e), false); poll(); }
}

function readForm() {
  const s = {};
  for (const [key, , , kind] of FIELDS)
    s[key] = kind === "check" ? form[key].checked
      : kind === "power" ? ($g.powerOn.checked ? Number(form[key].value) || 90 : 0)
      : kind === "number" ? Number(form[key].value) || 0
      : form[key].value.trim();
  s.driver_note_seen = !!(state && state.settings.driver_note_seen);
  s.autostart = form.autostart.checked;
  s.restart = form.restart.checked;
  return s;
}

function formMsg(text, ok) { $g.formMsg.textContent = text; $g.formMsg.className = ok ? "ok" : "err"; }
function live(st) { return st === "running" || st === "waiting"; }

// save_settings restarts a running miner itself when a setting it was
// started with changed (algorithm, GPUs, pool, ...).
async function restartWith(settings) {
  if (await invoke("save_settings", { settings }) === "restarted") return;
  if (live(state.status.state)) await invoke("stop");
  await invoke("start");
}

async function save(andRun) {
  if (noGpuTicked()) { formMsg("Tick at least one GPU.", false); return; }
  try {
    if (andRun) {
      await restartWith(readForm());
      formMsg("Saved. Miner started.", true);
      show("dash");
    } else {
      const r = await invoke("save_settings", { settings: readForm() });
      formMsg(r === "restarted" ? "Saved. Miner restarted with the new settings." : "Saved.", true);
    }
  } catch (e) { formMsg(String(e), false); }
  poll();
}

async function mainAction() {
  const st = state && state.status.state;
  try {
    if (st === "stopped") {
      const s = state.settings;
      if (!s.address || !s.pools) { show("settings"); formMsg("Enter your wallet address first.", false); return; }
      await invoke("start");
    } else await invoke("stop");
  } catch (e) {
    // most start failures are a missing setting
    show("settings");
    formMsg(String(e), false);
  }
  poll();
}

function renderStatus() {
  const st = state.status;
  const parts = [];
  let badge;
  if (st.state === "running") {
    badge = dot("good", "✓", "Mining");
    parts.push("up " + fmtUp(st.uptime));
    if (st.restarts) parts.push(`restarted ${st.restarts}×`);
  } else if (st.state === "attached") {
    // a miner started from a command prompt: shown read-only, Stop ends it
    badge = dot("good", "✓", "Mining (started outside the app)");
    parts.push(`pid ${st.pid ?? "?"}`);
    parts.push("pause and pool changes need a miner started here");
  } else if (st.state === "waiting") {
    badge = dot("critical", "✕", "Miner stopped");
    parts.push(`restarting in ${st.retry_in ?? 0} s`);
    if (st.last_exit) parts.push(st.last_exit);
  } else if (st.error) {
    badge = dot("critical", "✕", "Not running");
    parts.push(st.error);
  } else {
    badge = dot("warning", "‖", "Stopped");
    if (st.last_exit) parts.push("last run: " + st.last_exit);
  }
  byId("state").replaceChildren(badge, el("span", { class: "sub", text: parts.join(" · ") }));

  const stopped = st.state === "stopped";
  $g.main.textContent = stopped ? "Start" : "Stop";
  $g.main.className = stopped ? "primary" : "";
  $g.saveRun.textContent = stopped ? "Save and start" : "Save and restart";

  // algorithm: the saved one (click for Settings); for a miner started
  // elsewhere, the plain pill with what that miner reports
  const attached = st.state === "attached";
  $g.algo.textContent = state.settings.algo + " ▾";
  $g.algo.hidden = attached;
  byId("algo").hidden = !attached;

  // dashboard banner when nothing is mining
  if (stopped) {
    const s = state.settings;
    const need = !s.address;
    $g.banner.replaceChildren(
      el("div", { class: "grow" }, el("strong", { text: need ? "Set up your wallet to start mining" : "Mining is stopped" }),
        el("div", { class: "muted", text: need ? "Enter your DigiByte address in Settings; the pool is filled in for you."
                                               : `${s.algo} on ${s.pools.split(",")[0]}` })),
      need ? el("button", { type: "button", class: "primary", text: "Open settings", onclick: () => show("settings") })
           : el("button", { type: "button", class: "primary", text: "Start mining", onclick: mainAction }));
    $g.banner.hidden = false;
  } else $g.banner.hidden = true;

  // a power limit is chosen but this app cannot set it
  const pl = state.settings.power_limit;
  if (pl && plRefused && !state.elevated && !stopped && !attached) {
    $g.adminBanner.replaceChildren(
      el("div", { class: "grow" }, el("strong", { text: `Power limit ${pl}% is not applied` }),
        el("div", { class: "muted", text: "Windows lets only an administrator change a GPU's power limit, so the cards run at their current limit." })),
      adminButton());
    $g.adminBanner.hidden = false;
  } else $g.adminBanner.hidden = true;
  if ($g.powerAdmin) $g.powerAdmin.hidden = !$g.powerOn.checked || state.elevated;

  const m = st.miner;
  if (minerHint) {
    if (m.Ok) { minerHint.textContent = "Empty = use " + m.Ok; minerHint.className = "hint"; }
    else { minerHint.textContent = m.Err; minerHint.className = "hint err"; }
  }
}

async function poll() {
  try { state = await invoke("get_state"); } catch (e) { return; }
  renderStatus();
  const running = state.status.state === "running" || state.status.state === "attached";
  // controls turn on once the new miner answers /1/config
  if (running && !lastRunning && typeof window.refreshConfig === "function")
    [1500, 5000].forEach(t => setTimeout(() => window.refreshConfig(), t));
  lastRunning = running;
}

async function pollLog() {
  if (view !== "log") return;
  try {
    const r = await invoke("log_since", { seq: logSeq });
    logSeq = r.next;
    if (r.lines.length) {
      const pre = $g.log;
      const atEnd = pre.scrollTop + pre.clientHeight >= pre.scrollHeight - 4;
      pre.append(document.createTextNode(r.lines.join("\n") + "\n"));
      // keep the view bounded like the app's buffer
      if (pre.textContent.length > 600000) pre.textContent = pre.textContent.slice(-400000);
      if (atEnd) pre.scrollTop = pre.scrollHeight;
    }
  } catch (e) { /* app is shutting down */ }
}

document.addEventListener("DOMContentLoaded", async () => {
  if (!build()) return;
  show("dash");
  await poll();
  const s = state && state.settings;
  if (s && (!s.address || !s.pools)) show("settings");
  // the cards, driver and power ranges (a few seconds: the miner starts CUDA)
  invoke("gpu_info").then(v => {
    gpuInfo = v;
    renderGpuPick();
    showPower();
    driverNote(false);
  }).catch(() => {});
  setInterval(poll, 1000);
  setInterval(pollLog, 1000);
});
})();
