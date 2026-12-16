// gui.js: loaded first in the miner's dashboard page when it runs inside the
// dgbminergpu app (build.rs injects it). In a plain browser it does nothing.
//  1. The page's fetch("/1/...") goes through the app, which talks to the
//     miner on loopback and adds the API token, so the controls just work.
//  2. Adds a bar with Start/Stop and the Settings and Log panels.
(() => {
"use strict";
const T = window.__TAURI__;
if (!T || !T.core) return;
const invoke = T.core.invoke;

const nativeFetch = window.fetch.bind(window);
window.fetch = async (input, init) => {
  init = init || {};
  const url = typeof input === "string" ? input : input.url;
  if (!url.startsWith("/1/")) return nativeFetch(input, init);
  const [status, body] = await invoke("api", {
    method: (init.method || "GET").toUpperCase(), path: url,
    body: typeof init.body === "string" ? init.body : null });
  return new Response(body, { status, headers: { "Content-Type": "application/json" } });
};

const CSS = `
.row:has(#token) { display: none; }
#gui .bar { display: flex; flex-wrap: wrap; gap: 8px 12px; align-items: center; }
#gui .bar .grow { flex: 1 1 240px; min-width: 0; }
#gui .bar .sub { color: var(--text-secondary); margin-left: 6px; overflow-wrap: anywhere; }
#gui .bar .status { white-space: normal; }
#gui button.start { font-weight: 600; }
#gui button[aria-pressed="true"] { border-color: var(--series-1); }
#gui .panel { margin-top: 14px; padding-top: 14px; border-top: 1px solid var(--grid); }
#gui .form { display: grid; grid-template-columns: max-content minmax(0, 1fr); gap: 8px 14px;
             align-items: center; max-width: 780px; }
#gui .form > label { color: var(--text-secondary); }
#gui .hint { grid-column: 2; margin-top: -4px; font-size: 12px; color: var(--text-secondary); overflow-wrap: anywhere; }
#gui .hint.err { color: var(--critical); }
#gui select { font: inherit; padding: 5px 8px; border-radius: 6px; border: 1px solid var(--axis);
              background: var(--surface-1); color: var(--text-primary); justify-self: start; }
#gui input[type=number] { justify-self: start; width: 110px; }
#gui .checks { grid-column: 2; display: flex; flex-wrap: wrap; gap: 6px 20px; }
#gui .checks label { display: inline-flex; gap: 6px; align-items: center; }
#gui .actions { grid-column: 2; display: flex; flex-wrap: wrap; gap: 8px; align-items: center; }
#gui .err { color: var(--critical); } #gui .ok { color: var(--good-text); }
#gui pre.log { margin: 0; height: 340px; overflow: auto; background: var(--page); border: 1px solid var(--grid);
               border-radius: 6px; padding: 8px 10px; font: 12px/1.45 ui-monospace, Consolas, monospace;
               white-space: pre-wrap; overflow-wrap: anywhere; }
#gui [hidden] { display: none !important; }
@media (max-width: 600px) {
  #gui .form { grid-template-columns: 1fr; }
  #gui .hint, #gui .checks, #gui .actions { grid-column: 1; }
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

// Settings form: [key, label, hint, kind]
const FIELDS = [
  ["algo", "Algorithm", null, "select"],
  ["address", "Wallet", "Your DigiByte address. Add .name to name this rig, e.g. dgb1q….rig1", "text"],
  ["pools", "Pool", "Filled in with the DigiHash pool (digihash.digibyte.io) for the chosen algorithm. DigiHash keeps a 10% pool fee (odo 9.5%); this miner takes no fee. Or your own host:port or stratum+ssl://host:port; backups after commas.", "text"],
  ["password", "Pool password", "Usually leave empty (sends x).", "text"],
  ["devices", "GPUs", "Empty = all GPUs. Or device numbers, e.g. 0,2", "text"],
  ["intensity", "Intensity", "Empty = auto (recommended). Or N, or one N per GPU.", "text"],
  ["api_port", "API port", "Local port for the dashboard; change it to run two miners.", "number"],
  ["extra_args", "Extra options", "Passed to the miner as is, e.g. --testnet", "text"],
  ["miner_path", "Miner program", null, "text"],
];

let state = null, form = {}, logSeq = 0, lastRunning = false, minerHint = null;
const $g = {};

function build() {
  document.head.append(el("style", { text: CSS }));
  const wrap = document.querySelector(".wrap");
  if (!wrap) return false;

  $g.status = el("div", { class: "grow", role: "status" });
  $g.start = el("button", { class: "start", type: "button", text: "Start", onclick: () => run("start") });
  $g.stop = el("button", { type: "button", text: "Stop", onclick: () => run("stop") });
  $g.setBtn = el("button", { type: "button", text: "Settings", "aria-pressed": "false", "aria-controls": "guiSettings",
                             onclick: () => toggle("settings") });
  $g.logBtn = el("button", { type: "button", text: "Log", "aria-pressed": "false", "aria-controls": "guiLog",
                             onclick: () => toggle("log") });

  const grid = el("form", { class: "form", autocomplete: "off", onsubmit: e => { e.preventDefault(); save(true); } });
  for (const [key, label, hint, kind] of FIELDS) {
    const id = "gui_" + key;
    let input;
    if (kind === "select") input = el("select", { id });
    else input = el("input", { id, type: kind, spellcheck: "false",
                               ...(kind === "number" ? { min: "1024", max: "65535" } : {}) });
    form[key] = input;
    grid.append(el("label", { for: id, text: label }), input);
    if (key === "miner_path") { minerHint = el("div", { class: "hint" }); grid.append(minerHint); }
    else if (hint) grid.append(el("div", { class: "hint", text: hint }));
  }
  form.autostart = el("input", { type: "checkbox", id: "gui_autostart" });
  form.restart = el("input", { type: "checkbox", id: "gui_restart" });
  grid.append(el("span"), el("div", { class: "checks" },
    el("label", {}, form.autostart, "Start mining when the app opens"),
    el("label", {}, form.restart, "Restart the miner if it stops")));
  $g.saveRun = el("button", { type: "submit", class: "start", text: "Save and start" });
  $g.formMsg = el("span", { role: "status" });
  grid.append(el("span"), el("div", { class: "actions" },
    $g.saveRun, el("button", { type: "button", text: "Save", onclick: () => save(false) }), $g.formMsg));
  $g.file = el("div", { class: "hint" });
  grid.append($g.file);
  $g.settings = el("div", { class: "panel", id: "guiSettings", hidden: true }, el("h2", { text: "Settings" }), grid);

  $g.log = el("pre", { class: "log", tabindex: "0", "aria-label": "Miner log" });
  $g.logPanel = el("div", { class: "panel", id: "guiLog", hidden: true },
    el("div", { class: "bar" }, el("h2", { class: "grow", text: "Log", style: "margin:0" }),
      el("button", { type: "button", text: "Copy", onclick: () => navigator.clipboard.writeText($g.log.textContent) }),
      el("button", { type: "button", text: "Clear", onclick: () => { $g.log.textContent = ""; } })),
    el("div", { style: "height:10px" }), $g.log);

  const card = el("section", { class: "card", id: "gui", "aria-label": "Miner control" },
    el("div", { class: "bar" }, $g.status, $g.start, $g.stop, $g.setBtn, $g.logBtn), $g.settings, $g.logPanel);
  const header = wrap.querySelector("header");
  if (header) header.after(card); else wrap.prepend(card);
  return true;
}

function toggle(which, force) {
  const panel = which === "settings" ? $g.settings : $g.logPanel;
  const btn = which === "settings" ? $g.setBtn : $g.logBtn;
  const show = force ?? panel.hidden;
  panel.hidden = !show;
  btn.setAttribute("aria-pressed", String(show));
  if (show && which === "settings") fillForm();
  if (show && which === "log") { logSeq = 0; $g.log.textContent = ""; pollLog(); }
}

function fillForm() {
  if (!state) return;
  const s = state.settings;
  form.algo.replaceChildren(...state.algos.map(a => el("option", { value: a, text: a })));
  for (const [key] of FIELDS) form[key].value = s[key] ?? "";
  form.algo.onchange = onAlgoChange;
  form.autostart.checked = !!s.autostart;
  form.restart.checked = !!s.restart;
  $g.file.textContent = "Saved in " + state.settings_file;
  $g.formMsg.textContent = "";
}

// Picking another algorithm moves a default (DigiHash) pool to that
// algorithm's port; a pool the user typed is left alone.
function onAlgoChange() {
  const defs = Object.fromEntries((state && state.default_pools) || []);
  const cur = form.pools.value.trim();
  if (!cur || Object.values(defs).includes(cur)) form.pools.value = defs[form.algo.value] || cur;
}

function readForm() {
  const s = {};
  for (const [key, , , kind] of FIELDS) s[key] = kind === "number" ? Number(form[key].value) || 0 : form[key].value.trim();
  s.autostart = form.autostart.checked;
  s.restart = form.restart.checked;
  return s;
}

function formMsg(text, ok) { $g.formMsg.textContent = text; $g.formMsg.className = ok ? "ok" : "err"; }

async function save(andRun) {
  try {
    await invoke("save_settings", { settings: readForm() });
    if (andRun) {
      if (state && state.status.state !== "stopped") await invoke("stop");
      await invoke("start");
      formMsg("Saved. Miner started.", true);
      toggle("settings", false);
    } else {
      formMsg(state && state.status.state === "running" ? "Saved. Restart the miner to use it." : "Saved.", true);
    }
  } catch (e) { formMsg(String(e), false); }
  poll();
}

async function run(cmd) {
  try { await invoke(cmd); } catch (e) {
    // most start failures are a missing setting
    toggle("settings", true);
    formMsg(String(e), false);
  }
  poll();
}

function renderStatus() {
  const st = state.status;
  const parts = [];
  let badge;
  if (st.state === "running") {
    badge = dot("good", "✓", "Miner running");
    parts.push("up " + fmtUp(st.uptime));
    if (st.restarts) parts.push(`restarted ${st.restarts}×`);
  } else if (st.state === "attached") {
    // a miner started from a command prompt: shown read-only, Stop ends it
    badge = dot("good", "✓", "Miner running (started outside the app)");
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
  $g.status.replaceChildren(badge, el("span", { class: "sub", text: parts.join(" · ") }));
  $g.start.disabled = st.state !== "stopped";
  $g.stop.disabled = st.state === "stopped";
  $g.saveRun.textContent = st.state === "stopped" ? "Save and start" : "Save and restart";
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
  if ($g.logPanel.hidden) return;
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
  await poll();
  const s = state && state.settings;
  if (s && (!s.address || !s.pools)) toggle("settings", true);
  setInterval(poll, 1000);
  setInterval(pollLog, 1000);
});
})();
