// SPDX-License-Identifier: GPL-3.0-or-later
// Bounce Encoder web panel. Plain JS, no framework; talks to the REST API (task 8) and the SSE
// status feed /api/live. Pure helpers (formatting, codec choices, hints) live in logic.js.
// Stereo Tool licence keys are write-only here: never shown, never pre-filled, never stored in the
// browser; the server answers only license_key_set / stereotool_default_key_set.
"use strict";

const L = window.EncoderLogic;
const $ = (sel, root = document) => root.querySelector(sel);
const $$ = (sel, root = document) => Array.from(root.querySelectorAll(sel));
const TABS = ["stations", "edit", "stats", "logs"];
const LIM = L.LIMITS;

const state = {
  config: null,       // last configuration from the server (API form, passwords "")
  codecs: null,       // /api/codecs
  live: null,         // last /api/live status document
  logo: null,         // URL of the panel logo file, when present
  source: null,       // EventSource of /api/live
  liveRetry: null,    // timer of the next /api/live reconnect
  reloadedFor: "",    // the /api/live station shape that last triggered a /api/config reload
  // the station editor
  editId: null,       // null (not opened yet), "new", or a station id
  saved: null,        // the station as saved (null for a new one)
  draft: null,        // the edited copy
  original: "",       // JSON of the draft when it was opened (dirty check)
  issues: { fields: {}, general: [] },
  issuesUsed: new Set(),
  saving: false,
  // Stereo Tool (Bounce Encoder 1.1)
  st: null,           // GET /api/stereotool: library, presets, limits (loaded only when Stereo Tool is shown)
  stLoad: null,       // the request under way
  stError: "",        // why the last GET /api/stereotool failed ("" = fine)
  aes67View: null,    // { id, update(liveStation) } of the AES67 output block in the editor
  procView: null,     // { id, update(liveStation) } of the processing block in the editor
  settingsKeyClear: false,  // "Usuń klucz" pressed in the settings dialog
  savePresetFor: null,      // the station id of the "Zapisz jako preset…" dialog
  retryUpload: null,  // a preset file whose upload met an expired session (offered again after the login)
  reopenPresets: false,     // the presets dialog was open when the session ended
  warned: new Set(),  // config warnings already shown (toasted again only when they change)
  importText: "",     // the configuration file chosen for an import (kept only while its dialog is open)
  importBusy: false,  // the import call is under way
  authSeq: 0,         // counts showAuth()/boot() calls: an answer that arrives after a newer call is dropped
};

// ---------------------------------------------------------------- helpers
// A 401: the login screen is already shown, the caller just stops (unsaved drafts stay).
class AuthRequired extends Error {}
window.addEventListener("unhandledrejection", (e) => { if (e.reason instanceof AuthRequired) e.preventDefault(); });

async function api(path, options = {}) {
  const res = await fetch(path, {
    credentials: "same-origin",
    headers: options.body ? { "Content-Type": "application/json" } : {},
    ...options,
  });
  let data = null;
  const text = await res.text();
  try { data = text ? JSON.parse(text) : null; } catch { data = text; }
  if (res.status === 401 && !path.startsWith("/api/login")) {
    showAuth();
    throw new AuthRequired("wymagane logowanie");
  }
  return { ok: res.ok, status: res.status, data };
}

function el(tag, props = {}, ...children) {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(props)) {
    if (v == null) continue;
    if (k === "class") e.className = v;
    else if (k === "dataset") Object.assign(e.dataset, v);
    else if (k.startsWith("on")) e.addEventListener(k.slice(2), v);
    else if (k in e) e[k] = v;
    else e.setAttribute(k, v);
  }
  for (const c of children) if (c != null && c !== false) e.append(c);
  return e;
}

function clone(o) { return JSON.parse(JSON.stringify(o)); }

function toast(message, kind = "ok") {
  const t = el("div", { class: `toast ${kind}` }, message);
  $("#toasts").append(t);
  setTimeout(() => t.remove(), kind === "err" ? 9000 : 5000);
}

function issuesText(r, fallback) {
  const list = r.data?.issues || [];
  return list.length ? list.map((x) => x.message).join(" · ") : (r.data?.error || fallback);
}

function meterValue(db) { return Math.max(0, Math.min(1, (db + 60) / 60)); }

// A stereo LED meter: two segmented bars, updated through data-meter="<key>" and the side (0, 1).
function meter(key) {
  return el("div", { class: "meter stereo", dataset: { meter: key } }, el("span"), el("span"));
}

// The dBFS scale under a meter (positions in common.css).
function meterScale() {
  return el("span", { class: "meter-scale wide", "aria-hidden": "true" }, el("i", {}, "−40"), el("i", {}, "−20"), el("i", {}, "−10"), el("i", {}, "0"));
}

// Each bar: the level (--v), the peak of the last HOLD_MS (--p) and clipping above -1 dBFS (.clip), both held.
const HOLD_MS = 1500;
function setMeter(box, peaks) {
  const spans = box.children;
  const now = performance.now();
  for (let side = 0; side < 2; ++side) {
    const db = peaks ? peaks[side] : -120;
    const bar = spans[side];
    const v = meterValue(db);
    if (!(bar._peak >= v) || now - bar._peakAt > HOLD_MS) { bar._peak = v; bar._peakAt = now; }
    if (db > -1) bar._clipAt = now;
    bar.style.setProperty("--v", v);
    bar.style.setProperty("--p", bar._peak);
    bar.classList.toggle("clip", now - (bar._clipAt ?? -Infinity) < HOLD_MS);
  }
  box.title = peaks ? `L ${L.fmtPeak(peaks[0])} dBFS · P ${L.fmtPeak(peaks[1])} dBFS` : "";
}

// A state: a mark and a text, updated through data-state="<key>". A stream on air (`tally`) shows
// the "NA ANTENIE" lamp and its bitrate.
function stateBox(key) {
  return el("span", { class: "state", dataset: key ? { state: key } : null }, el("span", { class: "dot" }), el("span", { class: "txt" }, "—"));
}

function setState(box, s, tally = false) {
  const onAir = tally && s.kind === "on" && s.kbps != null;
  const [mark, txt] = box.children;
  box.className = `state ${s.kind}`;
  box.title = s.title || s.text;  // the whole text, also when the row cuts it short
  mark.className = onAir ? "tally" : `dot ${s.kind}`;
  mark.textContent = onAir ? "NA ANTENIE" : "";
  txt.textContent = onAir ? L.fmtKbps(s.kbps) : s.text;
}

// An AES67 output as a state ({ kind, text }) for the dot and text of stateBox.
function aes67State(st) {
  const v = st?.aes67;
  if (!st?.enabled || !v) return { kind: "", text: "—" };
  const dot = L.aes67Dot(v);
  return { kind: dot === "ok" ? "on" : dot === "off" ? "" : dot, text: L.aes67StateLabel(v) };
}

function setPill(id, text, kind, title) {
  const p = $(id);
  p.classList.remove("ok", "warn", "err");
  if (kind) p.classList.add(kind);
  $("span", p).textContent = text;
  if (title) p.title = title;
}

function stationLabel(st, i) { return st.name || `Stacja ${i + 1}`; }

function streamTitle(s) {
  const label = L.codecLabel(state.codecs, s.codec);
  const info = L.codec(state.codecs, s.codec);
  return info?.lossless ? `${label} · ${L.fmtRate(s.sample_rate)}` : `${label} · ${s.bitrate_kbps} kb/s · ${L.fmtRate(s.sample_rate)}`;
}

function streamTarget(s) { return s.host ? `${s.host}:${s.port}${s.mount || ""}` : "serwer nie ustawiony"; }

// Asks before something that cannot be undone; resolves to true on the danger button.
function confirmDialog(title, text, okText = "Usuń") {
  const dlg = $("#dlg-confirm");
  $("#confirm-title").textContent = title;
  $("#confirm-text").textContent = text;
  $("#confirm-ok").textContent = okText;
  dlg.returnValue = "";
  dlg.showModal();
  return new Promise((resolve) => dlg.addEventListener("close", () => resolve(dlg.returnValue === "ok"), { once: true }));
}

// ---------------------------------------------------------------- brand / logo
function renderBrand() {
  const tpl = $("#brand-template");
  for (const slot of $$(".brand-slot")) {
    slot.replaceChildren(tpl.content.cloneNode(true));
    if (state.logo) {
      const brand = $(".brand", slot);
      brand.classList.add("has-logo");
      brand.prepend(el("img", { class: "brand-logo", src: state.logo, alt: "bounce" }));
    }
  }
}

// ---------------------------------------------------------------- auth
function stopLive() {
  clearTimeout(state.liveRetry);
  state.liveRetry = null;
  if (state.source) { state.source.close(); state.source = null; }
}

// Typed passwords do not stay in the page while it is logged out: the login and setup fields, the
// password dialog and the hidden editor's stream passwords (a draft kept for the next login
// refills its editor then, see boot()).
function clearPasswordFields() {
  for (const p of $$("input[type=password]")) p.value = "";
  // dialogs would cover the login screen; the presets dialog opens again after the login
  if ($("#dlg-presets").open) state.reopenPresets = true;
  for (const id of ["#dlg-password", "#dlg-settings", "#dlg-presets", "#dlg-save-preset", "#dlg-export", "#dlg-import"]) if ($(id).open) $(id).close();
}

// The public meter layout (GET /api/meters); null when the request fails (the login shows then).
async function fetchMeterLayout() {
  try {
    const res = await fetch("/api/meters", { credentials: "same-origin" });
    return res.ok ? await res.json() : null;
  } catch { return null; }
}

// Without a session: the meter wall when a password is set and meters are chosen (the login card then
// opens over it on request, or at once with card = true: an expired session), else the login or the
// first-run password screen.
async function showAuth({ card = true } = {}) {
  const seq = ++state.authSeq;
  stopLive();
  clearPasswordFields();
  state.config = null;  // boot() loads it again after the login
  state.live = null;
  $("#app").classList.add("hidden");
  let data, layout;
  try {
    [{ data }, layout] = await Promise.all([api("/api/auth-state"), fetchMeterLayout()]);
  } catch {
    // the state could not be read (server gone, an odd answer): the plain login as before 1.3
    if (seq !== state.authSeq) return;
    MeterWall.close();
    $("#login-form").classList.remove("hidden");
    $("#setup-form").classList.add("hidden");
    $("#setup-remote").classList.add("hidden");
    $("#auth").classList.remove("hidden", "over");
    $("#login-cancel").hidden = true;
    $("#login-password").focus();
    return;
  }
  if (seq !== state.authSeq) return;
  const screen = L.authScreen(data, layout);
  $("#login-form").classList.toggle("hidden", !data.password_set);
  $("#setup-form").classList.toggle("hidden", data.password_set || !data.local);
  $("#setup-remote").classList.toggle("hidden", data.password_set || data.local);
  $("#setup-remote-url").textContent = `http://127.0.0.1:${location.port || (location.protocol === "https:" ? 443 : 80)}`;
  if (screen === "meters") {
    MeterWall.open(layout);
    if (card) openLoginCard(); else closeLoginCard();
    return;
  }
  MeterWall.close();
  $("#auth").classList.remove("hidden", "over");
  $("#login-cancel").hidden = true;
  if (data.password_set) $("#login-password").focus();
  else if (data.local) $("#setup-password").focus();
}

// The login card over the meter wall: "Anuluj" and Escape give the meters back.
function openLoginCard() {
  $("#auth").classList.remove("hidden");
  $("#auth").classList.add("over");
  $("#meters").inert = true;  // the meters behind the card are out of the tab order
  $("#login-cancel").hidden = false;
  $("#login-password").focus();
}

// refocus: "Anuluj" and Escape return the focus to "Zaloguj". The wall showing itself (first load,
// logout) does not move focus there, so a kiosk screen shows no focus ring; Tab still reaches it.
function closeLoginCard(refocus) {
  $("#auth").classList.add("hidden");
  $("#auth").classList.remove("over");
  $("#meters").inert = false;
  $("#login-password").value = "";
  $("#login-error").textContent = "";
  if (refocus === true) $("#mw-login").focus();  // the focus goes back to the button that opened the card
}

$("#mw-login").addEventListener("click", openLoginCard);
$("#login-cancel").addEventListener("click", () => closeLoginCard(true));
document.addEventListener("keydown", (e) => {
  if (e.key === "Escape" && $("#auth").classList.contains("over")) closeLoginCard(true);
});
MeterWall.onEmpty = () => showAuth({ card: false });  // the last meter was switched off: the plain login

$("#login-form").addEventListener("submit", async (e) => {
  e.preventDefault();
  $("#login-error").textContent = "";
  const r = await api("/api/login", { method: "POST", body: JSON.stringify({ password: $("#login-password").value }) });
  if (!r.ok) { $("#login-error").textContent = r.data?.error || "Błąd logowania"; return; }
  $("#login-password").value = "";
  $("#auth").classList.remove("over");
  boot();
});

$("#setup-form").addEventListener("submit", async (e) => {
  e.preventDefault();
  $("#setup-error").textContent = "";
  const a = $("#setup-password").value, b = $("#setup-password2").value;
  if (a !== b) { $("#setup-error").textContent = "Hasła się różnią"; return; }
  const r = await api("/api/setup", { method: "POST", body: JSON.stringify({ password: a }) });
  if (!r.ok) { $("#setup-error").textContent = r.data?.error || "Błąd"; return; }
  $("#setup-password").value = $("#setup-password2").value = "";
  boot();
});

$("#logout").addEventListener("click", async () => {
  if (editorDirty() && !(await confirmDialog("Wylogować i odrzucić niezapisane zmiany?",
    `Zmiany w stacji „${state.draft.name || "nowa stacja"}” nie zostały zapisane.`, "Wyloguj"))) return;
  stopLive();
  state.editId = null;
  state.draft = null;
  await api("/api/logout", { method: "POST" }).catch(() => {});
  showAuth({ card: false });
});

$("#change-password").addEventListener("click", () => {
  for (const id of ["#pw-current", "#pw-new", "#pw-new2"]) $(id).value = "";
  $("#pw-error").textContent = "";
  $("#dlg-password").showModal();
});

// Enter in a dialog field submits its form (the save button); "Anuluj" only closes the dialog.
for (const b of $$("dialog [data-close]")) b.addEventListener("click", () => b.closest("dialog").close());

$("#password-form").addEventListener("submit", async (e) => {
  e.preventDefault();
  if ($("#pw-new").value !== $("#pw-new2").value) { $("#pw-error").textContent = "Hasła się różnią"; return; }
  const r = await api("/api/password", { method: "POST", body: JSON.stringify({ current: $("#pw-current").value, password: $("#pw-new").value }) });
  if (!r.ok) { $("#pw-error").textContent = r.data?.error || "Błąd"; return; }
  $("#dlg-password").close();
  toast("Hasło zmienione; inne otwarte panele trzeba zalogować ponownie");
  connectLive();  // the old feed ended with the old sessions
});

// ---------------------------------------------------------------- tabs
function parseHash() {
  const [tab, id] = (location.hash || "#stations").slice(1).split("/");
  return { tab: TABS.includes(tab) ? tab : "stations", id: id ? decodeURIComponent(id) : null };
}

async function showTab() {
  if (!state.config) return;  // not logged in yet
  const { tab, id } = parseHash();
  if (tab === "edit") {
    const want = id || state.editId || (state.config.stations[0]?.id ?? "new");
    if (want !== state.editId && !(await openEditor(want))) {
      history.replaceState(null, "", editHash(state.editId));  // stays on the unsaved draft
    }
  }
  for (const a of $$(".tabs a")) {
    a.classList.toggle("active", a.dataset.tab === tab);
    a.setAttribute("aria-selected", String(a.dataset.tab === tab));
  }
  for (const s of $$(".tab")) s.classList.toggle("hidden", s.id !== `tab-${tab}`);
  if (tab === "logs") loadLogs();
  updateSavebar();
  applyLive();
}
window.addEventListener("hashchange", showTab);

function editHash(id) { return id && id !== "new" ? `#edit/${encodeURIComponent(id)}` : "#edit/new"; }

// ---------------------------------------------------------------- configuration
async function loadConfig() {
  const r = await api("/api/config");
  if (!r.ok) return;
  state.config = r.data;
  renderStations();
  switch (L.editorReload(state.editId, editorDirty(), state.config.stations, state.saved)) {
    case "reopen": openEditor(state.editId, true); break;
    case "close":  // the station was deleted elsewhere
      state.editId = null;
      state.draft = null;
      if (parseHash().tab === "edit") location.hash = "#stations";
      break;
    default: break;  // unchanged, unsaved edits, or a new station: the editor stays as it is
  }
  renderEditPick();
}

// A change the server accepted: adopt its configuration and show its notices.
function adoptConfig(data) {
  state.config = data.config;
  for (const n of data.notices || []) toast(n, "warn");
  // config_warnings (saved anyway): toasted when new, not again on every later save
  const warnings = (data.warnings || []).map((w) => w.message);
  for (const m of warnings) if (!state.warned.has(m)) toast(m, "warn");
  state.warned = new Set(warnings);
  renderStations();
  renderEditPick();
}

// ---------------------------------------------------------------- station list
function renderStations() {
  const list = $("#station-list");
  const stations = state.config.stations;
  $("#station-count").textContent = `${stations.length} z ${LIM.stations}`;
  $("#add-station").disabled = stations.length >= LIM.stations;
  $("#add-station").title = stations.length >= LIM.stations ? `Najwyżej ${LIM.stations} stacji` : "";
  if (!stations.length) {
    list.replaceChildren(el("div", { class: "empty-state" },
      el("p", { class: "hint" }, "Brak stacji. Stacja odbiera do 3 wejść AES67, sumuje je i wysyła do 8 strumieni Icecast."),
      el("button", { type: "button", class: "primary", dataset: { icon: "plus" }, onclick: () => { location.hash = "#edit/new"; } }, "Dodaj pierwszą stację")));
    return;
  }
  list.replaceChildren(...stations.map((st, i) => stationCard(st, i)));
  applyLive();
}

// A station as a strip: its head (switch, name, state, sum meter) over one dense row per input and
// stream, grouped under a side legend.
function stationCard(st, i) {
  const toggle = el("input", { type: "checkbox", checked: st.enabled, "aria-label": `${stationLabel(st, i)}: włączona`,
    onchange: (e) => setStationEnabled(st.id, e.target.checked, e.target) });
  const group = (legend, rows, empty) => el("tbody", {},
    ...(rows.length ? rows : [el("tr", {}, el("td", { colSpan: 6, class: "empty" }, empty))])
      .map((row, k) => { if (k === 0) row.prepend(el("th", { class: "legend", scope: "rowgroup", rowSpan: Math.max(1, rows.length) }, legend)); return row; }));
  const inputs = st.inputs.map((inp, j) => {
    const info = L.sdpInfo(inp.sdp);
    const name = inp.name || info?.name || `Wejście ${j + 1}`;
    const addr = info?.address ? `${info.address}:${info.port}` : "brak SDP";
    const set = `gain ${L.fmtGain(inp.gain_db)} · opóźnienie ${L.fmtDelay(inp.delay_s)}`;
    return el("tr", { class: inp.enabled ? "" : "off" },
      el("td", { class: "c-num" }, L.pad2(j + 1)),
      el("td", { class: "c-name", title: name }, name),
      el("td", { class: "c-addr", title: addr }, addr),
      el("td", { class: "c-set", title: set }, set),
      el("td", { class: "c-meter" }, meter(`in:${st.id}:${j}`)),
      el("td", { class: "c-state" }, stateBox(`in:${st.id}:${j}`)));
  });
  const streams = st.streams.map((s, k) => el("tr", { class: s.enabled ? "" : "off" },
    el("td", { class: "c-num" }, L.pad2(k + 1)),
    el("td", { class: "c-name", title: streamTitle(s) }, streamTitle(s)),
    el("td", { class: "c-addr", title: streamTarget(s) }, streamTarget(s)),
    el("td", { class: "c-set" }, `gain ${L.fmtGain(s.gain_db)}`),
    el("td", { class: "c-meter" }, meter(`str:${st.id}:${s.id}`)),
    el("td", { class: "c-state" }, stateBox(`str:${st.id}:${s.id}`))));
  // processing (only on a station that has it switched on): its preset, web port, CPU and state
  const ice = st.icecast_input;
  const icecast = ice?.enabled ? group("Icecast", [el("tr", {},
    el("td", { class: "c-num" }, ""),
    el("td", { class: "c-name" }, "Wejście Icecast"),
    el("td", { class: "c-addr", title: ice.url }, ice.url.replace(/^http:\/\//i, "")),
    el("td", { class: "c-set", title: `gain ${L.fmtGain(ice.gain_db)} · opóźnienie ${L.fmtDelay(ice.delay_s)}` }, `gain ${L.fmtGain(ice.gain_db)} · opóźnienie ${L.fmtDelay(ice.delay_s)}`),
    el("td", { class: "c-meter" }, meter(`ice:${st.id}`)),
    el("td", { class: "c-state" }, stateBox(`ice:${st.id}`)))], "") : null;
  const pr = st.processing;
  const processing = pr?.enabled ? group("Processing", [el("tr", {},
    el("td", { class: "c-num" }, ""),
    el("td", { class: "c-name", title: pr.preset || "" }, pr.preset || "brak presetu"),
    el("td", { class: "c-addr", dataset: { procaddr: st.id } }, "—"),
    el("td", { class: "c-set", dataset: { procset: st.id } }, ""),
    el("td", { class: "c-meter" }),
    el("td", { class: "c-state" }, stateBox(`proc:${st.id}`)))], "") : null;
  return el("article", { class: "station" + (st.enabled ? "" : " off") },
    el("div", { class: "station-head" },
      el("label", { class: "toggle", title: "Włącz lub wyłącz stację (od razu)" }, toggle),
      el("div", { class: "station-title" },
        el("h2", {}, stationLabel(st, i)),
        stateBox(`st:${st.id}`)),
      el("span", { class: "state source-badge", dataset: { srcbadge: st.id, primary: st.source?.primary || "aes67" }, title: "Źródło stacji" },
        el("span", { class: "txt" }, `Źródło: ${L.SOURCE_BADGES[st.source?.primary] || L.SOURCE_BADGES.aes67}`)),
      el("span", { class: "state warn backup-badge", dataset: { backup: st.id }, hidden: true },
        el("span", { class: "dot warn" }), el("span", { class: "txt" }, "ZAPAS")),
      st.aes67_output?.enabled ? el("span", { class: "state aes67-badge", dataset: { aes67badge: st.id }, title: "Wyjście AES67" },
        el("span", { class: "dot" }), el("span", { class: "txt" }, "Wyjście AES67")) : null,
      el("div", { class: "station-meter" }, meter(`st:${st.id}`), meterScale()),
      el("span", { class: "peak", dataset: { peak: st.id } }, ""),
      el("div", { class: "head-tools" },
        el("button", { type: "button", class: "ghost", dataset: { icon: "pencil" }, onclick: () => { location.hash = editHash(st.id); } }, "Edytuj"),
        el("button", { type: "button", class: "mini danger", dataset: { icon: "trash" }, onclick: () => deleteStation(st.id) }, "Usuń"))),
    el("div", { class: "table-wrap" }, el("table", { class: "lines" },
      el("colgroup", {}, ...["legend", "num", "name", "addr", "set", "meter", "state"].map((c) => el("col", { class: `k-${c}` }))),
      group(`Wejścia ${st.inputs.length}`, inputs, "Brak wejść: stacja nadaje ciszę."),
      icecast,
      processing,
      group(`Strumienie ${st.streams.length}`, streams, "Brak strumieni: dodaj je w edycji stacji."))));
}

// The station switch in the list: applied at once (the stored stream passwords stay, E7).
async function setStationEnabled(id, enabled, input) {
  const i = state.config.stations.findIndex((s) => s.id === id);
  if (i < 0) return;
  const st = state.config.stations[i];
  input.disabled = true;
  const body = L.stationBody({ ...st, enabled });
  let r;
  try {
    r = await api(`/api/stations/${encodeURIComponent(id)}`, { method: "PUT", body: JSON.stringify(body) });
  } finally {
    input.disabled = false;
  }
  if (!r.ok) {
    input.checked = !enabled;
    toast(issuesText(r, "Nie można zmienić stacji"), "err");
    return;
  }
  adoptConfig(r.data);
  toast(`Stacja „${stationLabel(st, i)}” ${enabled ? "włączona" : "wyłączona"}`);
  if (state.editId !== id) return;
  if (!editorDirty()) { openEditor(id, true); return; }
  // unsaved edits stay; the switch, already saved, applies to the draft and its saved copy too
  state.saved = { ...state.saved, enabled };
  const original = JSON.parse(state.original);
  original.enabled = enabled;
  state.original = JSON.stringify(original);
  state.draft.enabled = enabled;
  $("#edit-enabled").checked = enabled;
  updateSavebar();
}

async function deleteStation(id) {
  const i = state.config.stations.findIndex((s) => s.id === id);
  if (i < 0) return;
  const st = state.config.stations[i];
  const n = st.streams.length;
  const streams = n ? ` ${n} ${L.plural(n, "strumień", "strumienie", "strumieni")} ${L.plural(n, "rozłączy", "rozłączą", "rozłączy")} się z serwerami.` : "";
  const ok = await confirmDialog(`Usunąć stację „${stationLabel(st, i)}”?`,
    `Stacja zostanie usunięta od razu.${streams} Tego nie można cofnąć.`, "Usuń stację");
  if (!ok) return;
  const r = await api(`/api/stations/${encodeURIComponent(id)}`, { method: "DELETE" });
  if (!r.ok) { toast(issuesText(r, "Nie można usunąć stacji"), "err"); return; }
  adoptConfig(r.data);
  toast(`Usunięto stację „${stationLabel(st, i)}”`);
  if (state.editId === id) {
    state.editId = null;
    state.draft = null;
    if (parseHash().tab === "edit") location.hash = "#stations";
  }
  updateSavebar();
}

$("#add-station").addEventListener("click", () => { location.hash = "#edit/new"; });

// ---------------------------------------------------------------- station editor
function editorDirty() {
  if (!state.draft) return false;
  return L.draftJson(state.draft) !== state.original;  // a new station: dirty once something was typed
}

// Opens a station (or "new") in the editor. With unsaved changes it asks first; false = stayed.
async function openEditor(id, force = false) {
  if (!force && editorDirty() && id !== state.editId) {
    const ok = await confirmDialog("Odrzucić niezapisane zmiany?",
      `Zmiany w stacji „${state.draft.name || "nowa stacja"}” nie zostały zapisane.`, "Odrzuć zmiany");
    if (!ok) return false;
  }
  const saved = id === "new" ? null : state.config.stations.find((s) => s.id === id);
  if (id !== "new" && !saved) { toast(`Brak stacji „${id}”`, "err"); id = "new"; }
  state.editId = id;
  state.saved = saved ? clone(saved) : null;
  state.draft = saved ? clone(saved) : L.newStation();
  state.draft.inputs.forEach((inp, j) => { inp._k = j; inp.meter = !!inp.meter; });  // the saved input it was (live meters); meter is always sent
  state.draft.meter_output = !!state.draft.meter_output;
  L.withSourceObjects(state.draft);  // every 1.4 object is always sent (rule R4)
  state.draft.aes67_output ||= L.newAes67();
  state.original = L.draftJson(state.draft);
  state.issues = { fields: {}, general: [] };
  renderEditor();
  // fresh presets for the processing section; GET /api/stereotool loads the library only when
  // something already needs it (processing on, or loaded before)
  if (state.draft.processing.enabled || state.live?.stereotool?.checked) refreshStereoTool();
  return true;
}

function renderEditPick() {
  const pick = $("#edit-pick");
  const opts = state.config.stations.map((s, i) => el("option", { value: s.id }, stationLabel(s, i)));
  if (state.config.stations.length < LIM.stations) opts.push(el("option", { value: "new" }, "+ nowa stacja"));
  pick.replaceChildren(...opts);
  if (state.editId) pick.value = state.editId;
}

$("#edit-pick").addEventListener("change", (e) => { location.hash = editHash(e.target.value); });

function markDirty() { updateSavebar(); }

function updateSavebar() {
  const onEdit = parseHash().tab === "edit" && state.draft;
  const isNew = state.editId === "new";
  $("#savebar").classList.toggle("hidden", !onEdit || !editorDirty());
  $("#savebar-text").textContent = isNew ? "Nowa stacja nie jest jeszcze zapisana"
    : L.renameRestartsStreams(state.saved, state.draft)
      ? "Niezapisane zmiany. Nowa nazwa stacji połączy ponownie wszystkie jej strumienie (krótka przerwa w nadawaniu)"
      : "Niezapisane zmiany";
  $("#save").textContent = isNew ? "Dodaj stację" : "Zapisz stację";
  $("#save").disabled = state.saving;
}

// Validation issues (400) for one field, marked as shown.
function issue(rel) {
  const list = state.issues.fields[rel];
  if (!list) return [];
  state.issuesUsed.add(rel);
  return list;
}

function fieldError(rel) { return el("p", { class: "field-error", dataset: { err: rel } }, issue(rel).join(" · ")); }

function checkField(node, rel) {
  if (state.issues.fields[rel]) {
    node.classList.add("invalid");
    node.setAttribute("aria-invalid", "true");
  }
  return node;
}

// A number the panel cannot read is marked on its field (data-bad) and blocks the save, so a value
// different from the one shown is never sent. Typing a valid number clears the mark (and any
// server message about the old value).
function setClientError(input, message) {
  const err = input.closest("label")?.querySelector("[data-err]");
  if (message) {
    input.dataset.bad = message;
    input.classList.add("invalid");
    input.setAttribute("aria-invalid", "true");
    if (err) err.textContent = message;
  } else if (input.dataset.bad || input.classList.contains("invalid")) {
    delete input.dataset.bad;
    input.classList.remove("invalid");
    input.removeAttribute("aria-invalid");
    if (err) err.textContent = "";
  }
}

// A number field typed by hand: "2,5" and "2.5" both work (text field, decimal keyboard).
function numberField(value, { rel, label, integer = false, onvalue }) {
  const input = checkField(el("input", { type: "text", inputMode: integer ? "numeric" : "decimal", value: L.numberText(value), autocomplete: "off",
    spellcheck: false, "aria-label": label, dataset: { field: rel.split(".").pop() } }), rel);
  input.addEventListener("input", () => {
    const c = L.checkNumber(input.value, { integer });
    setClientError(input, c.ok ? "" : c.error);
    if (c.ok) onvalue(c.value);
  });
  return input;
}

function renderEditor() {
  const d = state.draft;
  const isNew = state.editId === "new";
  state.issuesUsed = new Set();
  $("#edit-title").textContent = isNew ? "Nowa stacja" : `Edycja: ${d.name || state.editId}`;
  $("#edit-delete").hidden = isNew;
  renderEditPick();
  $("#edit-name").value = d.name;
  $("#edit-name").classList.toggle("invalid", !!state.issues.fields.name);
  if (state.issues.fields.name) $("#edit-name").setAttribute("aria-invalid", "true"); else $("#edit-name").removeAttribute("aria-invalid");
  $("#edit-name-error").textContent = issue("name").join(" · ");
  $("#edit-enabled").checked = d.enabled;
  $("#edit-meter-output").checked = !!d.meter_output;
  $("#input-count").textContent = `${d.inputs.length} z ${LIM.inputs}`;
  $("#stream-count").textContent = `${d.streams.length} z ${LIM.streams}`;
  $("#add-input").disabled = d.inputs.length >= LIM.inputs;
  $("#add-stream").disabled = d.streams.length >= LIM.streams;
  $("#inputs-error").textContent = issue("inputs").join(" · ");
  $("#streams-error").textContent = issue("streams").join(" · ");
  $("#edit-inputs").replaceChildren(...d.inputs.map((_, j) => inputBlock(j)));
  if (!d.inputs.length) $("#edit-inputs").append(el("p", { class: "hint" }, "Bez wejść stacja nadaje ciszę."));
  $("#edit-streams").replaceChildren(...d.streams.map((_, k) => streamBlock(k)));
  if (!d.streams.length) $("#edit-streams").append(el("p", { class: "hint" }, "Brak strumieni. „Dodaj strumień” ustawia kodek, bitrate i serwer Icecast."));
  $("#edit-icecast").replaceChildren(icecastBlock());
  $("#edit-source").replaceChildren(sourceBlock());
  $("#edit-processing").replaceChildren(processingBlock());
  $("#edit-aes67").replaceChildren(aes67Block());
  renderEquivalents();
  renderGeneralIssues();
  updateSavebar();
  applyLive();
}

// Issues the editor has no field for (or for another station) go into one list at the top.
function renderGeneralIssues() {
  const rest = Object.entries(state.issues.fields).filter(([rel]) => !state.issuesUsed.has(rel)).flatMap(([, m]) => m);
  const all = [...state.issues.general, ...rest];
  const box = $("#edit-general");
  box.replaceChildren(...all.map((m) => el("li", {}, m)));
  box.hidden = !all.length;
}

$("#edit-name").addEventListener("input", (e) => { state.draft.name = e.target.value; markDirty(); });
$("#edit-enabled").addEventListener("change", (e) => { state.draft.enabled = e.target.checked; markDirty(); });
$("#edit-meter-output").addEventListener("change", (e) => { state.draft.meter_output = e.target.checked; markDirty(); });

$("#add-input").addEventListener("click", () => {
  if (state.draft.inputs.length >= LIM.inputs) return;
  state.draft.inputs.push(L.newInput(state.draft));
  renderEditor();
  markDirty();
  $(`#edit-inputs .block:last-child textarea`)?.focus();
});

$("#add-stream").addEventListener("click", () => {
  if (state.draft.streams.length >= LIM.streams) return;
  state.draft.streams.push(L.newStream(state.codecs));
  renderEditor();
  markDirty();
  $(`#edit-streams .block:last-child [data-field=host]`)?.focus();
});

$("#edit-delete").addEventListener("click", () => { if (state.editId && state.editId !== "new") deleteStation(state.editId); });

// A gain or delay: a slider and a number field that follow each other.
function rangeField(value, { min, max, step, unit, label, rel, onvalue }) {
  const range = el("input", { type: "range", min, max, step, value: Math.min(max, Math.max(min, value)), "aria-label": `${label} (suwak)` });
  const num = numberField(value, { rel, label, onvalue: (v) => { range.value = Math.min(max, Math.max(min, v)); onvalue(v); } });
  range.addEventListener("input", () => {
    num.value = L.numberText(range.value);
    setClientError(num, "");
    onvalue(Number(range.value));
  });
  return el("span", { class: "range-row" }, range, num, el("span", { class: "unit" }, unit));
}

function inputBlock(j) {
  const inp = state.draft.inputs[j];
  const p = `inputs[${j}]`;
  const set = (key, value) => { inp[key] = value; markDirty(); };
  const live = inp._k != null && state.saved ? `in:${state.saved.id}:${inp._k}` : null;
  const info = L.sdpInfo(inp.sdp);
  const infoLine = el("span", { class: "hint sdp-info" }, info ? L.sdpSummary(info) : "brak SDP");
  const name = checkField(el("input", { type: "text", value: inp.name, maxLength: 64, placeholder: info?.name ? `z SDP: ${info.name}` : "nazwa (domyślnie z SDP)",
    "aria-label": `Nazwa wejścia ${j + 1}`, dataset: { field: "name" }, oninput: (e) => { set("name", e.target.value); updateProcLabels(); } }), `${p}.name`);
  const sdp = checkField(el("textarea", { rows: 7, spellcheck: false, value: inp.sdp, placeholder: "v=0\no=- … IN IP4 …\ns=…\nc=IN IP4 239.69.…/32\nm=audio 5004 RTP/AVP 98\na=rtpmap:98 L24/48000/2",
    "aria-label": `SDP wejścia ${j + 1}`, dataset: { field: "sdp" } }), `${p}.sdp`);
  const updateSdp = () => {
    const i2 = L.sdpInfo(inp.sdp);
    infoLine.textContent = i2 ? L.sdpSummary(i2) : "brak SDP";
    name.placeholder = i2?.name ? `z SDP: ${i2.name}` : "nazwa (domyślnie z SDP)";
    updateProcLabels();
  };
  sdp.addEventListener("input", () => { set("sdp", sdp.value); updateSdp(); });
  const file = el("input", { type: "file", accept: ".sdp,application/sdp,text/plain", hidden: true, "aria-label": `Plik SDP wejścia ${j + 1}` });
  file.addEventListener("change", async () => {
    const f = file.files[0];
    file.value = "";
    if (!f) return;
    if (f.size > LIM.sdpMaxBytes) { toast(`Plik „${f.name}” jest za duży na SDP (najwyżej 64 KB)`, "err"); return; }
    const text = await f.text();
    sdp.value = text;
    set("sdp", text);
    updateSdp();
    toast(`Wczytano SDP z pliku „${f.name}”`);
  });
  const enabled = el("input", { type: "checkbox", checked: inp.enabled, "aria-label": `Wejście ${j + 1} włączone`,
    onchange: (e) => { set("enabled", e.target.checked); block.classList.toggle("off", !e.target.checked); sourceRulesChanged(); } });
  const block = el("div", { class: "block" + (inp.enabled ? "" : " off"), dataset: { input: j } },
    el("div", { class: "block-head" },
      el("span", { class: "c-num" }, L.pad2(j + 1)),
      el("label", { class: "toggle" }, enabled, "włączone"),
      el("div", { class: "block-title" }, el("span", {}, `Wejście ${j + 1}`)),
      live ? meter(live) : null,
      live ? stateBox(live) : el("span", { class: "hint" }, "nowe: stan po zapisaniu"),
      el("button", { type: "button", class: "mini danger", dataset: { icon: "trash" }, onclick: () => removeInput(j) }, "Usuń")),
    el("div", { class: "block-body input-body" },
      el("label", { class: "sdp" }, "SDP źródła", sdp,
        el("div", { class: "sdp-tools" },
          el("button", { type: "button", class: "mini", dataset: { icon: "upload" }, onclick: () => file.click() }, "Wczytaj plik SDP…"), file, infoLine),
        fieldError(`${p}.sdp`)),
      el("label", {}, "Nazwa", name, fieldError(`${p}.name`)),
      el("label", {}, "Gain wejścia",
        rangeField(inp.gain_db, { min: LIM.gainMin, max: LIM.gainMax, step: LIM.gainStep, unit: "dB", label: `Gain wejścia ${j + 1} w dB`, rel: `${p}.gain_db`, onvalue: (v) => set("gain_db", v) }),
        el("small", {}, "−60…+12 dB, co 0,5 dB"), fieldError(`${p}.gain_db`)),
      el("label", {}, "Opóźnienie",
        rangeField(inp.delay_s, { min: 0, max: LIM.delayMax, step: LIM.delayStep, unit: "s", label: `Opóźnienie wejścia ${j + 1} w sekundach`, rel: `${p}.delay_s`, onvalue: (v) => set("delay_s", v) }),
        el("small", {}, "0–60 s, co 0,1 s: przesuń suwak albo wpisz wartość"), fieldError(`${p}.delay_s`)),
      el("label", {}, "Opóźnienie odbioru",
        el("span", { class: "range-row" },
          numberField(inp.latency_us / 1000, { rel: `${p}.latency_us`, label: `Opóźnienie odbioru wejścia ${j + 1} w ms`,
            onvalue: (v) => set("latency_us", Math.round(v * 1000)) }),
          el("span", { class: "unit" }, "ms")),
        el("small", {}, "bufor sieciowy, co najmniej ptime źródła + 1 ms"), fieldError(`${p}.latency_us`)),
      el("label", { class: "toggle" }, el("input", { type: "checkbox", checked: !!inp.meter, "aria-label": `Wejście ${j + 1} na ekranie mierników`,
        dataset: { field: "meter" }, onchange: (e) => set("meter", e.target.checked) }), "Na ekranie mierników")));
  return block;
}

// The names of the inputs changed (typed, or from the SDP): the labels of the processing toggles follow.
function updateProcLabels() {
  const d = state.draft;
  if (!d) return;
  for (const lab of $$("#edit-processing [data-proc-input]")) {
    const j = Number(lab.dataset.procInput);
    const text = L.processingInputLabel(d.inputs[j], j);
    lab.querySelector(".proc-input-label").textContent = text;
    lab.querySelector("input").setAttribute("aria-label", L.processingToggleAria(d.inputs[j], j));
  }
}

async function removeInput(j) {
  const inp = state.draft.inputs[j];
  if (inp.sdp && !(await confirmDialog(`Usunąć wejście ${j + 1}?`, "Wejście zniknie z edytowanej stacji; zmiana zadziała po zapisaniu.", "Usuń wejście"))) return;
  state.draft.inputs.splice(j, 1);
  L.fixSource(state.draft);
  state.issues = { fields: {}, general: state.issues.general };  // indices moved: field issues are stale
  renderEditor();
  markDirty();
}

// A number with a range, typed by hand: outside the range the field is marked and the save blocked.
function rangedField(value, { rel, label, min, max, unit, onvalue }) {
  const range = `${L.fmtNum(min)}…${L.fmtNum(max)}`;
  const input = numberField(value, { rel, label, onvalue: (v) => {
    if (v < min || v > max) { setClientError(input, `wpisz liczbę z zakresu ${range}`); return; }
    onvalue(v);
  } });
  return el("span", { class: "range-row" }, input, el("span", { class: "unit" }, unit));
}

// The source rules changed (an AES67 input or the Icecast input switched): the source block shows
// them again, and what the service would refuse is switched back first.
function sourceRulesChanged() {
  L.fixSource(state.draft);
  $("#edit-source").replaceChildren(sourceBlock());
  renderProcessing();  // the dimmed toggles of the inputs and the Icecast toggle follow
  applyLive();
  markDirty();
}

// The editor's Icecast input section (Bounce Encoder 1.4): the switch, address, login, gain, delay
// and meter (part of the draft, saved with the station), and for the saved station its live state.
function icecastBlock() {
  const d = state.draft;
  const ic = d.icecast_input;
  const saved = state.saved?.icecast_input || null;
  const sid = state.saved?.id || null;
  const set = (key, value) => { ic[key] = value; markDirty(); };
  const shownUrl = () => ic.url.replace(/^http:\/\//i, "");

  const enabled = el("input", { type: "checkbox", checked: ic.enabled, "aria-label": "Wejście Icecast włączone", dataset: { field: "ice_enabled" },
    onchange: (e) => {
      set("enabled", e.target.checked);
      block.classList.toggle("off", !e.target.checked);
      checkUrl(!!ic.url);
      sourceRulesChanged();
    } });

  const urlError = fieldError("icecast_input.url");
  const url = checkField(el("input", { type: "text", value: ic.url, maxLength: 1100, autocomplete: "off", spellcheck: false, inputMode: "url",
    placeholder: "http://serwer:8000/radio.mp3", "aria-label": "Adres strumienia Icecast", dataset: { field: "ice_url" } }), "icecast_input.url");
  // the address is checked while it is switched on; a wrong one is marked when the field is left, and a right one clears the mark at once
  const checkUrl = (show) => {
    const why = ic.enabled ? L.icecastUrlError(ic.url) : "";
    if (show || !why) setClientError(url, why);
  };
  const label = el("label", { class: "s6" }, "Adres strumienia", url, urlError,
    el("small", {}, "tylko http:// (bez HTTPS), np. http://serwer:8000/radio.mp3; login i hasło wpisz w polach obok"));
  url.addEventListener("input", () => { set("url", url.value.trim()); target.textContent = shownUrl(); updatePassword(); checkUrl(false); });
  url.addEventListener("change", () => checkUrl(true));

  const user = checkField(el("input", { type: "text", value: ic.user, maxLength: 255, autocomplete: "off", spellcheck: false, placeholder: "opcjonalny",
    "aria-label": "Użytkownik wejścia Icecast", dataset: { field: "ice_user" }, oninput: (e) => set("user", e.target.value.trim()) }), "icecast_input.user");

  // like the stream passwords (rule E7): never returned by the service, empty = keep the stored one
  const pwHint = el("small", {});
  const password = checkField(el("input", { type: "password", value: ic.password, autocomplete: "new-password", maxLength: 255,
    "aria-label": "Hasło wejścia Icecast", dataset: { field: "ice_password" } }), "icecast_input.password");
  const updatePassword = () => {
    const dropped = L.icecastPasswordDropped(saved, ic);
    pwHint.textContent = dropped ? "po zmianie serwera wpisz hasło ponownie"
      : saved?.password_set ? "hasło zapisane (puste = bez zmian)" : "opcjonalne";
    pwHint.className = dropped ? "warn-text" : "";
    password.placeholder = dropped ? "wpisz hasło ponownie" : saved?.password_set ? "zapisane (puste = bez zmian)" : "opcjonalne";
  };
  password.addEventListener("input", () => { set("password", password.value); updatePassword(); });
  updatePassword();

  const target = el("small", {}, shownUrl());
  const live = sid ? `ice:${sid}` : null;
  const block = el("div", { class: "block" + (ic.enabled ? "" : " off"), dataset: { icecast: "1" } },
    el("div", { class: "block-head" },
      el("label", { class: "toggle" }, enabled, "włączone"),
      el("div", { class: "block-title" }, el("span", {}, "Wejście Icecast"), target),
      live ? meter(live) : null,
      live ? stateBox(live) : el("span", { class: "hint" }, "nowa stacja: stan po zapisaniu")),
    el("div", { class: "block-body stream-body" },
      label,
      el("label", { class: "s3" }, "Użytkownik", user, fieldError("icecast_input.user")),
      el("label", { class: "s3" }, "Hasło", password, pwHint, fieldError("icecast_input.password")),
      el("label", { class: "s3" }, "Gain wejścia",
        rangeField(ic.gain_db, { min: LIM.gainMin, max: LIM.gainMax, step: LIM.gainStep, unit: "dB", label: "Gain wejścia Icecast w dB", rel: "icecast_input.gain_db", onvalue: (v) => set("gain_db", v) }),
        el("small", {}, "−60…+12 dB, co 0,5 dB"), fieldError("icecast_input.gain_db")),
      el("label", { class: "s3" }, "Opóźnienie",
        rangeField(ic.delay_s, { min: 0, max: LIM.delayMax, step: LIM.delayStep, unit: "s", label: "Opóźnienie wejścia Icecast w sekundach", rel: "icecast_input.delay_s", onvalue: (v) => set("delay_s", v) }),
        el("small", {}, "0–60 s, co 0,1 s"), fieldError("icecast_input.delay_s")),
      el("label", { class: "toggle s6" }, el("input", { type: "checkbox", checked: !!ic.meter, "aria-label": "Wejście Icecast na ekranie mierników",
        dataset: { field: "ice_meter" }, onchange: (e) => set("meter", e.target.checked) }), "Na ekranie mierników")));
  return block;
}

// The editor's source section (Bounce Encoder 1.4): the main source, the failover and its thresholds.
function sourceBlock() {
  const d = state.draft;
  const so = d.source;
  const rules = L.sourceRules(d);
  const sid = state.saved?.id || null;
  const set = (key, value) => { so[key] = value; markDirty(); };

  // "Wejścia AES67" / "Wejście Icecast": two radio buttons; arrows move between them
  const choices = [["aes67", "Wejścia AES67", true], ["icecast", "Wejście Icecast", rules.icecast]];
  const buttons = choices.map(([value, text, allowed]) => el("button", { type: "button", role: "radio", class: so.primary === value ? "primary" : "ghost",
    "aria-checked": String(so.primary === value), tabIndex: so.primary === value ? 0 : -1, disabled: !allowed, dataset: { source: value },
    title: allowed ? "" : "Najpierw włącz wejście Icecast", onclick: () => pick(value) }, text));
  const pick = (value) => {
    if (so.primary === value) return;
    set("primary", value);
    $("#edit-source").replaceChildren(sourceBlock());
    applyLive();
    $(`#edit-source [data-source=${value}]`)?.focus();
  };
  const group = el("div", { class: "seg", role: "radiogroup", "aria-label": "Główne źródło stacji" }, ...buttons);
  group.addEventListener("keydown", (e) => {
    const step = e.key === "ArrowRight" || e.key === "ArrowDown" ? 1 : e.key === "ArrowLeft" || e.key === "ArrowUp" ? -1 : 0;
    if (!step) return;
    e.preventDefault();
    const next = choices[(choices.findIndex(([v]) => v === so.primary) + step + choices.length) % choices.length];
    if (next[2]) pick(next[0]);
  });

  const failover = el("input", { type: "checkbox", checked: so.failover && rules.failover, disabled: !rules.failover, dataset: { field: "failover" },
    "aria-label": "Przełączanie awaryjne", onchange: (e) => { set("failover", e.target.checked); block.classList.toggle("failover-off", !e.target.checked); } });
  const why = !rules.icecast ? "wymaga włączonego wejścia Icecast"
    : !rules.aes67 ? "wymaga co najmniej jednego włączonego wejścia AES67"
      : "gdy główne źródło milczy, stacja przechodzi na drugie, a gdy się naprawi, wraca";

  const block = el("div", { class: "block" + (so.failover ? "" : " failover-off"), dataset: { source: "block" } },
    el("div", { class: "block-head" },
      el("div", { class: "block-title" }, el("span", {}, "Główne źródło")),
      group,
      sid ? stateBox(`src:${sid}`) : el("span", { class: "hint" }, "nowa stacja: stan po zapisaniu")),
    fieldError("source.primary"),
    el("div", { class: "block-body stream-body" },
      el("div", { class: "s6 failover-row" }, el("label", { class: "toggle" }, failover, "Przełączanie awaryjne"), el("small", {}, why),
        fieldError("source.failover")),
      el("label", { class: "s2 fo-field" }, "Próg ciszy",
        rangedField(so.silence_dbfs, { rel: "source.silence_dbfs", label: "Próg ciszy w dBFS", min: LIM.silenceDbfsMin, max: LIM.silenceDbfsMax, unit: "dBFS", onvalue: (v) => set("silence_dbfs", v) }),
        el("small", {}, "poniżej tego poziomu źródło jest ciche (−80…−20)"), fieldError("source.silence_dbfs")),
      el("label", { class: "s2 fo-field" }, "Czas ciszy",
        rangedField(so.silence_s, { rel: "source.silence_s", label: "Czas ciszy w sekundach", min: LIM.silenceSMin, max: LIM.silenceSMax, unit: "s", onvalue: (v) => set("silence_s", v) }),
        el("small", {}, "tak długa cisza przełącza na drugie źródło (2–120 s)"), fieldError("source.silence_s")),
      el("label", { class: "s2 fo-field" }, "Czas powrotu",
        rangedField(so.return_s, { rel: "source.return_s", label: "Czas powrotu w sekundach", min: LIM.returnSMin, max: LIM.returnSMax, unit: "s", onvalue: (v) => set("return_s", v) }),
        el("small", {}, "tak długo główne źródło musi działać, by stacja do niego wróciła (2–600 s)"), fieldError("source.return_s"))));
  return block;
}

function codecSelect(s, k) {
  const sel = el("select", { "aria-label": `Kodek strumienia ${k + 1}`, dataset: { field: "codec" } },
    ...state.codecs.codecs.map((c) => el("option", {
      value: c.id,
      disabled: !c.available && c.id !== s.codec,
      title: c.available ? c.content_type : c.reason,
    }, c.available ? c.label : `${c.label} (niedostępny)`)));
  sel.value = s.codec;
  return sel;
}

function streamBlock(k) {
  const s = state.draft.streams[k];
  const p = `streams[${k}]`;
  const saved = s.id ? state.saved?.streams.find((x) => x.id === s.id) : null;
  const live = saved && state.saved ? `str:${state.saved.id}:${s.id}` : null;
  const info = L.codec(state.codecs, s.codec);
  const set = (key, value) => { s[key] = value; markDirty(); };
  const rerender = (focusField) => {
    const fresh = streamBlock(k);
    block.replaceWith(fresh);
    applyLive();
    if (focusField) $(`[data-field=${focusField}]`, fresh)?.focus();
  };

  const codec = checkField(codecSelect(s, k), p);
  codec.addEventListener("change", () => { s.codec = codec.value; L.adjustStream(state.codecs, s); markDirty(); rerender("codec"); });
  const unavailable = state.codecs.codecs.filter((c) => !c.available);
  const codecNote = !info?.available
    ? el("small", { class: "warn-text" }, info?.reason || "kodek niedostępny")
    : unavailable.length
      ? el("small", {}, `Niedostępne: ${unavailable.map((c) => `${c.label} (${L.reasonDetail(c.reason)})`).join("; ")}`)
      : null;

  const rate = checkField(el("select", { "aria-label": `Częstotliwość strumienia ${k + 1}`, dataset: { field: "sample_rate" } },
    ...L.ratesFor(state.codecs, s.codec).map((r) => el("option", { value: r }, L.fmtRate(r)))), p);
  rate.value = String(s.sample_rate);
  rate.addEventListener("change", () => { s.sample_rate = Number(rate.value); L.adjustStream(state.codecs, s); markDirty(); rerender("sample_rate"); });

  let bitrateField;
  const hint = el("div", { class: "bitrate-hint", "aria-live": "polite" });
  const renderHint = () => {
    const h = L.bitrateHint(state.codecs, s.codec, s.bitrate_kbps);
    hint.replaceChildren();
    if (!h) return;
    if (h.mp3) hint.append(el("span", { class: "eq" }, "≈ MP3 ", el("b", {}, h.mp3)));
    if (h.advice) hint.append(el("span", { class: "warn-text" }, h.advice));
    if (h.text) hint.append(el("span", {}, h.text));
  };
  if (info?.lossless) {
    bitrateField = el("div", { class: "lossless" }, "bezstratny: 16 bit, Ogg FLAC");
  } else {
    const choices = L.bitrateChoices(state.codecs, s.codec, s.sample_rate, s.bitrate_kbps);
    bitrateField = checkField(el("select", { "aria-label": `Bitrate strumienia ${k + 1}`, dataset: { field: "bitrate_kbps" } },
      ...choices.map((v) => el("option", { value: v }, `${v} kb/s`))), p);
    bitrateField.value = String(s.bitrate_kbps);
    bitrateField.addEventListener("change", () => { set("bitrate_kbps", Number(bitrateField.value)); renderHint(); title.textContent = streamTitle(s); });
    renderHint();
  }

  // Rule E7: a stored password goes only to the server it was saved for.
  const pwHint = el("small", { class: "warn-text", hidden: true }, "po zmianie serwera wpisz hasło ponownie");
  const password = checkField(el("input", { type: "password", value: s.password, autocomplete: "new-password", maxLength: 255,
    "aria-label": `Hasło strumienia ${k + 1}`, dataset: { field: "password" } }), `${p}.password`);
  const updatePassword = () => {
    const again = L.needsPasswordAgain(saved, s);
    pwHint.hidden = !again;
    password.required = again && s.enabled;
    password.placeholder = again ? "wpisz hasło ponownie" : saved?.password_set ? "zapisane (puste = bez zmian)" : "hasło źródła Icecast";
  };
  password.addEventListener("input", () => { set("password", password.value); updatePassword(); });
  const text = (key, extra = {}) => checkField(el("input", { type: "text", value: s[key], autocomplete: "off", spellcheck: false, dataset: { field: key }, ...extra,
    oninput: (e) => { set(key, e.target.value.trim()); if (key === "host") updatePassword(); target.textContent = streamTarget(s); } }), `${p}.${key}`);
  const host = text("host", { placeholder: "np. stream.example.pl albo 192.168.1.20", maxLength: 253, "aria-label": `Serwer strumienia ${k + 1}` });
  const port = numberField(s.port, { rel: `${p}.port`, label: `Port strumienia ${k + 1}`, integer: true,
    onvalue: (v) => { set("port", v); updatePassword(); target.textContent = streamTarget(s); } });
  const mount = text("mount", { placeholder: "/radio.mp3", maxLength: 255, "aria-label": `Mountpoint strumienia ${k + 1}` });
  const user = text("user", { placeholder: "source", maxLength: 255, "aria-label": `Użytkownik strumienia ${k + 1}` });
  updatePassword();

  const title = el("span", {}, streamTitle(s));
  const target = el("small", {}, streamTarget(s));
  const enabled = el("input", { type: "checkbox", checked: s.enabled, "aria-label": `Strumień ${k + 1} włączony`,
    onchange: (e) => { set("enabled", e.target.checked); block.classList.toggle("off", !e.target.checked); updatePassword(); } });

  const block = el("div", { class: "block" + (s.enabled ? "" : " off"), dataset: { stream: k } },
    el("div", { class: "block-head" },
      el("span", { class: "c-num" }, L.pad2(k + 1)),
      el("label", { class: "toggle" }, enabled, "włączony"),
      el("div", { class: "block-title" }, title, target),
      live ? meter(live) : null,
      live ? stateBox(live) : el("span", { class: "hint" }, "nowy: stan po zapisaniu"),
      el("button", { type: "button", class: "mini danger", dataset: { icon: "trash" }, onclick: () => removeStream(k) }, "Usuń")),
    el("div", { class: "block-body stream-body" },
      el("label", { class: "s2" }, "Kodek", codec, codecNote),
      el("label", {}, "Częstotliwość", rate),
      el("label", { class: "s3" }, "Bitrate", bitrateField, hint),
      issue(p).length ? el("p", { class: "field-error s6" }, issue(p).join(" · ")) : null,
      el("label", { class: "s2" }, "Gain strumienia",
        rangeField(s.gain_db, { min: LIM.gainMin, max: LIM.gainMax, step: LIM.gainStep, unit: "dB", label: `Gain strumienia ${k + 1} w dB`, rel: `${p}.gain_db`, onvalue: (v) => set("gain_db", v) }),
        fieldError(`${p}.gain_db`)),
      el("label", { class: "s3" }, "Serwer Icecast", host, fieldError(`${p}.host`)),
      el("label", {}, "Port", port, fieldError(`${p}.port`)),
      el("label", { class: "s2" }, "Mountpoint", mount, el("small", {}, "zaczyna się od „/”"), fieldError(`${p}.mount`)),
      el("label", { class: "s2" }, "Użytkownik", user, fieldError(`${p}.user`)),
      el("label", { class: "s2" }, "Hasło", password, pwHint, fieldError(`${p}.password`))));
  return block;
}

async function removeStream(k) {
  const s = state.draft.streams[k];
  if (s.id && !(await confirmDialog(`Usunąć strumień ${k + 1}?`, `${streamTitle(s)} → ${streamTarget(s)}. Strumień rozłączy się po zapisaniu stacji.`, "Usuń strumień"))) return;
  state.draft.streams.splice(k, 1);
  state.issues = { fields: {}, general: state.issues.general };
  renderEditor();
  markDirty();
}

function renderEquivalents() {
  $("#eq-rows").replaceChildren(...L.equivalentRows(state.codecs).map((r) => el("tr", {}, el("td", {}, r.aac), el("td", {}, r.mp3))));
  $("#eq-text").textContent = state.codecs.recommendation_text ? `Podpowiedź: ${state.codecs.recommendation_text}.` : "";
}

// Fields the panel checks itself before sending: rule E7 and the shape of a typed licence key
// (everything else is the server's).
function clientIssues() {
  const fields = {};
  const why = L.keyShapeError(state.draft.processing?.license_key);
  if (why) fields["processing.license_key"] = [`Klucz licencji Stereo Tool ${why}`];
  const ic = state.draft.icecast_input;
  const urlWhy = ic?.enabled ? L.icecastUrlError(ic.url) : "";
  if (urlWhy) fields["icecast_input.url"] = [`Wejście Icecast: ${urlWhy}`];
  state.draft.streams.forEach((s, k) => {
    const saved = s.id ? state.saved?.streams.find((x) => x.id === s.id) : null;
    if (s.enabled && L.needsPasswordAgain(saved, s))
      fields[`streams[${k}].password`] = [`Strumień ${k + 1}: hasło jest wymagane, bo zapisane hasło nie jest wysyłane do innego serwera`];
  });
  return fields;
}

// Keyboard focus (and the view) on the first marked field, else on the list of other issues.
function focusFirstError() {
  const first = $("#tab-edit [aria-invalid=true]");
  const target = first || ($("#edit-general").hidden ? null : $("#edit-general"));
  if (!target) return;
  target.focus({ preventScroll: true });
  target.scrollIntoView({ block: "center" });
}

$("#save").addEventListener("click", async () => {
  if (!state.draft || state.saving) return;
  // a number the panel cannot read: the value shown is not the one that would be sent
  if ($("#tab-edit [data-bad]")) {
    toast("Popraw zaznaczone pola", "err");
    focusFirstError();
    return;
  }
  const own = clientIssues();
  if (Object.keys(own).length) {
    state.issues = { fields: own, general: [] };
    renderEditor();
    toast("Popraw zaznaczone pola", "err");
    focusFirstError();
    return;
  }
  const isNew = state.editId === "new";
  const id = state.editId;
  state.saving = true;
  updateSavebar();
  let r;
  try {
    if (!isNew) {
      // changed in another panel since this draft was opened: ask before replacing that change
      const fresh = await api("/api/config");
      if (fresh.ok) {
        state.config = fresh.data;
        renderStations();
        const current = state.config.stations.find((s) => s.id === id);
        if (current && L.changedElsewhere(state.saved, current) &&
          !(await confirmDialog("Stacja została zmieniona w innym panelu",
            "Zapisać mimo to? Twoje zmiany zastąpią zmiany wprowadzone w innym panelu lub na innym komputerze.", "Zapisz mimo to"))) return;
      }
    }
    const index = isNew ? state.config.stations.length : state.config.stations.findIndex((s) => s.id === id);
    r = await api(isNew ? "/api/stations" : `/api/stations/${encodeURIComponent(id)}`,
      { method: isNew ? "POST" : "PUT", body: JSON.stringify(L.stationBody(state.draft)) });
    r.index = index;
  } catch (e) {
    if (!(e instanceof AuthRequired)) toast("Brak połączenia z usługą: stacja nie została zapisana", "err");
    return;  // a 401 shows the login screen; the draft stays for after the login
  } finally {
    state.saving = false;
    updateSavebar();
  }
  if (!r.ok) {
    state.issues = L.mapIssues(r.data?.issues || [], r.index);
    if (!r.data?.issues?.length) state.issues.general.push(r.data?.error || `Błąd zapisu (HTTP ${r.status})`);
    renderEditor();
    toast(r.status === 400 ? "Stacja nie została zapisana: popraw zaznaczone pola" : (r.data?.error || "Błąd zapisu"), "err");
    focusFirstError();
    return;
  }
  adoptConfig(r.data);
  toast(!isNew ? "Zapisano i zastosowano stację" : state.draft.enabled ? "Dodano stację; nadaje od razu" : "Dodano stację (wyłączoną)");
  await openEditor(r.data.id, true);
  history.replaceState(null, "", editHash(r.data.id));
  renderEditPick();
});

$("#discard").addEventListener("click", async () => {
  if (state.editId === "new") {
    state.draft = null;
    state.editId = null;
    location.hash = "#stations";
    updateSavebar();
    return;
  }
  await openEditor(state.editId, true);
});

window.addEventListener("beforeunload", (e) => { if (editorDirty()) e.preventDefault(); });

// ---------------------------------------------------------------- Stereo Tool processing
// GET /api/stereotool maps the Stereo Tool library (117 MB) the first time: it is called only when
// Stereo Tool is shown (the processing of a station in the editor, the presets dialog), never for
// the live feed (/api/live carries the library state without loading it).
function loadStereoTool() {
  state.stLoad ||= api("/api/stereotool").then((r) => {
    if (r.ok) {
      state.st = r.data;
      state.stError = "";
      state.warned = new Set((r.data.warnings || []).map((w) => w.message));  // shown in the processing block
    } else state.stError = r.data?.error || `HTTP ${r.status}`;
    return state.st;
  }, (e) => {
    if (!(e instanceof AuthRequired)) state.stError = "brak połączenia z usługą";
    throw e;
  }).finally(() => { state.stLoad = null; });
  return state.stLoad;
}

function refreshStereoTool() {
  return loadStereoTool().then(() => { renderProcessing(); if ($("#dlg-presets").open) renderPresets(); }).catch(() => {});
}

// Only the processing block of the editor again (a new preset list, a live change of the library).
function renderProcessing() {
  if (!state.draft) return;
  // a re-render after an asynchronous answer keeps the field (and caret) the user is in
  const box = $("#edit-processing");
  const active = box.contains(document.activeElement) ? document.activeElement : null;
  const focusKey = active?.dataset.field ? `[data-field="${active.dataset.field}"]` : null;
  const caret = active && typeof active.selectionStart === "number" ? [active.selectionStart, active.selectionEnd] : null;
  box.replaceChildren(processingBlock());
  const again = focusKey ? $(focusKey, box) : null;
  if (again && !again.disabled) {
    again.focus({ preventScroll: true });
    if (caret) try { again.setSelectionRange(...caret); } catch { /* not a text field */ }
  }
  renderGeneralIssues();
  applyLive();
}

function setLibraryText(node, lib) {
  const t = L.libraryText(lib);
  node.textContent = t.text;
  node.classList.toggle("warn-text", t.warn);
}

// The library state for the presets dialog: the live feed once it knows the library (it follows
// loading and crashes), else the answer of GET /api/stereotool.
function libraryState() {
  const live = state.live?.stereotool;
  return live && (live.checked || live.loading) ? live : state.st?.library || live;
}

// A licence key field: not a credential for the browser or password managers (no autofill, no
// password generation, no "save password"); the panel clears it after use.
const KEY_FIELD = { autocomplete: "off", name: "stereotool-licence", spellcheck: false, maxLength: 512,
  "data-lpignore": "true", "data-1p-ignore": "true", "data-bwignore": "true", "data-form-type": "other" };

function megabytes(bytes) { return `${L.fmtNum(bytes / (1024 * 1024))} MB`; }

// The editor's AES67 output section: the switch, name, address and packet time (part of the draft,
// saved with the station) and, for the saved station, its live state and the SDP actions.
function aes67Block() {
  const d = state.draft;
  const a = d.aes67_output;
  const sid = state.saved?.id || null;
  const set = (key, value) => { a[key] = value; markDirty(); };
  state.aes67View = null;

  const enabled = el("input", { type: "checkbox", checked: a.enabled, "aria-label": "Wyjście AES67 włączone",
    onchange: (e) => { set("enabled", e.target.checked); $("#edit-aes67").replaceChildren(aes67Block()); } });
  const head = el("div", { class: "block-head" },
    el("label", { class: "toggle" }, enabled, "włączone"),
    el("div", { class: "block-title" }, el("span", {}, "Nadawanie do sieci")),
    sid && state.saved.aes67_output?.enabled ? stateBox(`a67:${sid}`) : el("span", { class: "hint" }, sid ? "wyłączone" : "nowa stacja: stan po zapisaniu"));
  const block = el("div", { class: "block" + (a.enabled ? "" : " off") }, head);

  const defAddr = L.aes67DefaultAddress(d.processing?.web_port_slot);
  const name = checkField(el("input", { type: "text", value: a.name, maxLength: 64, placeholder: d.name || "nazwa stacji",
    "aria-label": "Nazwa strumienia AES67", dataset: { field: "aes67_name" } }), "aes67_output.name");
  name.addEventListener("input", () => set("name", name.value));
  const address = checkField(el("input", { type: "text", value: a.address, placeholder: defAddr || "239.69.110.x (wg numeru stacji)",
    inputMode: "decimal", autocomplete: "off", spellcheck: false, "aria-label": "Adres multicast AES67", dataset: { field: "aes67_address" } }), "aes67_output.address");
  const addrError = el("p", { class: "field-error", dataset: { err: "aes67_output.address" } }, issue("aes67_output.address").join(" · "));
  const checkAddr = () => {
    const why = L.aes67AddressError(address.value);
    addrError.textContent = why || issue("aes67_output.address").join(" · ");
    address.classList.toggle("invalid", !!why);
    if (why) address.setAttribute("aria-invalid", "true"); else address.removeAttribute("aria-invalid");
  };
  address.addEventListener("input", () => { set("address", address.value.trim()); if (!L.aes67AddressError(address.value)) checkAddr(); });
  address.addEventListener("change", checkAddr);
  const ptime = checkField(el("select", { "aria-label": "Czas pakietu AES67", dataset: { field: "aes67_ptime" } },
    ...L.PTIMES.map(([us, label]) => el("option", { value: String(us), selected: a.ptime_us === us }, label))), "aes67_output.ptime_us");
  ptime.addEventListener("change", () => set("ptime_us", Number(ptime.value)));

  const body = el("div", { class: "block-body aes67-body" },
    el("label", {}, "Nazwa", name, el("small", {}, "Pusta: nazwa stacji."), fieldError("aes67_output.name")),
    el("label", {}, "Adres multicast", address, el("small", {}, "Pusty: adres domyślny stacji."), addrError),
    el("label", {}, "Czas pakietu", ptime, el("small", {}, "1 ms to standard; 4 ms obciąża sieć mniej.")));
  block.append(body);
  if (!sid || !state.saved.aes67_output?.enabled) {
    body.append(el("p", { class: "hint s6" }, a.enabled
      ? "Wyjście zacznie nadawać po zapisaniu stacji."
      : "Wyjście wyłączone: stacja nie ogłasza sygnału w sieci."));
    return block;
  }

  // live: state, address, latency, counters, conflict; SDP of the running output
  const facts = el("dl", { class: "facts" });
  const conflict = el("p", { class: "hint warn-text", hidden: true });
  const sdpUrl = `/api/stations/${encodeURIComponent(sid)}/aes67.sdp`;
  const copy = el("button", { type: "button", class: "mini", dataset: { icon: "copy" } }, "Kopiuj SDP");
  const download = el("button", { type: "button", class: "mini", dataset: { icon: "download" } }, "Pobierz SDP");
  // fetched first: a plain link would save the 409 JSON body of a stopped output as a .sdp file
  const fetchSdp = async () => {
    let r;
    try {
      r = await api(sdpUrl);
    } catch (e) {
      if (!(e instanceof AuthRequired)) toast("Brak połączenia z usługą: nie pobrano SDP", "err");
      return null;
    }
    if (!r.ok) { toast(r.data?.error || `Nie można pobrać SDP (HTTP ${r.status})`, "err"); return null; }
    return String(r.data ?? "");
  };
  download.addEventListener("click", async () => {
    const sdp = await fetchSdp();
    if (sdp == null) return;
    const url = URL.createObjectURL(new Blob([sdp], { type: "application/sdp" }));
    const link = el("a", { href: url, download: `${sid}.sdp`, hidden: true });
    document.body.append(link);
    link.click();
    link.remove();
    setTimeout(() => URL.revokeObjectURL(url), 30000);
  });
  const sdpText = el("textarea", { class: "sdp-text", readOnly: true, rows: 8, hidden: true, "aria-label": "SDP wyjścia AES67" });
  copy.addEventListener("click", async () => {
    const sdp = await fetchSdp();
    if (sdp == null) return;
    try {
      await navigator.clipboard.writeText(sdp);
      sdpText.hidden = true;
      toast("SDP skopiowane do schowka");
    } catch {
      sdpText.value = sdp;  // no clipboard (e.g. http:// from another computer): selected for Ctrl+C
      sdpText.hidden = false;
      sdpText.select();
      toast("SDP zaznaczone: skopiuj je skrótem Ctrl+C", "warn");
    }
  });
  body.append(el("div", { class: "s6 proc-live" }, facts, conflict,
    el("div", { class: "proc-actions" }, copy, download), sdpText));

  const update = (lst) => {
    const v = lst?.aes67;
    const on = !!lst?.enabled && v && v.state !== "off";
    const rows = [
      ["Stan", on ? L.aes67StateLabel(v) : lst?.enabled ? "wyłączone" : "stacja wyłączona"],
      ["Adres", on && v.address ? `${v.address}:5004` : "—"],
      ["Opóźnienie wyjścia", on && (v.state === "sending" || v.state === "holdover") ? `${L.fmtNum(v.output_latency_ms, 1)} ms` : "—"],
      ["Pakiety · Luki", on ? `${L.fmtNum(v.packets)} · ${L.fmtNum(v.gaps)}` : "—"],
    ];
    facts.replaceChildren(...rows.flatMap(([k, val]) => [el("dt", {}, k), el("dd", {}, val)]));
    const why = on && v.conflict ? `Ten sam adres ogłasza ${v.conflict}.` : "";
    conflict.textContent = why;
    conflict.hidden = !why;
    copy.disabled = !on;
    download.disabled = !on;
  };
  state.aes67View = { id: sid, update };
  update(state.live?.stations.find((x) => x.id === sid));
  return block;
}

// The editor's processing section: the switch, the preset and the key (part of the draft, saved with
// the station), the live state, and the actions on the running processing of the saved station
// (web interface, save as preset, restart), which apply at once.
function processingBlock() {
  const d = state.draft;
  const p = d.processing;
  const saved = state.saved?.processing || null;
  const sid = state.saved?.id || null;
  const set = (key, value) => { p[key] = value; markDirty(); };
  const rerender = () => { renderProcessing(); };
  state.procView = null;

  const enabled = el("input", { type: "checkbox", checked: p.enabled, "aria-label": "Processing Stereo Tool włączony",
    onchange: (e) => {
      set("enabled", e.target.checked);
      // switching processing on without a source chosen: every AES input, as processing always ran on them before 1.4
      if (e.target.checked) L.selectAllInputsIfNone(p, d.inputs);
      rerender();
      if (e.target.checked) refreshStereoTool();
    } });
  const presetTitle = el("small", {}, p.preset || "");
  const head = el("div", { class: "block-head" },
    el("label", { class: "toggle" }, enabled, "włączony"),
    el("div", { class: "block-title" }, el("span", {}, "Stereo Tool"), presetTitle),
    sid ? stateBox(`proc:${sid}`) : el("span", { class: "hint" }, "nowa stacja: stan po zapisaniu"));
  const block = el("div", { class: "block proc" + (p.enabled ? "" : " off") }, head);

  if (!p.enabled) {
    const parts = [saved?.preset ? `preset „${saved.preset}”` : "", saved?.license_key_set ? "klucz stacji zapisany" : ""].filter(Boolean);
    block.append(el("div", { class: "block-body" }, el("p", { class: "hint" },
      `Processing wyłączony${parts.length ? ` (${parts.join(", ")})` : ""}. Włącz go, aby wybrać preset i klucz licencji; zacznie działać po zapisaniu stacji.`)));
    return block;
  }

  // the preset: from the uploaded ones (a preset that is not uploaded stays selectable)
  let presetField;
  if (state.st) {
    presetField = checkField(el("select", { "aria-label": "Preset Stereo Tool", dataset: { field: "preset" } },
      ...L.presetChoices(state.st.presets, p.preset).map((o) => el("option", { value: o.value, selected: o.selected }, o.label))), "processing.preset");
    presetField.addEventListener("change", () => { set("preset", presetField.value); presetTitle.textContent = presetField.value; });
  } else {
    presetField = el("select", { disabled: true, "aria-label": "Preset Stereo Tool" },
      el("option", {}, state.stError ? "lista presetów niedostępna" : "wczytywanie listy presetów…"));
    if (!state.stLoad && !state.stError) refreshStereoTool();
  }
  const file = el("input", { type: "file", accept: ".sts", hidden: true, "aria-label": "Plik presetu Stereo Tool" });
  file.addEventListener("change", async () => {
    const f = file.files[0];
    file.value = "";
    if (!f) return;
    const r = await uploadPreset(f).catch((e) => { if (e instanceof AuthRequired) return null; return { ok: false, error: "brak połączenia z usługą" }; });
    if (!r) return;
    if (!r.ok) { toast(`Preset nie został wgrany: ${r.error}`, "err"); return; }
    toast(r.renamed ? `Wgrano preset „${f.name}” jako „${r.name}”` : `Wgrano preset „${r.name}”`);
    if (state.draft?.processing === p) { set("preset", r.name); }
    renderProcessing();
    if ($("#dlg-presets").open) renderPresets();
  });
  const presetTools = el("div", { class: "sdp-tools" },
    el("button", { type: "button", class: "mini", dataset: { icon: "upload" }, onclick: () => file.click() }, "Wgraj preset…"), file,
    state.stError ? el("span", { class: "hint warn-text" }, `Nie można wczytać listy presetów: ${state.stError}`) : null,
    state.stError ? el("button", { type: "button", class: "mini", dataset: { icon: "refresh" }, onclick: () => { state.stError = ""; refreshStereoTool(); } }, "Spróbuj ponownie") : null);

  // the licence key: write-only ("" = keep the stored one); "Usuń klucz" sends license_key_clear
  const keySet = !!saved?.license_key_set;
  const clearing = !!p.license_key_clear;
  const defaultSet = !!state.config.stereotool_default_key_set;
  const key = checkField(el("input", { type: "password", value: clearing ? "" : p.license_key, ...KEY_FIELD,
    disabled: clearing, "aria-label": "Klucz licencji stacji (Stereo Tool)", dataset: { field: "license_key" } }), "processing.license_key");
  key.placeholder = clearing ? "klucz zostanie usunięty po zapisaniu" : keySet ? "zapisany (puste = bez zmian)"
    : defaultSet ? "puste = domyślny klucz z Ustawień" : "wklej klucz licencji (z nawiasami < >)";
  key.addEventListener("input", () => { set("license_key", key.value); if (!L.keyShapeError(key.value)) setClientError(key, ""); });
  key.addEventListener("change", () => { const why = L.keyShapeError(key.value); setClientError(key, why ? `Klucz licencji Stereo Tool ${why}` : ""); });
  const keyClear = keySet ? el("button", { type: "button", class: "mini danger", dataset: { icon: clearing ? "undo" : "trash" },
    onclick: () => {
      if (clearing) delete p.license_key_clear;
      else { p.license_key_clear = true; p.license_key = ""; }
      markDirty();
      rerender();
    } }, clearing ? "Zachowaj klucz" : "Usuń klucz") : null;
  const keyHint = clearing
    ? `Klucz stacji zostanie usunięty po zapisaniu stacji${defaultSet ? "; stacja użyje domyślnego klucza z Ustawień" : ""}.`
    : keySet ? "Klucz stacji jest zapisany w usłudze i nigdy nie jest wyświetlany. Wpisz nowy, aby go zastąpić."
      : defaultSet ? "Bez klucza stacji używany jest domyślny klucz z Ustawień."
        : "Bez klucza stacji i bez domyślnego klucza (Ustawienia…) processing nie zadziała.";

  // which source of the station the processing works on (Bounce Encoder 1.4)
  // (1.6: one toggle per AES input, bound to the input's own flag, and one for the Icecast input)
  const sourcesWarn = el("small", { class: "warn-text", role: "status" }, L.processingSourcesWarning(p, d.inputs));
  const mixedHint = el("small", { class: "hint proc-mixed-hint", role: "status" }, L.processingMixedHint(p, d.inputs));
  mixedHint.hidden = !mixedHint.textContent;
  const sourcesChanged = () => {
    markDirty();
    sourcesWarn.textContent = L.processingSourcesWarning(p, d.inputs);
    mixedHint.textContent = L.processingMixedHint(p, d.inputs);
    mixedHint.hidden = !mixedHint.textContent;
  };
  const inputToggle = (inp, j) => el("label", { class: "toggle" + (inp.enabled ? "" : " off"), dataset: { procInput: j }, title: L.processingToggleTitle(inp) },
    el("input", { type: "checkbox", checked: !!inp.processing, dataset: { field: `proc_input_${j}` },
      "aria-label": L.processingToggleAria(inp, j), onchange: (e) => { inp.processing = e.target.checked; sourcesChanged(); } }),
    el("span", { class: "proc-input-label" }, L.processingInputLabel(inp, j)));
  const iceOn = !!d.icecast_input?.enabled;  // flagged but disabled: dimmed like a disabled AES input
  const iceToggle = el("label", { class: "toggle" + (iceOn ? "" : " off"), title: L.processingToggleTitle({ enabled: iceOn }) }, el("input", { type: "checkbox", checked: !!p.sources.icecast, dataset: { field: "proc_icecast" },
    "aria-label": `Przetwarzaj wejście Icecast${iceOn ? "" : " (wyłączone)"}`, onchange: (e) => { p.sources.icecast = e.target.checked; sourcesChanged(); } }), "wejście Icecast");
  const body = el("div", { class: "block-body proc-body" },
    el("div", { class: "s6 proc-sources", role: "group", "aria-label": "Przetwarzaj" },
      el("span", { class: "proc-sources-label" }, "Przetwarzaj:"), ...d.inputs.map(inputToggle),
      ...(d.icecast_input?.enabled || p.sources.icecast ? [iceToggle] : []),
      sourcesWarn, mixedHint, fieldError("processing.sources")),
    el("label", { class: "s3" }, "Preset", presetField, presetTools, fieldError("processing.preset")),
    el("label", { class: "s3" }, "Klucz licencji stacji", el("span", { class: "field-row" }, key, keyClear),
      el("small", {}, keyHint), fieldError("processing.license_key")));
  block.append(body);

  // warnings of the configuration about this station (the same key on two stations)
  const index = sid ? state.config.stations.findIndex((x) => x.id === sid) : -1;
  const warned = index >= 0 ? L.mapIssues(state.st?.warnings || [], index).fields["processing.license_key"] || [] : [];
  for (const w of warned) body.append(el("p", { class: "hint warn-text s6" }, w));

  if (!sid) {
    body.append(el("p", { class: "hint s6" }, "Interfejs WWW Stereo Tool, zapis presetu i ponowne uruchomienie: po zapisaniu stacji."));
    return block;
  }

  // live: the state, CPU, latency and web interface of the saved station
  const facts = el("dl", { class: "facts" });
  const licence = el("p", { class: "field-error", hidden: true });
  const openWeb = el("button", { type: "button", class: "mini", dataset: { icon: "sliders" } }, "Otwórz Stereo Tool");
  const savePreset = el("button", { type: "button", class: "mini", dataset: { icon: "download" }, onclick: () => openSavePreset(sid) }, "Zapisz jako preset…");
  const restart = el("button", { type: "button", class: "mini", dataset: { icon: "refresh" }, onclick: () => restartProcessing(sid) }, "Uruchom ponownie processing");
  const cpu = el("p", { class: "hint warn-text", hidden: true });
  // Stereo Tool's web interface asks for its own password: shown on request only, never kept
  const showPassword = el("button", { type: "button", class: "mini", dataset: { icon: "key" } }, "Pokaż hasło");
  const password = el("p", { class: "web-password", hidden: true });
  const note = el("small", { class: "web-note" });
  let webUrl = "";
  openWeb.addEventListener("click", () => { if (webUrl && L.isLocalHost(location.hostname)) window.open(webUrl, "_blank", "noopener,noreferrer"); });
  showPassword.addEventListener("click", async () => {
    if (!password.hidden) { password.replaceChildren(); password.hidden = true; showPassword.textContent = "Pokaż hasło"; return; }
    let r;
    try {
      r = await api(`/api/stations/${encodeURIComponent(sid)}/processing/web-password`);
    } catch (e) {
      if (!(e instanceof AuthRequired)) toast("Brak połączenia z usługą: nie pobrano hasła", "err");
      return;
    }
    if (!r.ok) { toast(r.data?.error || `Nie można pobrać hasła interfejsu Stereo Tool (HTTP ${r.status})`, "err"); return; }
    const secret = String(r.data.password || "");
    const code = el("code", { class: "secret" }, secret);
    const copy = el("button", { type: "button", class: "mini", dataset: { icon: "copy" } }, "Kopiuj");
    copy.addEventListener("click", async () => {
      try {
        await navigator.clipboard.writeText(secret);
        toast("Hasło skopiowane do schowka");
      } catch {
        getSelection().selectAllChildren(code);  // no clipboard (e.g. http:// from another computer): selected for Ctrl+C
        toast("Hasło zaznaczone: skopiuj je skrótem Ctrl+C", "warn");
      }
    });
    password.replaceChildren("Hasło interfejsu Stereo Tool: ", code, " ", copy,
      el("small", {}, ` Interfejs WWW (127.0.0.1:${r.data.web_port}) pyta o nie przy logowaniu (konto ${r.data.user || "Admin"}). Hasło jest losowe; nowe dostaje dopiero nowa instancja (zmiana klucza albo portu).`));
    password.hidden = false;
    showPassword.textContent = "Ukryj hasło";
  });
  body.append(el("div", { class: "s6 proc-live" }, facts, licence, cpu,
    el("div", { class: "proc-actions" }, openWeb, showPassword, savePreset, restart), password, note));

  const update = (lst) => {
    const lp = lst?.processing;
    const on = !!lst?.enabled;
    const shown = L.processingState(lp, on);
    const up = on && lp?.enabled && (lp.state === "running" || lp.state === "bypass");
    webUrl = on ? L.webUiUrl(lp) : "";
    const warn = L.licenceWarning(on ? lp : null);
    const local = L.isLocalHost(location.hostname);
    const cpuWarn = L.cpuWarning(on ? lp : null);
    const rows = [
      ["Stan", lp?.state === "running" ? "działa"
        : warn ? lp.reason || shown.text  // the features are in the warning below
          : (shown.title || shown.text) + (on && lp?.reason_code === "too_slow" && lp.retry_in_s >= 0 ? ` (ponowna próba za ${L.fmtWait(lp.retry_in_s)})` : "")],
      ...(on && lp?.state === "running" && L.processedInputsText(lp) ? [["Przetwarza", L.processedInputsText(lp).replace(/^przetwarza: /, "")]] : []),
      ["Procesor", on && lp?.state === "running" ? L.fmtPct(lp.cpu_pct) + (cpuWarn ? ` — ponad ${L.CPU_WARN_PCT} %` : "") : "—"],
      ["Opóźnienie", up && lp.latency_ms > 0 ? L.fmtMs(lp.latency_ms) : "—"],
      ["Interfejs WWW", webUrl ? `127.0.0.1:${lp.web_port}` : "—"],
      ...(lp?.retries > 0 ? [["Automatyczne ponowienia", L.fmtNum(lp.retries)]] : []),
      ...(lp?.queue_dropped_frames > 0 ? [["Ramki odrzucone w kolejce", L.fmtNum(lp.queue_dropped_frames)]] : []),
    ];
    facts.replaceChildren(...rows.flatMap(([k, v]) => [el("dt", {}, k), el("dd", {}, v)]));
    licence.textContent = warn;
    licence.hidden = !warn;
    cpu.textContent = cpuWarn;
    cpu.hidden = !cpuWarn;
    showPassword.disabled = !webUrl;
    showPassword.title = webUrl ? "Pokazuje hasło, o które pyta interfejs WWW Stereo Tool tej stacji" : "Interfejs WWW działa, gdy działa processing tej stacji";
    if (!webUrl && !password.hidden) { password.replaceChildren(); password.hidden = true; showPassword.textContent = "Pokaż hasło"; }
    openWeb.disabled = !webUrl || !local;  // 127.0.0.1 of another computer is not the encoder
    openWeb.title = !local ? "Interfejs WWW Stereo Tool otwiera się tylko na komputerze z usługą"
      : webUrl ? `Otwiera ${webUrl} w nowej karcie` : "Interfejs WWW działa, gdy działa processing tej stacji";
    savePreset.disabled = !up || state.savePresetFor === sid;
    restart.disabled = !(on && lp?.enabled && lp.state !== "off");
    const port = webUrl ? `127.0.0.1:${lp.web_port}` : "127.0.0.1";
    note.textContent = L.isLocalHost(location.hostname)
      ? `Interfejs WWW Stereo Tool (${port}) działa tylko na tym komputerze.`
      : `Interfejs WWW Stereo Tool (${port}) działa tylko na komputerze z usługą Bounce Encoder: otwórz go tam, np. przez pulpit zdalny.`;
  };
  state.procView = { id: sid, update };
  update(state.live?.stations.find((x) => x.id === sid));
  return block;
}

// ---- presets dialog
async function openPresets() {
  $("#presets-error").hidden = true;
  renderPresets();
  if (!$("#dlg-presets").open) $("#dlg-presets").showModal();
  try {
    await loadStereoTool();
  } catch (e) {
    if (e instanceof AuthRequired) return;
  }
  renderPresets();
  renderProcessing();
}
$("#open-presets").addEventListener("click", openPresets);
$("#edit-presets").addEventListener("click", openPresets);

function presetsError(list) {
  $("#presets-error").replaceChildren(...list.map((m) => el("li", {}, m)));
  $("#presets-error").hidden = !list.length;
}

function renderPresets() {
  const st = state.st;
  const lim = st?.limits || { max_presets: 64, max_preset_bytes: LIM.presetMaxBytes };
  const presets = st?.presets || [];
  setLibraryText($("#presets-library"), libraryState());
  $("#presets-count").textContent = st ? `${presets.length} z ${lim.max_presets}` : "";
  $("#presets-max").textContent = String(lim.max_presets);
  $("#presets-max-size").textContent = megabytes(lim.max_preset_bytes);
  $("#presets-upload").disabled = !st || presets.length >= lim.max_presets;
  $("#presets-upload").title = st && presets.length >= lim.max_presets ? `Najwyżej ${lim.max_presets} ${L.plural(lim.max_presets, "preset", "presety", "presetów")}: usuń niepotrzebny` : "";
  const retry = $("#presets-retry");
  if (state.retryUpload) {
    const f = state.retryUpload;
    retry.replaceChildren(`Sesja wygasła podczas wgrywania „${f.name}”: preset nie został wgrany. `,
      el("button", { type: "button", class: "mini", dataset: { icon: "upload" }, onclick: () => uploadFromDialog(f) }, "Wgraj ponownie"),
      el("button", { type: "button", class: "mini", onclick: () => { state.retryUpload = null; renderPresets(); } }, "Pomiń"));
  }
  retry.hidden = !state.retryUpload;
  const rows = presets.map((x) => {
    const users = (x.used_by || []).map((u) => `„${u.name || u.id}”`).join(", ");
    return el("tr", {},
      el("td", { class: "name", title: x.name }, x.name),
      el("td", { class: "num" }, L.fmtBytes(x.bytes)),
      el("td", { class: "users", title: users }, users || "—"),
      el("td", { class: "acts" },
        el("button", { type: "button", class: "mini", dataset: { icon: "download" }, "aria-label": `Pobierz ${x.name}`, onclick: () => downloadPreset(x.name) }, "Pobierz"),
        el("button", { type: "button", class: "mini danger", dataset: { icon: "trash" }, "aria-label": `Usuń ${x.name}`, disabled: !!users,
          title: users ? `Używany przez ${users}: wybierz w tych stacjach inny preset` : "", onclick: () => deletePreset(x.name) }, "Usuń")));
  });
  if (!rows.length) rows.push(el("tr", {}, el("td", { class: "hint", colSpan: 4 },
    !st ? (state.stError ? `Nie można wczytać presetów: ${state.stError}` : "Wczytywanie…")
      : "Brak presetów. „Wgraj preset…” dodaje plik .sts zapisany w Stereo Tool (także na innym komputerze).")));
  $("#preset-rows").replaceChildren(...rows);
}

function readBase64(file) {
  return new Promise((resolve, reject) => {
    const r = new FileReader();
    r.onload = () => resolve(String(r.result).slice(String(r.result).indexOf(",") + 1));  // "data:…;base64,<data>"
    r.onerror = () => reject(r.error);
    r.readAsDataURL(file);
  });
}

// Uploads a .sts file under a name the server accepts: { ok, name, renamed } or { ok: false, error }.
// An expired session (401, also for a big file) shows the login; the file is offered again after it.
async function uploadPreset(file) {
  const max = state.st?.limits?.max_preset_bytes || LIM.presetMaxBytes;
  if (!file.size) return { ok: false, error: `plik „${file.name}” jest pusty` };
  if (file.size > max) return { ok: false, error: `plik „${file.name}” jest za duży (najwyżej ${megabytes(max)})` };
  const name = L.presetUploadName(file.name);
  const why = L.presetNameError(name);
  if (why) return { ok: false, error: why };
  let data;
  try {
    data = await readBase64(file);
  } catch {
    return { ok: false, error: `nie można odczytać pliku „${file.name}”` };
  }
  let r;
  try {
    r = await api("/api/stereotool/presets", { method: "POST", body: JSON.stringify({ name, data_base64: data }) });
  } catch (e) {
    if (e instanceof AuthRequired) { state.retryUpload = file; state.reopenPresets = true; }
    throw e;
  }
  if (!r.ok) return { ok: false, error: r.data?.error || `HTTP ${r.status}` };
  state.retryUpload = null;
  if (state.st) state.st.presets = r.data.presets;
  return { ok: true, name: r.data.preset.name, renamed: r.data.preset.name !== file.name };
}

async function uploadFromDialog(file) {
  presetsError([]);
  $("#presets-upload").disabled = true;
  let r;
  try {
    r = await uploadPreset(file);
  } catch (e) {
    if (e instanceof AuthRequired) return;
    r = { ok: false, error: "brak połączenia z usługą" };
  } finally {
    $("#presets-upload").disabled = false;
  }
  if (!r.ok) {
    presetsError([`Preset nie został wgrany: ${r.error}`]);
    renderPresets();
    return;
  }
  toast(r.renamed ? `Wgrano preset „${file.name}” jako „${r.name}”` : `Wgrano preset „${r.name}”`);
  renderPresets();
  renderProcessing();
}

$("#presets-upload").addEventListener("click", () => $("#presets-file").click());
$("#presets-file").addEventListener("change", () => {
  const f = $("#presets-file").files[0];
  $("#presets-file").value = "";
  if (f) uploadFromDialog(f);
});

async function downloadPreset(name) {
  presetsError([]);
  const r = await api(`/api/stereotool/presets/${encodeURIComponent(name)}`).catch((e) => {
    if (e instanceof AuthRequired) throw e;
    return { ok: false, data: { error: "brak połączenia z usługą" } };
  });
  if (!r.ok) { presetsError([`Nie można pobrać presetu „${name}”: ${r.data?.error || `HTTP ${r.status}`}`]); return; }
  const bin = atob(r.data.data_base64);
  const bytes = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; ++i) bytes[i] = bin.charCodeAt(i);
  const url = URL.createObjectURL(new Blob([bytes], { type: "application/octet-stream" }));
  const a = el("a", { href: url, download: r.data.name, hidden: true });
  document.body.append(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 30000);
}

async function deletePreset(name) {
  presetsError([]);
  if (!(await confirmDialog(`Usunąć preset „${name}”?`, "Plik presetu zostanie usunięty z usługi. Tego nie można cofnąć.", "Usuń preset"))) return;
  let r;
  try {
    r = await api(`/api/stereotool/presets/${encodeURIComponent(name)}`, { method: "DELETE" });
  } catch (e) {
    if (!(e instanceof AuthRequired)) toast(`Brak połączenia z usługą: preset „${name}” nie został usunięty`, "err");
    return;
  }
  if (!r.ok) { presetsError([`Nie usunięto presetu „${name}”: ${r.data?.error || `HTTP ${r.status}`}`]); return; }
  if (state.st) state.st.presets = r.data.presets;
  toast(`Usunięto preset „${name}”`);
  renderPresets();
  renderProcessing();
}

// ---- save the running settings as a preset, restart
function openSavePreset(sid) {
  const i = state.config.stations.findIndex((x) => x.id === sid);
  if (i < 0) return;
  $("#save-preset-station").textContent = stationLabel(state.config.stations[i], i);
  $("#save-preset-name").value = "";
  $("#save-preset-use").checked = true;
  $("#save-preset-error").hidden = true;
  $("#save-preset-ok").disabled = false;
  $("#save-preset-ok").textContent = "Zapisz preset";
  $("#dlg-save-preset").dataset.station = sid;
  $("#dlg-save-preset").showModal();
  $("#save-preset-name").focus();
}

function savePresetError(list) {
  $("#save-preset-error").replaceChildren(...list.map((m) => el("li", {}, m)));
  $("#save-preset-error").hidden = !list.length;
}

$("#save-preset-form").addEventListener("submit", async (e) => {
  e.preventDefault();
  const sid = $("#dlg-save-preset").dataset.station;
  if (state.savePresetFor) return;  // one save at a time
  const name = L.withSts($("#save-preset-name").value);
  const why = name ? L.presetNameError(name) : "wpisz nazwę presetu";
  if (why) { savePresetError([why]); $("#save-preset-name").focus(); return; }
  savePresetError([]);
  const use = $("#save-preset-use").checked;
  state.savePresetFor = sid;
  $("#save-preset-ok").disabled = true;
  $("#save-preset-ok").textContent = "Zapisywanie…";
  let r;
  try {
    r = await api(`/api/stations/${encodeURIComponent(sid)}/processing/save-preset`, { method: "POST", body: JSON.stringify({ name }) });
  } catch (err) {
    if (!(err instanceof AuthRequired)) savePresetError(["Brak połączenia z usługą: preset nie został zapisany"]);
    return;
  } finally {
    state.savePresetFor = null;
    $("#save-preset-ok").disabled = false;
    $("#save-preset-ok").textContent = "Zapisz preset";
    applyLive();
  }
  if (!r.ok) { savePresetError([r.data?.error || `Błąd zapisu (HTTP ${r.status})`]); return; }
  $("#dlg-save-preset").close();
  if (state.st) state.st.presets = r.data.presets;
  toast(`Zapisano preset „${r.data.preset.name}”`);
  if (use && state.editId === sid && state.draft?.processing) {
    state.draft.processing.preset = r.data.preset.name;
    markDirty();
    toast("Zapisz stację, aby używała nowego presetu także po ponownym uruchomieniu", "warn");
  }
  renderProcessing();
  if ($("#dlg-presets").open) renderPresets();
});

async function restartProcessing(sid) {
  const i = state.config.stations.findIndex((x) => x.id === sid);
  if (i < 0) return;
  const label = stationLabel(state.config.stations[i], i);
  if (!(await confirmDialog(`Uruchomić ponownie processing stacji „${label}”?`,
    "Stereo Tool uruchomi się od nowa z presetem stacji: zmiany z interfejsu WWW, których nie zapisano jako preset, przepadną. Do czasu uruchomienia stacja nadaje sygnał bez processingu.",
    "Uruchom ponownie"))) return;
  let r;
  try {
    r = await api(`/api/stations/${encodeURIComponent(sid)}/processing/restart`, { method: "POST" });
  } catch (e) {
    if (!(e instanceof AuthRequired)) toast("Brak połączenia z usługą: processing nie został uruchomiony ponownie", "err");
    return;
  }
  if (!r.ok) { toast(r.data?.error || `Nie można uruchomić ponownie processingu (HTTP ${r.status})`, "err"); return; }
  toast(`Processing stacji „${label}” uruchamia się ponownie`);
}

// ---------------------------------------------------------------- global settings
async function openSettings() {
  const r = await api("/api/interfaces");
  const ifs = r.ok ? r.data : [];
  const c = state.config;
  const opts = [el("option", { value: "" }, "automatycznie (pierwsza karta z adresem IPv4)"),
    ...ifs.filter((i) => i.ipv4).map((i) => el("option", { value: i.ipv4 }, `${i.ipv4} · ${i.description || i.name}${i.up ? "" : " (rozłączona)"}`))];
  // the configured address stays selectable even when no interface has it now (or it is loopback)
  if (c.interface_ip && !ifs.some((i) => i.ipv4 === c.interface_ip)) opts.push(el("option", { value: c.interface_ip }, `${c.interface_ip} (obecne ustawienie)`));
  $("#set-iface").replaceChildren(...opts);
  $("#set-iface").value = c.interface_ip;
  $("#set-domain").value = c.ptp_domain;
  const net = L.networkSettingsDefaults(c);
  $("#set-role").replaceChildren(...L.PTP_ROLES.map((r) => el("option", { value: r.value }, r.label)));
  $("#set-role").value = net.ptp_role;
  $("#set-prio1").value = net.ptp_priority1;
  $("#set-prio2").value = net.ptp_priority2;
  renderSettingsRole();
  $("#set-icecast-iface").replaceChildren(...L.interfaceOptions(ifs, net.icecast_interface_ip, L.ICECAST_IFACE_AUTO)
    .map((o) => el("option", { value: o.value }, o.label)));
  $("#set-icecast-iface").value = net.icecast_interface_ip;
  $("#set-port").value = c.http_port;
  $("#set-bind-mode").replaceChildren(...L.PANEL_BIND_CHOICES.map((o) => el("option", { value: o.value }, o.label)));
  $("#set-bind-mode").value = L.panelBindChoice(c);
  $("#set-bind").value = c.http_bind;
  $("#set-bind-now").textContent = L.panelAddressesText(state.live?.panel);
  renderSettingsBind();
  $("#set-st-port").min = LIM.webPortBaseMin;
  $("#set-st-port").max = LIM.webPortBaseMax;
  $("#set-st-port").value = c.stereotool_web_port_base;
  $("#set-meter-ref").value = c.meter_reference_dbfs ?? -9;
  $("#set-st-key").value = "";  // never pre-filled: the key is write-only
  state.settingsKeyClear = false;
  renderSettingsKey();
  $("#set-error").hidden = true;
  $("#dlg-settings").showModal();
}
$("#open-settings").addEventListener("click", openSettings);

// The hint and the warning of the PTP role, and the priority fields (off for "tylko slave").
function renderSettingsRole() {
  const role = $("#set-role").value;
  $("#set-role-hint").textContent = L.ptpRoleHint(role);
  $("#set-role-hint").classList.toggle("warn-text", role === "preferred");
  const warning = L.ptpRoleWarning(role, $("#set-iface").value === "");
  $("#set-role-warning").textContent = warning;
  $("#set-role-warning").hidden = !warning;
  $("#set-prio1").disabled = $("#set-prio2").disabled = !L.ptpPrioritiesEnabled(role);
}
// The text field of „inny adres” and the warning of „karta sieciowa Icecast” with the card on „automatycznie”.
function renderSettingsBind() {
  const choice = $("#set-bind-mode").value;
  $("#set-bind").hidden = choice !== "custom";
  const warning = L.panelBindWarning(choice, $("#set-icecast-iface").value);
  $("#set-bind-warning").textContent = warning;
  $("#set-bind-warning").hidden = !warning;
}
$("#set-bind-mode").addEventListener("change", renderSettingsBind);
$("#set-icecast-iface").addEventListener("change", renderSettingsBind);
$("#set-iface").addEventListener("change", renderSettingsRole);  // the warning asks for a card by hand while it is "automatycznie"
$("#set-role").addEventListener("change", () => {
  $("#set-prio1").value = L.priority1ForRole($("#set-role").value, $("#set-prio1").value);  // the text: empty = unset, never 0
  renderSettingsRole();
});

// The default Stereo Tool key: write-only ("" = keep), "Usuń klucz" sends stereotool_default_key_clear.
function renderSettingsKey() {
  const set = !!state.config.stereotool_default_key_set;
  const clearing = state.settingsKeyClear;
  const key = $("#set-st-key"), btn = $("#set-st-key-clear");
  key.disabled = clearing;
  if (clearing) key.value = "";
  key.placeholder = clearing ? "klucz zostanie usunięty po zapisaniu" : set ? "zapisany (puste = bez zmian)" : "wklej klucz licencji (z nawiasami < >)";
  btn.hidden = !set;
  btn.textContent = clearing ? "Zachowaj klucz" : "Usuń klucz";
  btn.dataset.icon = clearing ? "undo" : "trash";
  $("#set-st-key-hint").textContent = clearing
    ? "Domyślny klucz zostanie usunięty po zapisaniu; stacje bez własnego klucza nie będą mogły używać processingu."
    : "Dla stacji z processingiem bez własnego klucza. Klucz nie jest nigdy wyświetlany.";
}
$("#set-st-key-clear").addEventListener("click", () => { state.settingsKeyClear = !state.settingsKeyClear; renderSettingsKey(); });
$("#dlg-settings").addEventListener("close", () => { $("#set-st-key").value = ""; });

// Shows the errors of a refused save, scrolls them into view and focuses the first field that
// the server names (issue.field) when the settings form has a control for it.
function showSettingsErrors(messages, fields = []) {
  $("#set-error").replaceChildren(...messages.map((m) => el("li", {}, m)));
  $("#set-error").hidden = false;
  $("#set-error").scrollIntoView({ block: "nearest" });
  for (const f of fields) {
    const sel = L.settingsFieldControl(f);
    const ctl = sel && $(sel);
    if (!ctl) continue;
    // a disabled priority field (role "tylko slave") cannot take the focus: show the role instead
    (ctl.disabled && f.startsWith("ptp_priority") ? $("#set-role") : ctl).focus();
    break;
  }
}

$("#settings-form").addEventListener("submit", async (e) => {
  e.preventDefault();
  const c = state.config;
  const net = L.ptpSettingsCheck({ role: $("#set-role").value, prio1: $("#set-prio1").value, prio2: $("#set-prio2").value });
  if (net.errors.length) {
    showSettingsErrors(net.errors, [!L.checkPtpPriority($("#set-prio1").value, "").ok ? "ptp_priority1" : "ptp_priority2"]);
    return;
  }
  const next = {
    interface_ip: $("#set-iface").value,
    ptp_domain: Math.trunc(L.parseNumber($("#set-domain").value)),
    ...net.values,
    icecast_interface_ip: $("#set-icecast-iface").value,
    ...L.panelBindValues($("#set-bind-mode").value, $("#set-bind").value, c),
    http_port: Math.trunc(L.parseNumber($("#set-port").value)),
    stereotool_web_port_base: Math.trunc(L.parseNumber($("#set-st-port").value)),
    meter_reference_dbfs: Math.trunc(L.parseNumber($("#set-meter-ref").value)),
  };
  // a save sends every field of the form (rule R4); nothing is saved when nothing changed
  const was = { ...c, ...L.networkSettingsDefaults(c) };
  const changed = Object.entries(next).some(([k, v]) => v !== was[k]);
  const body = { ...next };
  const keyText = $("#set-st-key").value;
  if (state.settingsKeyClear) {
    body.stereotool_default_key_clear = true;
  } else if (keyText.trim()) {
    const why = L.keyShapeError(keyText);
    if (why) {
      showSettingsErrors([`Domyślny klucz Stereo Tool ${why}`], ["stereotool_default_key"]);
      return;
    }
    body.stereotool_default_key = keyText.trim();
  }
  if (!changed && !keyText.trim() && !state.settingsKeyClear) { $("#dlg-settings").close(); return; }
  body.meter_reference_dbfs = next.meter_reference_dbfs;  // always sent with a save, like every other field of a record
  for (const k of ["ptp_domain", "http_port", "stereotool_web_port_base"]) if (k in body && Number.isNaN(body[k])) body[k] = -1;  // the server names the field
  if (Number.isNaN(body.meter_reference_dbfs)) body.meter_reference_dbfs = 1;  // out of range (-24 to 0): the server names the field
  $("#set-st-key").value = "";  // not left in a submitted form (password managers); the shape was checked above
  const r = await api("/api/config", { method: "PUT", body: JSON.stringify(body) });
  if (!r.ok) {
    const list = r.data?.issues?.length ? r.data.issues.map((x) => x.message) : [r.data?.error || "Błąd zapisu"];
    showSettingsErrors(list, (r.data?.issues || []).map((x) => x.field));
    return;
  }
  $("#dlg-settings").close();
  adoptConfig(r.data);
  toast("Zapisano ustawienia");
  if (state.draft) renderProcessing();  // the default key hints of the editor
});

// ---------------------------------------------------------------- export and import of the configuration (Bounce Encoder 1.4)
function updateExportWarning() {
  const w = $("#export-warning");
  w.textContent = $("#export-secrets").checked ? L.EXPORT_SECRETS_WARNING : "";
  w.hidden = !$("#export-secrets").checked;
}

$("#open-export").addEventListener("click", () => {
  $("#export-secrets").checked = false;
  updateExportWarning();
  exportError("");
  $("#export-ok").disabled = false;
  $("#dlg-export").showModal();
});
$("#export-secrets").addEventListener("change", updateExportWarning);

function exportError(message) {
  $("#export-error").replaceChildren(...(message ? [el("li", {}, message)] : []));
  $("#export-error").hidden = !message;
}

$("#export-form").addEventListener("submit", async (e) => {
  e.preventDefault();
  const secrets = $("#export-secrets").checked;
  exportError("");
  $("#export-ok").disabled = true;
  try {
    const res = await fetch(`/api/config/export?secrets=${secrets ? 1 : 0}`, { credentials: "same-origin" });
    if (res.status === 401) { showAuth(); return; }
    if (!res.ok) {
      let message = `Nie można pobrać pliku (HTTP ${res.status})`;
      try { message = (await res.json()).error || message; } catch { /* not JSON */ }
      exportError(message);
      return;
    }
    const name = L.exportFileName(res.headers.get("Content-Disposition"));
    const url = URL.createObjectURL(await res.blob());
    const link = el("a", { href: url, download: name, hidden: true });
    document.body.append(link);
    link.click();
    link.remove();
    setTimeout(() => URL.revokeObjectURL(url), 2000);
    $("#dlg-export").close();
    toast(secrets ? `Pobrano „${name}” z hasłami i kluczami: chroń plik jak hasło` : `Pobrano „${name}” (bez haseł i kluczy)`, secrets ? "warn" : "ok");
  } catch {
    exportError("Brak połączenia z usługą: plik nie został pobrany");
  } finally {
    $("#export-ok").disabled = false;
  }
});

// The import dialog: a preview of the chosen file (a dry run, nothing is saved), then the import.
// mode: "loading" | "preview" | "failed" | "importing" | "retry" | "done"
function showImport({ mode, intro, lines = [] }) {
  const busy = mode === "loading" || mode === "importing";
  state.importBusy = busy;
  $("#import-intro").textContent = intro;
  $("#import-lines").replaceChildren(...lines.map((l) => el("li", { class: `il ${l.kind}` },
    el("span", { class: `dot ${l.kind === "warn" ? "warn" : l.kind === "err" ? "err" : ""}`, "aria-hidden": "true" }),
    el("span", { class: "txt" }, l.text))));
  $("#import-ok").hidden = mode === "done" || mode === "failed";
  $("#import-ok").disabled = mode !== "preview" && mode !== "retry";
  $("#import-ok").textContent = mode === "importing" ? "Importowanie…" : "Importuj";
  $("#import-cancel").textContent = mode === "done" ? "Zamknij" : mode === "failed" ? "Zamknij" : "Anuluj";
  $("#import-cancel").disabled = busy;
  $("#import-cancel").classList.toggle("primary", mode === "done" || mode === "failed");
  $("#import-cancel").classList.toggle("ghost", mode !== "done" && mode !== "failed");
  if (!$("#dlg-import").open) $("#dlg-import").showModal();
}

const IMPORT_INTRO = "Import zastąpi całą konfigurację tego komputera. Poprzednia zostanie zapisana w kopii zapasowej obok pliku konfiguracji. Hasło do panelu zostaje bez zmian.";

// A failed call as error lines: the preview shape ({ errors }) or a plain { error }. The rest of a
// refused preview (what would change) is not shown: it will not happen.
function importFailure(r) {
  return L.importErrors(r.status, r.data).map((text) => ({ kind: "err", text }));
}

async function startImport(file) {
  $("#import-file").textContent = file.name;
  state.importText = "";
  showImport({ mode: "loading", intro: "Sprawdzanie pliku…" });
  if (file.size > LIM.importMaxBytes) {
    showImport({ mode: "failed", intro: "Tego pliku nie można zaimportować.", lines: [{ kind: "err", text: "Plik jest za duży (najwyżej 1 MB): to nie wygląda na plik konfiguracji." }] });
    return;
  }
  let text;
  try {
    text = await file.text();
    JSON.parse(text);
  } catch {
    showImport({ mode: "failed", intro: "Tego pliku nie można zaimportować.", lines: [{ kind: "err", text: "To nie jest plik JSON z konfiguracją Bounce Encoder." }] });
    return;
  }
  let r;
  try {
    r = await api("/api/config/import?dry_run=1", { method: "POST", body: text });
  } catch (e) {
    if (!(e instanceof AuthRequired)) showImport({ mode: "failed", intro: "Tego pliku nie można sprawdzić.", lines: [{ kind: "err", text: "Brak połączenia z usługą." }] });
    return;
  }
  if (!r.ok || !r.data?.ok) {
    showImport({ mode: "failed", intro: "Tego pliku nie można zaimportować.", lines: importFailure(r) });
    return;
  }
  state.importText = text;
  showImport({ mode: "preview", intro: IMPORT_INTRO, lines: L.importPreviewLines(r.data) });
}

$("#open-import").addEventListener("click", () => $("#import-file-input").click());
$("#import-file-input").addEventListener("change", () => {
  const f = $("#import-file-input").files[0];
  $("#import-file-input").value = "";
  if (f) startImport(f);
});

$("#import-cancel").addEventListener("click", () => { if (!state.importBusy) $("#dlg-import").close(); });
$("#dlg-import").addEventListener("cancel", (e) => { if (state.importBusy) e.preventDefault(); });  // Escape does not interrupt a running import
$("#dlg-import").addEventListener("close", () => { state.importText = ""; state.importBusy = false; });  // the file may hold passwords: not kept

$("#import-form").addEventListener("submit", async (e) => {
  e.preventDefault();
  if (state.importBusy || !state.importText) return;
  showImport({ mode: "importing", intro: "Importowanie konfiguracji…", lines: [] });
  let r;
  try {
    r = await api("/api/config/import", { method: "POST", body: state.importText });
  } catch (err) {
    if (!(err instanceof AuthRequired)) showImport({ mode: "retry", intro: "Import nie udał się.", lines: [{ kind: "err", text: "Brak połączenia z usługą: nie wiadomo, czy konfiguracja została zmieniona. Odśwież panel i sprawdź stacje." }] });
    return;
  }
  if (!r.ok || !r.data?.ok) {
    showImport({ mode: "retry", intro: "Import nie udał się: konfiguracja nie została zmieniona.", lines: importFailure(r) });
    return;
  }
  const lines = L.importPreviewLines(r.data, { done: true });
  if (r.data.backup) lines.unshift({ kind: "info", text: `Kopia poprzedniej konfiguracji: ${r.data.backup} (obok pliku konfiguracji na komputerze z usługą).` });
  state.importText = "";  // applied: the file text (it may hold passwords) is not kept
  showImport({ mode: "done", intro: "Konfiguracja została zaimportowana i zastosowana.", lines });
  $("#dlg-settings").close();
  toast(r.data.backup ? `Zaimportowano konfigurację; kopia poprzedniej: ${r.data.backup}` : "Zaimportowano konfigurację");
  await loadConfig().catch(() => {});
});

// ---------------------------------------------------------------- live feed
const PTP_LABELS = {
  locked: ["zsynchronizowany", "ok"],
  holdover: ["holdover", "warn"],
  listening: ["synchronizacja…", "warn"],
  freerun: ["zegar własny", "warn"],
  disabled: ["wyłączony", "warn"],
};

function ptpText(p) {
  if (L.ptpRoleStatus(p).isMaster) return "master: ten komputer";
  if (p.state === "locked") return `zsynchronizowany z ${p.master || "?"}`;
  if (p.state === "freerun") return "brak mastera PTP: zegar tego komputera (free-run)";
  return (PTP_LABELS[p.state] || ["?"])[0];
}

function applyLive() {
  const live = state.live;
  if (!live || !state.config) return;
  const ptpRole = L.ptpRoleStatus(live.ptp);
  const [ptpLabel, ptpKind] = ptpRole.isMaster ? ["master", "ok"] : PTP_LABELS[live.ptp.state] || ["?", "err"];
  setPill("#pill-ptp", ptpLabel, ptpKind, `Zegar PTP: ${ptpText(live.ptp)}\nRola: ${ptpRole.roleLabel}${live.ptp.error ? `\n${live.ptp.error}` : ""}`);
  setPill("#pill-iface", live.interface_ip || "brak", null);
  let inOn = 0, inAll = 0, strOn = 0, strAll = 0;
  const stations = new Map(live.stations.map((s) => [s.id, s]));
  for (const st of live.stations) {
    if (!st.running) continue;
    for (const i of st.inputs) if (i.enabled) { ++inAll; inOn += i.signal ? 1 : 0; }
    for (const s of st.streams) if (s.enabled) { ++strAll; strOn += s.state === "streaming" ? 1 : 0; }
  }
  setPill("#pill-inputs", `${inOn}/${inAll}`, inAll ? (inOn === inAll ? "ok" : "warn") : null, "Wejścia AES67 z sygnałem / włączone (stacje działające)");
  setPill("#pill-streams", `${strOn}/${strAll}`, strAll ? (strOn === strAll ? "ok" : "warn") : null, "Strumienie, które nadają / włączone (stacje działające)");
  setPill("#stat-uptime", L.fmtUptime(live.uptime_s), null);

  for (const box of $$("[data-meter]")) {
    const [kind, sid, x] = box.dataset.meter.split(":");
    const st = stations.get(sid);
    const item = kind === "st" ? st : kind === "in" ? st?.inputs[Number(x)] : kind === "ice" ? st?.icecast_input : st?.streams.find((s) => s.id === x);
    setMeter(box, item?.peak_db);
  }
  for (const box of $$("[data-state]")) {
    const [kind, sid, x] = box.dataset.state.split(":");
    const st = stations.get(sid);
    const on = !!st?.enabled;
    setState(box, kind === "st" ? L.stationState(st)
      : kind === "in" ? L.inputState(st?.inputs[Number(x)], on)
        : kind === "proc" ? L.processingState(st?.processing, on)
          : kind === "a67" ? aes67State(st)
          : kind === "src" ? L.sourceStateText(st)
          : kind === "ice" ? L.icecastState(st?.icecast_input, on)
          : L.streamState(st?.streams.find((s) => s.id === x), on), kind === "str");
  }
  // processing: the rows of the station list, the editor's block and the library line
  for (const td of $$("[data-procset]")) {
    const st = stations.get(td.dataset.procset);
    const lp = st?.enabled ? st.processing : null;
    const cpuWarn = L.cpuWarning(lp);
    td.textContent = L.processingSetText(lp);
    td.title = L.processingSetTitle(lp);
    td.classList.toggle("warn-text", !!cpuWarn);
  }
  for (const td of $$("[data-procaddr]")) {
    const st = stations.get(td.dataset.procaddr);
    const url = st?.enabled ? L.webUiUrl(st.processing) : "";
    td.textContent = url ? `127.0.0.1:${st.processing.web_port}` : "—";
    td.title = url ? `Interfejs WWW Stereo Tool: ${url} (tylko na komputerze z usługą)` : "";
  }
  for (const b of $$("[data-aes67badge]")) {
    const st = stations.get(b.dataset.aes67badge);
    const v = st?.enabled ? st.aes67 : null;
    const kind = L.aes67Dot(v);
    b.classList.remove("on", "warn", "err");
    if (kind !== "off") b.classList.add(kind === "ok" ? "on" : kind);
    b.firstChild.className = `dot ${kind === "ok" ? "on" : kind === "off" ? "" : kind}`;
    b.title = `Wyjście AES67: ${v ? L.aes67StateLabel(v) : "stacja wyłączona"}`;
  }
  // the source of each station in the list: the one that plays, and ZAPAS while it is the backup
  for (const b of $$("[data-srcbadge]")) {
    const st = stations.get(b.dataset.srcbadge);
    const playing = st?.enabled && st.source ? st.source.playing : b.dataset.primary;
    $(".txt", b).textContent = `Źródło: ${L.SOURCE_BADGES[playing] || playing}`;
    b.title = st ? L.sourceStateText(st).text : "Źródło stacji";
  }
  for (const b of $$("[data-backup]")) {
    const st = stations.get(b.dataset.backup);
    const on = !!st?.enabled && !!st.source?.on_backup;
    b.hidden = !on;
    b.title = on ? `Stacja gra z zapasowego źródła${st.source.reason ? `: ${st.source.reason}` : ""}` : "";
  }
  if (state.procView) state.procView.update(stations.get(state.procView.id));
  if (state.aes67View) state.aes67View.update(stations.get(state.aes67View.id));
  setLibraryText($("#proc-library"), live.stereotool);
  if ($("#dlg-presets").open) setLibraryText($("#presets-library"), libraryState());
  for (const span of $$("[data-peak]")) {
    const st = stations.get(span.dataset.peak);
    span.textContent = st ? `${L.fmtPeak(st.peak_db[0])} / ${L.fmtPeak(st.peak_db[1])} dBFS` : "";
    span.title = "Szczyt sumy stacji L / P, dBFS";
  }
  if (parseHash().tab === "stats") renderStats();
  // another tab or computer changed the configuration: reload it (once per new live shape, so a
  // feed that lags behind a save, or never matches, does not cause a stream of reloads)
  const shape = L.stationsShape(live.stations);
  if (shape !== state.reloadedFor && shape !== L.stationsShape(state.config.stations)) {
    state.reloadedFor = shape;
    loadConfig().catch(() => {});
  }
}

function renderStats() {
  const live = state.live;
  if (!live) return;
  const p = live.ptp;
  const ptpRole = L.ptpRoleStatus(p);
  const kv = (dl, rows) => dl.replaceChildren(...rows.flatMap(([k, v]) => [el("dt", {}, k), el("dd", {}, String(v))]));
  const fmtUs = (v) => `${L.fmtNum(v, 1)} µs`;
  kv($("#ptp-kv"), [
    ["Stan", ptpText(p)],
    ["Rola", ptpRole.roleLabel],
    ["Zegar", ptpRole.isMaster ? "PTP (nadaje ten komputer)" : p.free_run ? "własny (free-run)" : "PTP"],
    ["Domena", p.domain],
    ["Grandmaster", ptpRole.isMaster ? L.ptpSelfLabel(p.grandmaster) : p.grandmaster || "—"],
    ["Master", ptpRole.isMaster ? L.ptpSelfLabel(p.master) : p.master || "—"],
    ["Odchyłka", p.has_master ? fmtUs(p.offset_us) : "—"],
    ["Opóźnienie ścieżki", p.has_master ? fmtUs(p.path_delay_us) : "—"],
    ["Korekta częstotliwości", `${L.fmtNum(p.rate_ppm, 3)} ppm`],
    ["Utraty synchronizacji", p.sync_lost],
    ["Korekty skokowe", p.steps],
    ...(p.error ? [["Błąd", p.error]] : []),
  ]);
  const count = (list, f) => list.filter(f).length;
  const streams = live.stations.flatMap((s) => s.streams.map((x) => ({ st: s, s: x })));
  const inputs = live.stations.flatMap((s) => s.inputs.map((x) => ({ st: s, i: x })));
  kv($("#svc-kv"), [
    ["Program", `${live.product} ${live.version}`],
    ["Czas działania", L.fmtUptime(live.uptime_s)],
    ["Karta sieciowa", live.interface_ip || "—"],
    ["Stacje działające", `${count(live.stations, (s) => s.running)} z ${live.stations.length}`],
    ["Wejścia z sygnałem", `${count(inputs, (x) => x.st.running && x.i.enabled && x.i.signal)} z ${count(inputs, (x) => x.st.running && x.i.enabled)}`],
    ["Strumienie nadające", `${count(streams, (x) => x.st.running && x.s.enabled && x.s.state === "streaming")} z ${count(streams, (x) => x.st.running && x.s.enabled)}`],
  ]);
  const num = (v, bad) => el("td", { class: bad ? "bad" : "" }, L.fmtNum(v));
  const name = (st, i) => el("td", { class: "l name" }, st.name || `Stacja ${i + 1}`);
  const stateCell = (s, tally = false) => { const b = stateBox(null); setState(b, s, tally); return el("td", { class: "l" }, b); };
  $("#stats-station-rows").replaceChildren(...live.stations.map((st, i) => el("tr", {},
    name(st, i), stateCell(L.stationState(st)), el("td", { class: "l" }, L.processingStatsText(st.processing, st.enabled)),
    el("td", {}, st.running ? L.fmtUptime(st.uptime_s) : "—"), num(st.skipped_frames, st.skipped_frames > 0))));
  if (!live.stations.length) $("#stats-station-rows").append(el("tr", {}, el("td", { class: "l hint", colSpan: 5 }, "Brak stacji.")));
  const outs = live.stations.map((st, i) => ({ st, i })).filter(({ st }) => st.aes67 && st.aes67.state !== "off");
  $("#stats-aes67-rows").replaceChildren(...outs.map(({ st, i }) => {
    const v = st.aes67;
    return el("tr", {},
      name(st, i), stateCell(aes67State(st)), el("td", { class: "l mono" }, v.address ? `${v.address}:5004` : "—"),
      num(v.packets), num(v.gaps, v.gaps > 0), num(v.send_errors, v.send_errors > 0));
  }));
  if (!outs.length) $("#stats-aes67-rows").append(el("tr", {}, el("td", { class: "l hint", colSpan: 6 }, "Żadna stacja nie nadaje wyjścia AES67.")));
  $("#stats-input-rows").replaceChildren(...live.stations.flatMap((st, i) => st.inputs.map((x, j) => {
    const r = x.rx;
    return el("tr", {},
      name(st, i), el("td", { class: "l" }, x.name || `Wejście ${j + 1}`), el("td", { class: "l mono" }, x.address || "—"),
      num(r.packets), num(r.bytes), num(r.underruns, r.underruns > 0), num(r.overruns, r.overruns > 0), num(r.seq_errors, r.seq_errors > 0),
      el("td", {}, L.fmtNum(r.jitter_ms, 3)), stateCell(L.inputState(x, st.enabled)));
  })));
  if (!inputs.length) $("#stats-input-rows").append(el("tr", {}, el("td", { class: "l hint", colSpan: 10 }, "Brak wejść.")));
  const ices = live.stations.map((st, i) => ({ st, i })).filter(({ st }) => st.icecast_input && st.icecast_input.state !== "off");
  $("#stats-icecast-rows").replaceChildren(...ices.map(({ st, i }) => {
    const ic = st.icecast_input;
    return el("tr", {},
      name(st, i), stateCell(L.icecastState(ic, st.enabled)), el("td", { class: "l" }, L.icecastFormat(ic) || "—"),
      el("td", {}, L.fmtNum(ic.fill_ms)), el("td", {}, L.fmtNum(ic.ratio_ppm, 1)),
      num(ic.reconnects, ic.reconnects > 0), num(ic.overflows, ic.overflows > 0), num(ic.underruns, ic.underruns > 0));
  }));
  if (!ices.length) $("#stats-icecast-rows").append(el("tr", {}, el("td", { class: "l hint", colSpan: 8 }, "Żadna stacja nie ma włączonego wejścia Icecast.")));
  $("#stats-stream-rows").replaceChildren(...live.stations.flatMap((st, i) => st.streams.map((x) => el("tr", {},
    name(st, i),
    el("td", { class: "l" }, L.codec(state.codecs, x.codec)?.lossless ? `${x.codec_label} · ${L.fmtRate(x.sample_rate)}` : `${x.codec_label} · ${x.bitrate_kbps} kb/s · ${L.fmtRate(x.sample_rate)}`),
    el("td", { class: "l mono" }, `${x.host}:${x.port}${x.mount}`),
    stateCell(L.streamState(x, st.enabled), true),
    el("td", {}, L.fmtBytes(x.bytes_sent)), el("td", {}, L.fmtNum(x.kbps, 1)),
    num(x.reconnects, x.reconnects > 0), el("td", { class: x.dropped_bytes > 0 ? "bad" : "" }, L.fmtBytes(x.dropped_bytes)),
    num(x.queue_dropped_frames, x.queue_dropped_frames > 0), num(x.conditioner_dropped_frames, x.conditioner_dropped_frames > 0),
    el("td", {}, x.state === "streaming" ? L.fmtUptime(x.connected_s) : "—")))));
  if (!streams.length) $("#stats-stream-rows").append(el("tr", {}, el("td", { class: "l hint", colSpan: 11 }, "Brak strumieni.")));
}

// The feed ends on logout, session expiry, a password change or a service restart; the browser
// reconnects by itself unless the answer was an error (401): then the login screen or a retry.
function connectLive() {
  stopLive();
  const src = new EventSource("/api/live");
  src.addEventListener("status", (e) => {
    state.live = JSON.parse(e.data);
    applyLive();
  });
  src.onerror = async () => {
    setPill("#pill-ptp", "brak połączenia z usługą", "err");
    if (src.readyState !== EventSource.CLOSED || state.source !== src) return;
    state.source = null;
    try {
      const { data } = await api("/api/auth-state");
      if (!data.logged_in) { showAuth(); return; }
    } catch { /* the service is not answering: try again */ }
    if ($("#app").classList.contains("hidden")) return;
    state.liveRetry = setTimeout(connectLive, 2000);
  };
  state.source = src;
}

// ---------------------------------------------------------------- logs
const LEVELS = { info: "INFO", warning: "OSTRZEŻENIE", error: "BŁĄD" };
async function loadLogs() {
  const { data } = await api("/api/logs");
  $("#log-rows").replaceChildren(...data.slice().reverse().map((e) => el("tr", { class: e.level },
    el("td", { class: "time" }, new Date(e.time_ms).toLocaleString("pl-PL")),
    el("td", { class: "level" }, LEVELS[e.level] || e.level),
    el("td", {}, e.message))));
  if (!data.length) $("#log-rows").append(el("tr", {}, el("td", { class: "hint" }, "Dziennik jest pusty.")));
}
$("#refresh-logs").addEventListener("click", loadLogs);

// ---------------------------------------------------------------- boot
async function boot() {
  ++state.authSeq;  // a showAuth() still waiting for its answers must not bring the login back
  MeterWall.close();
  $("#auth").classList.add("hidden");
  $("#app").classList.remove("hidden");
  const [cfg, codecs] = await Promise.all([api("/api/config"), api("/api/codecs")]);
  state.config = cfg.data;
  state.codecs = codecs.data;
  // after a new login (session expired, service restarted) an open draft stays while its station exists
  if (L.keepDraft(state.editId, state.config.stations) && state.draft) {
    renderEditor();
  } else {
    state.editId = null;
    state.draft = null;
  }
  renderStations();
  renderEditPick();
  connectLive();
  showTab();
  if (state.reopenPresets) {  // the session ended while the presets dialog was open
    state.reopenPresets = false;
    openPresets();
  }
}

(async function init() {
  const { data } = await api("/api/auth-state");
  state.logo = data.logo || null;  // encoder/panel/logo.svg (or logo.png), when the file is bundled
  renderBrand();
  if (data.logged_in) boot();
  else showAuth({ card: false });
})();
