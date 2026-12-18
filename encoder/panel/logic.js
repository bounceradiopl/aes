// SPDX-License-Identifier: GPL-3.0-or-later
// Bounce Encoder web panel: pure helpers without the DOM (formatting, the codec choices from
// /api/codecs, the bitrate hint of spec §8, SDP summary, validation issues, rule E7, Stereo Tool
// processing: key and preset name rules, states). Loaded by the panel before app.js
// (window.EncoderLogic) and by the node tests in tests/panel/ (module.exports).
"use strict";

(function (L) {
  L.LIMITS = {
    stations: 16, inputs: 3, streams: 8,
    gainMin: -60, gainMax: 12, gainStep: 0.5,
    delayMax: 60, delayStep: 0.1,
    latencyMinMs: 1, latencyMaxMs: 1000,
    sdpMaxBytes: 64 * 1024,
    keyMaxChars: 256,           // kMaxStereoToolKeyChars
    presetNameMaxChars: 64,     // kMaxPresetNameChars
    presetMaxBytes: 4 * 1024 * 1024,
    webPortBaseMin: 1024, webPortBaseMax: 65000,
    silenceDbfsMin: -80, silenceDbfsMax: -20,   // source.silence_dbfs
    silenceSMin: 2, silenceSMax: 120,           // source.silence_s
    returnSMin: 2, returnSMax: 600,             // source.return_s
    icecastUrlMaxBytes: 1024,                   // kMaxIcecastUrlBytes
    importMaxBytes: 1024 * 1024,                // POST /api/config/import body limit
  };

  // ---------------------------------------------------------------- formatting (Polish)
  const MINUS = "−";

  L.fmtNum = (v, digits = 0) => {
    const s = Number(v || 0).toLocaleString("pl-PL", { minimumFractionDigits: digits, maximumFractionDigits: digits });
    return s.replace("-", MINUS);
  };

  // A gain: "+3,0 dB", "0,0 dB", "−6,5 dB".
  L.fmtGain = (db) => {
    const v = Number(db || 0);
    return `${v > 0 ? "+" : ""}${L.fmtNum(v, 1)} dB`;
  };

  // A peak level in dBFS; −120 (and anything that low) is silence.
  L.fmtPeak = (db) => (db <= -119.5 ? `${MINUS}∞` : L.fmtNum(db, 1));

  L.fmtDelay = (s) => `${L.fmtNum(s, 1)} s`;

  L.fmtRate = (hz) => `${(Number(hz) / 1000).toLocaleString("pl-PL", { maximumFractionDigits: 2 })} kHz`;

  L.fmtKbps = (v) => `${L.fmtNum(v, 1)} kb/s`;

  L.fmtPct = (v) => `${L.fmtNum(v, 1)} %`;

  L.fmtMs = (v) => `${L.fmtNum(v, 1)} ms`;

  // A wait in whole seconds: "25 s", "2 min 5 s", "10 min".
  L.fmtWait = (s) => {
    const t = Math.max(0, Math.round(Number(s || 0)));
    if (t < 60) return `${t} s`;
    return t % 60 ? `${Math.floor(t / 60)} min ${t % 60} s` : `${t / 60} min`;
  };

  L.fmtBytes = (n) => {
    const v = Number(n || 0);
    if (v < 1000) return `${L.fmtNum(v)} B`;
    if (v < 1e6) return `${L.fmtNum(v / 1e3, 1)} kB`;
    if (v < 1e9) return `${L.fmtNum(v / 1e6, 1)} MB`;
    return `${L.fmtNum(v / 1e9, 2)} GB`;
  };

  const pad2 = (n) => String(n).padStart(2, "0");
  L.pad2 = pad2;

  L.fmtUptime = (s) => {
    const t = Math.max(0, Math.floor(Number(s || 0)));
    const d = Math.floor(t / 86400), h = Math.floor(t % 86400 / 3600), m = Math.floor(t % 3600 / 60);
    return (d ? `${d} d ` : "") + `${pad2(h)}:${pad2(m)}:${pad2(t % 60)}`;
  };

  // A number typed by hand: "2,5" and "2.5" both work, and so does a typographic minus; NaN when
  // empty or not a plain decimal number.
  L.parseNumber = (text) => {
    const s = String(text ?? "").trim().replace(",", ".").replace(MINUS, "-");
    return /^[-+]?(\d+\.?\d*|\.\d+)$/.test(s) ? Number(s) : NaN;
  };

  // A number field's text checked: { ok, value, error } (error in Polish, for the field).
  L.checkNumber = (text, { integer = false } = {}) => {
    const value = L.parseNumber(text);
    if (Number.isNaN(value)) return { ok: false, value, error: integer ? "wpisz liczbę całkowitą" : "wpisz liczbę, np. 2,5" };
    if (integer && !Number.isInteger(value)) return { ok: false, value, error: "wpisz liczbę całkowitą" };
    return { ok: true, value, error: "" };
  };

  // A model value as a number field shows it: a decimal comma, a plain minus (parseNumber reads it back).
  L.numberText = (v) => String(v).replace(".", ",");

  L.plural = (n, one, few, many) => {
    if (n === 1) return one;
    const d = n % 10, t = n % 100;
    return d >= 2 && d <= 4 && (t < 12 || t > 14) ? few : many;
  };

  // ---------------------------------------------------------------- codecs (/api/codecs)
  L.codec = (codecs, id) => (codecs?.codecs || []).find((c) => c.id === id) || null;

  L.codecLabel = (codecs, id) => L.codec(codecs, id)?.label || id;

  L.ratesFor = (codecs, id) => (L.codec(codecs, id)?.rates || []).map((r) => r.sample_rate);

  // The bitrates to offer for a codec at a sample rate, built only from the API (rule E2): the
  // listed steps when the allowed set has gaps (MP3), else min, max and every multiple of 8 in
  // between (any whole value from min to max is valid, so `current` is offered too when it fits).
  L.bitrateChoices = (codecs, id, rate, current) => {
    const info = L.codec(codecs, id);
    if (!info || info.lossless) return [];
    const r = info.rates.find((x) => x.sample_rate === rate);
    if (!r) return [];
    if (Array.isArray(r.steps)) return r.steps.slice();
    const out = new Set([r.min_kbps, r.max_kbps]);
    for (let v = Math.ceil(r.min_kbps / 8) * 8; v <= r.max_kbps; v += 8) out.add(v);
    if (Number.isInteger(current) && current >= r.min_kbps && current <= r.max_kbps) out.add(current);
    return [...out].sort((a, b) => a - b);
  };

  L.nearest = (list, v) => list.reduce((best, x) => (best == null || Math.abs(x - v) < Math.abs(best - v) ? x : best), null);

  // After a codec or sample-rate change: keep the stream on an allowed rate and bitrate.
  L.adjustStream = (codecs, s) => {
    const rates = L.ratesFor(codecs, s.codec);
    if (rates.length && !rates.includes(s.sample_rate))
      s.sample_rate = [44100, 48000].find((r) => rates.includes(r)) || rates[0];
    const choices = L.bitrateChoices(codecs, s.codec, s.sample_rate, s.bitrate_kbps);
    if (choices.length && !choices.includes(s.bitrate_kbps)) s.bitrate_kbps = L.nearest(choices, s.bitrate_kbps);
    return s;
  };

  const inRange = (row, kbps) => (row.min_kbps == null || kbps >= row.min_kbps) && (row.max_kbps == null || kbps <= row.max_kbps);

  // Spec §8: what an AAC bitrate sounds like in MP3 terms ("~128 kb/s"), "" when the table has no row.
  L.mp3Equivalent = (codecs, id, kbps) =>
    (codecs?.mp3_equivalents || []).find((e) => e.codec === id && inRange(e, kbps))?.mp3 || "";

  // The AAC profiles spec §8 recommends for a bitrate.
  L.recommendedCodecs = (codecs, kbps) => (codecs?.recommendations || []).filter((r) => inRange(r, kbps)).map((r) => r.codec);

  // The AAC profiles: the codecs the spec §8 tables of /api/codecs talk about.
  L.aacCodecs = (codecs) => new Set([...(codecs?.recommendations || []), ...(codecs?.mp3_equivalents || [])].map((r) => r.codec));

  // The hint next to the bitrate field of an AAC profile: { mp3, advice, text }; null for any other codec.
  L.bitrateHint = (codecs, id, kbps) => {
    const info = L.codec(codecs, id);
    if (!info || info.lossless || !L.aacCodecs(codecs).has(id)) return null;
    const rec = L.recommendedCodecs(codecs, kbps);
    const advice = rec.length && !rec.includes(id) ? `przy ${kbps} kb/s lepiej: ${rec.map((c) => L.codecLabel(codecs, c)).join(" lub ")}` : "";
    return { mp3: L.mp3Equivalent(codecs, id, kbps), advice, text: codecs?.recommendation_text || "" };
  };

  // The spec §8 table as rows: { aac: "HE-AAC 48–64 kb/s", mp3: "~128 kb/s" }.
  L.equivalentRows = (codecs) => (codecs?.mp3_equivalents || []).map((e) => {
    const range = e.max_kbps == null ? `${e.min_kbps}+` : e.min_kbps === e.max_kbps ? `${e.min_kbps}` : `${e.min_kbps}–${e.max_kbps}`;
    return { aac: `${L.codecLabel(codecs, e.codec)} ${range} kb/s`, mp3: e.mp3 };
  });

  // "brak biblioteki libfdk-aac obok programu" from "kodek AAC-LC niedostępny: brak biblioteki ...".
  L.reasonDetail = (reason) => {
    const i = String(reason || "").indexOf(": ");
    return i >= 0 ? reason.slice(i + 2) : String(reason || "");
  };

  // ---------------------------------------------------------------- SDP
  L.sdpInfo = (sdp) => {
    if (!sdp || !String(sdp).trim()) return null;
    const one = (re) => (sdp.match(re) || [])[1];
    const media = sdp.match(/^m=audio (\d+) /m);
    const rtpmap = sdp.match(/^a=rtpmap:\d+ ([A-Za-z0-9-]+)\/(\d+)(?:\/(\d+))?/m);
    const ptime = one(/^a=ptime:([0-9.]+)/m);
    return {
      name: (one(/^s=(.*)$/m) || "").trim(),
      address: one(/^c=IN IP4 ([0-9.]+)/m) || "",
      port: media ? Number(media[1]) : 0,
      encoding: rtpmap ? rtpmap[1] : "",
      rate: rtpmap ? Number(rtpmap[2]) : 0,
      channels: rtpmap ? Number(rtpmap[3] || 1) : 0,
      ptime: ptime ? Number(ptime) : 0,
    };
  };

  // "239.69.1.10:5004 · L24 · 48 kHz · stereo · 1 ms"
  L.sdpSummary = (info) => {
    if (!info) return "";
    const parts = [];
    if (info.address) parts.push(info.port ? `${info.address}:${info.port}` : info.address);
    if (info.encoding) parts.push(info.encoding);
    if (info.rate) parts.push(L.fmtRate(info.rate));
    if (info.channels) parts.push(info.channels === 1 ? "mono" : info.channels === 2 ? "stereo" : `${info.channels} kan.`);
    if (info.ptime) parts.push(`${info.ptime.toLocaleString("pl-PL", { maximumFractionDigits: 3 })} ms`);
    return parts.join(" · ");
  };

  // ---------------------------------------------------------------- validation issues (400)
  // The server names fields of the whole configuration ("stations[2].streams[0].port"). For the
  // station at `index` they become relative ("streams[0].port"); everything else is general.
  L.mapIssues = (issues, index) => {
    const out = { fields: {}, general: [] };
    const prefix = index == null || index < 0 ? null : `stations[${index}].`;
    for (const x of issues || []) {
      const f = String(x.field || "");
      if (prefix && f.startsWith(prefix)) (out.fields[f.slice(prefix.length)] ||= []).push(x.message);
      else out.general.push(x.message);
    }
    return out;
  };

  // ---------------------------------------------------------------- stream passwords (rule E7)
  // The stored password is kept only when the stream id, host and port are unchanged.
  L.serverChanged = (saved, s) => !!saved &&
    (String(saved.host || "").toLowerCase() !== String(s.host || "").toLowerCase() || Number(saved.port) !== Number(s.port));

  // A stored password that will not be carried over: the user has to type it again.
  L.needsPasswordAgain = (saved, s) => !!saved?.password_set && !s.password && L.serverChanged(saved, s);

  // ---------------------------------------------------------------- the station editor
  // After /api/config was reloaded: what happens to the editor of station `editId`. Unsaved edits
  // and a new station are kept; a clean editor is reopened when its station changed, closed when
  // the station is gone, and otherwise left alone.
  L.editorReload = (editId, dirty, stations, saved) => {
    if (!editId || editId === "new" || dirty) return "keep";
    const fresh = (stations || []).find((s) => s.id === editId);
    if (!fresh) return "close";
    return JSON.stringify(fresh) !== JSON.stringify(saved) ? "reopen" : "keep";
  };

  // After a new login: the open draft stays when its station still exists (or it is a new one).
  L.keepDraft = (editId, stations) => editId === "new" || (!!editId && (stations || []).some((s) => s.id === editId));

  // The draft as compared for "unsaved changes" (what would be sent).
  L.draftJson = (station) => JSON.stringify(L.stationBody(station));

  // The saved station differs from the one the draft was opened from (another panel changed or
  // deleted it).
  L.changedElsewhere = (saved, current) => !!saved && JSON.stringify(saved) !== JSON.stringify(current);

  // Saving this draft renames a running station that has enabled streams: the station name is
  // each stream's Ice-Name, so every one of its streams reconnects (a short break on air).
  L.renameRestartsStreams = (saved, draft) => !!saved && !!draft && saved.enabled && draft.enabled &&
    saved.name !== draft.name && (draft.streams || []).some((s) => s.enabled);

  // The station as the API takes it: panel-only keys (leading "_") and password_set left out.
  // license_key_set is the server's answer only; a typed key ("" = keep) and license_key_clear go through.
  L.stationBody = (station) => {
    const body = JSON.parse(JSON.stringify(station, (k, v) =>
      (k.startsWith("_") || k === "password_set" || k === "license_key_set" ? undefined : v)));
    // Bounce Encoder 1.6: every input is sent with its own processing flag; sources.aes67 is
    // "any input selected" (the server derives it too; a 1.5 encoder reads only this one)
    if (body.processing?.sources && Array.isArray(body.inputs)) {
      const was = body.processing.sources.aes67;
      for (const i of body.inputs) i.processing = L.inputProcessing(i, was);
      body.processing.sources.aes67 = body.inputs.some((i) => i.processing);
    }
    return body;
  };

  // ---------------------------------------------------------------- new items
  // processing (Bounce Encoder 1.6): is the input processed by Stereo Tool. The default depends on
  // the station: selected when every other AES input of it is selected (so "all" stays "all").
  L.newInputProcessing = (station) => (station?.inputs || []).every((i) => !!i.processing);

  L.newInput = (station) => ({ enabled: true, name: "", sdp: "", gain_db: 0, delay_s: 0, latency_us: 5000, meter: false,
    processing: L.newInputProcessing(station) });

  // Is this input processed. Data of a station saved before 1.6 has no flag per input: its inputs
  // are processed when "wejścia AES67" was on (sources.aes67; the server migrates the same way).
  L.inputProcessing = (input, legacyAes67) => (typeof input?.processing === "boolean" ? input.processing : !!legacyAes67);

  L.newStream = (codecs) => {
    const available = (codecs?.codecs || []).filter((c) => c.available);
    const codec = (available.find((c) => c.id === "mp3") || available[0] || { id: "mp3" }).id;
    return L.adjustStream(codecs, {
      enabled: true, codec, bitrate_kbps: 128, sample_rate: 44100, gain_db: 0,
      host: "", port: 8000, mount: "", user: "source", password: "",
    });
  };

  // web_port_slot -1: the server gives a new station the lowest free slot. sources: what the
  // processing runs on (Bounce Encoder 1.4); a station that switches processing on gets the AES67 inputs.
  L.newProcessing = () => ({ enabled: false, sources: { aes67: true, icecast: false }, license_key: "", preset: "", web_port_slot: -1 });

  // The station source (Bounce Encoder 1.4): the main source and the failover thresholds (spec §4).
  L.newSource = () => ({ primary: "aes67", failover: false, silence_dbfs: -50, silence_s: 10, return_s: 10 });

  // The Icecast input of a station (Bounce Encoder 1.4); password "" = keep the stored one (rule E7).
  L.newIcecastInput = () => ({ enabled: false, url: "", user: "", password: "", gain_db: 0, delay_s: 0, meter: false });

  L.newAes67 = () => ({ enabled: false, name: "", address: "", ptime_us: 1000 });

  L.newStation = () => ({ name: "", enabled: true, meter_output: false, inputs: [L.newInput()], streams: [], source: L.newSource(),
    icecast_input: L.newIcecastInput(), processing: L.newProcessing(), aes67_output: L.newAes67() });

  // An older station copy (or one from a server without the 1.4 objects) gets every 1.4 object with
  // its defaults, so the editor always sends the whole station (rule R4). Mutates and returns `st`.
  L.withSourceObjects = (st) => {
    st.source = { ...L.newSource(), ...(st.source || {}) };
    st.icecast_input = { ...L.newIcecastInput(), ...(st.icecast_input || {}) };
    st.processing ||= L.newProcessing();
    st.processing.sources = { aes67: !!st.processing.enabled, icecast: false, ...(st.processing.sources || {}) };
    for (const i of st.inputs || []) i.processing = L.inputProcessing(i, st.processing.sources.aes67);
    return st;
  };

  // The rules the server checks for the source of a draft (spec §4): "icecast" as the main source and
  // the failover need the Icecast input, the failover also an enabled AES67 input.
  L.sourceRules = (st) => {
    const icecast = !!st?.icecast_input?.enabled;
    const aes67 = (st?.inputs || []).some((i) => i.enabled);
    return { icecast, aes67, failover: icecast && aes67 };
  };

  // After a change of the Icecast input or of the AES67 inputs: what the server would refuse is
  // switched back (main source to AES67, failover off). Returns true when something changed.
  L.fixSource = (st) => {
    const r = L.sourceRules(st);
    let changed = false;
    if (st.source.primary === "icecast" && !r.icecast) { st.source.primary = "aes67"; changed = true; }
    if (st.source.failover && !r.failover) { st.source.failover = false; changed = true; }
    return changed;
  };

  // Which sources the processing of a station is set to run on, as text; "" when at least one is.
  // `inputs` (1.6): the station's inputs, each with its own flag; without it the old aes67 switch counts.
  L.processingSourcesWarning = (p, inputs) => {
    const aes = inputs ? inputs.some((i) => L.inputProcessing(i, p?.sources?.aes67)) : !!p?.sources?.aes67;
    return p?.enabled && !aes && !p.sources?.icecast
      ? "Nie wybrano żadnego źródła: processing nie będzie działać, a stacja nadaje sygnał bez niego." : "";
  };

  // The label of an input's processing toggle: „AES 1 · name” (the name as the station list shows it).
  L.processingInputLabel = (input, j) => `AES ${j + 1} · ${input?.name || L.sdpInfo(input?.sdp || "")?.name || `Wejście ${j + 1}`}`;
  // The toggle of a disabled input: saved with the station, but the input does not play (dimmed in the panel).
  L.processingToggleAria = (input, j) => `Przetwarzaj ${L.processingInputLabel(input, j)}${input?.enabled ? "" : " (wyłączone)"}`;
  L.processingToggleTitle = (input) => (input?.enabled ? "" : "Wejście wyłączone — zapisane, ale nie gra");

  // Switching processing on with nothing selected: every AES input (as before 1.6). Returns true when it changed something.
  L.selectAllInputsIfNone = (p, inputs) => {
    if (p.sources.icecast || (inputs || []).some((i) => i.processing)) return false;
    for (const i of inputs || []) i.processing = true;
    p.sources.aes67 = (inputs || []).length > 0;
    return (inputs || []).length > 0;
  };

  // The hint under the "Przetwarzaj:" row: some enabled AES inputs are processed and some are not.
  L.PROCESSING_MIXED_HINT = "Wejścia bez processingu omijają Stereo Tool i grają z tym samym opóźnieniem; zwykle będą cichsze od przetworzonych — ustaw ich gain.";
  L.processingMixedHint = (p, inputs) => {
    if (!p?.enabled) return "";
    const on = (inputs || []).filter((i) => i.enabled);
    const selected = on.filter((i) => L.inputProcessing(i, p.sources?.aes67)).length;
    return selected > 0 && selected < on.length ? L.PROCESSING_MIXED_HINT : "";
  };

  // „przetwarza: AES 1, Icecast” from status processing.processed_inputs; "" when the list is empty or missing.
  L.processedInputsText = (p) => {
    const names = Array.isArray(p?.processed_inputs) ? p.processed_inputs.filter(Boolean) : [];
    return names.length ? `przetwarza: ${names.join(", ")}` : "";
  };

  // ---------------------------------------------------------------- Icecast input address
  // parse_icecast_url of the server: { host, port, path } or { error } (Polish). The messages are the
  // server's, so an address refused here reads the same as one refused by the service.
  const HOST_RE = /^[A-Za-z0-9._-]+$/;
  L.parseIcecastUrl = (url) => {
    const t = String(url ?? "");
    if (!t) return { error: "podaj adres strumienia (np. http://serwer:8000/radio.mp3)" };
    if (new TextEncoder().encode(t).length > L.LIMITS.icecastUrlMaxBytes) return { error: "adres może mieć najwyżej 1024 bajty" };
    if ([...t].some((ch) => ch.charCodeAt(0) <= 0x20 || ch.charCodeAt(0) === 0x7f)) return { error: "adres nie może zawierać spacji ani znaków sterujących" };
    if (/^https:\/\//i.test(t)) return { error: "HTTPS nie jest obsługiwane" };
    if (!/^http:\/\//i.test(t)) return { error: "adres musi zaczynać się od „http://”" };
    const rest = t.slice(7);
    const end = rest.search(/[/?]/);
    const authority = end < 0 ? rest : rest.slice(0, end);
    let path = end < 0 ? "/" : rest.slice(end);
    if (path[0] === "?") path = `/${path}`;
    const badHost = { error: "nieprawidłowa nazwa serwera w adresie (litery, cyfry, „.”, „-” i „_”; login i hasło wpisz w osobnych polach)" };
    if (authority.includes("@")) return badHost;
    let host = authority, port = 80;
    const colon = authority.lastIndexOf(":");
    if (colon >= 0) {
      host = authority.slice(0, colon);
      const digits = authority.slice(colon + 1);
      port = /^[0-9]{1,5}$/.test(digits) ? Number(digits) : 0;
      if (port < 1 || port > 65535) return { error: "port w adresie musi być w zakresie 1–65535" };
    }
    if (!host) return { error: "w adresie brakuje nazwy serwera" };
    if (host.length > 253 || !HOST_RE.test(host)) return badHost;
    return { host, port, path };
  };

  // "" for a usable address, else why not.
  L.icecastUrlError = (url) => L.parseIcecastUrl(url).error || "";

  // The stored Icecast password goes only to the server it was saved for (host without regard to
  // case, and port): true when `url` names another server than `savedUrl`.
  L.icecastServerChanged = (savedUrl, url) => {
    const a = L.parseIcecastUrl(savedUrl), b = L.parseIcecastUrl(url);
    return !(!a.error && !b.error && a.port === b.port && a.host.toLowerCase() === b.host.toLowerCase());
  };

  // A stored Icecast password that will not be carried over: the user has to type it again. Only an
  // address that parses and names another server counts (a half-typed address is not judged yet).
  L.icecastPasswordDropped = (saved, ic) => !!saved?.password_set && !ic.password && !L.parseIcecastUrl(ic.url).error &&
    L.icecastServerChanged(saved.url, ic.url);


  // ---------------------------------------------------------------- AES67 output (Bounce Encoder 1.2)
  L.PTIMES = [[1000, "1 ms"], [1333, "1,333 ms"], [4000, "4 ms"]];

  // The address the service picks when the field is empty: 239.69.110.<web_port_slot + 1>.
  L.aes67DefaultAddress = (slot) => (Number.isInteger(slot) && slot >= 0 && slot < 254 ? `239.69.110.${slot + 1}` : "");

  // "" for an empty field (default address) or an IPv4 address in 239.0.0.0/8.
  L.aes67AddressError = (text) => {
    const t = String(text ?? "").trim();
    if (!t) return "";
    const m = /^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/.exec(t);
    if (m && m.slice(1).every((o) => Number(o) <= 255) && Number(m[1]) === 239) return "";
    return "Adres multicast musi być w zakresie 239.x.x.x (np. 239.69.110.1).";
  };

  // /api/live stations[].aes67 as a short Polish state.
  L.aes67StateLabel = (a) => {
    switch (a?.state) {
      case "sending": return `nadaje · ${a.address}`;
      case "waiting_for_ptp": return a.reason || "czeka na zegar PTP";
      case "holdover": return a.reason || "zegar podtrzymany (brak mastera PTP)";
      case "error": return `błąd: ${a.reason || "nie działa"}`;
      default: return "wyłączone";
    }
  };

  // The dot of that state: ok | warn | err | off (an address conflict is a warning).
  L.aes67Dot = (a) => {
    switch (a?.state) {
      case "sending": return a.conflict ? "warn" : "ok";
      case "waiting_for_ptp": case "holdover": return "warn";
      case "error": return "err";
      default: return "off";
    }
  };

  // ---------------------------------------------------------------- live states (/api/live)
  // { kind: "" | "on" | "warn" | "err", text }: the dot colour and the Polish state (a stream on air
  // also carries its kbps, for the "NA ANTENIE" lamp).
  L.stationState = (st) => {
    if (!st) return { kind: "", text: "—" };
    if (!st.enabled) return { kind: "", text: "wyłączona" };
    if (st.running) return { kind: "on", text: `działa · ${L.fmtUptime(st.uptime_s)}` };
    return { kind: "err", text: "nie działa" };
  };

  L.inputState = (inp, stationOn) => {
    if (!inp) return { kind: "", text: "—" };
    if (!stationOn) return { kind: "", text: "stacja wyłączona" };
    if (!inp.enabled) return { kind: "", text: "wyłączone" };
    if (inp.error) return { kind: "err", text: inp.error };
    if (inp.signal) return { kind: "on", text: "sygnał" };
    return { kind: "err", text: "brak sygnału" };
  };

  L.streamState = (str, stationOn) => {
    if (!str) return { kind: "", text: "—" };
    if (!stationOn) return { kind: "", text: "stacja wyłączona" };
    if (!str.enabled) return { kind: "", text: "wyłączony" };
    if (!str.codec_available) return { kind: "err", text: "kodek niedostępny" };
    if (str.encoder_failed) return { kind: "err", text: `błąd kodera: ${str.encoder_error}` };
    switch (str.state) {
      case "streaming": return { kind: "on", text: `nadaje · ${L.fmtKbps(str.kbps)}`, kbps: str.kbps };
      case "connecting": return { kind: "warn", text: "łączenie…" };
      case "error": return { kind: "err", text: str.error || "błąd połączenia" };
      default: return { kind: "", text: "czeka" };
    }
  };

  // ---------------------------------------------------------------- source and Icecast input (live)
  L.SOURCE_NAMES = { aes67: "wejścia AES67", icecast: "wejście Icecast" };
  L.SOURCE_BADGES = { aes67: "AES67", icecast: "Icecast" };

  // The station's source (/api/live stations[].source) as { kind, text }: which one plays, and while
  // the station is on its backup source (kind "warn") why: "gra: wejście Icecast · na zapasie: brak
  // sygnału AES67".
  L.sourceStateText = (st) => {
    const src = st?.source;
    if (!st || !src) return { kind: "", text: "—" };
    if (!st.enabled) return { kind: "", text: "stacja wyłączona" };
    const name = L.SOURCE_NAMES[src.playing] || src.playing;
    if (!src.on_backup) return { kind: st.running ? "on" : "", text: `gra: ${name}` };
    return { kind: "warn", text: `gra: ${name} · na zapasie${src.reason ? `: ${src.reason}` : ""}` };
  };

  // "MP3 128 kb/s 44,1 kHz stereo" (a part the stream does not tell is left out)
  L.icecastFormat = (ic) => {
    const parts = [];
    if (ic?.codec) parts.push(ic.codec);
    if (ic?.bitrate_kbps > 0) parts.push(`${L.fmtNum(ic.bitrate_kbps)} kb/s`);
    if (ic?.sample_rate > 0) parts.push(L.fmtRate(ic.sample_rate));
    if (ic?.channels > 0) parts.push(ic.channels === 1 ? "mono" : ic.channels === 2 ? "stereo" : `${ic.channels} kan.`);
    return parts.join(" ");
  };

  // The Icecast input (/api/live stations[].icecast_input) as { kind, text }. An error comes with the
  // time of the next try: "brak strumienia: serwer odpowiedział 404, ponowne łączenie za 5 s".
  L.icecastState = (ic, stationOn) => {
    if (!ic) return { kind: "", text: "—" };
    if (!stationOn) return { kind: "", text: "stacja wyłączona" };
    switch (ic.state) {
      case "connecting": return { kind: "warn", text: "łączy się…" };
      case "buffering": return { kind: "warn", text: "buforowanie…" };
      case "playing": return { kind: "on", text: `gra: ${L.icecastFormat(ic) || "strumień"}` };
      case "error": {
        const retry = ic.retry_in_s > 0 ? `, ponowne łączenie za ${L.fmtWait(ic.retry_in_s)}` : "";
        return { kind: "err", text: `brak strumienia: ${ic.error || "błąd połączenia"}${retry}` };
      }
      default: return { kind: "", text: "wyłączone" };
    }
  };

  // What the station list is built from, the same for /api/config stations and /api/live
  // stations: when they differ (a change from another tab or computer) the panel reloads.
  L.stationsShape = (stations) => JSON.stringify((stations || []).map((s) =>
    [s.id, s.name, s.enabled, (s.inputs || []).length, (s.streams || []).map((x) => [x.id, x.enabled, x.codec, x.host, x.port, x.mount]),
      !!s.processing?.enabled, s.processing?.preset || ""]));

  // ---------------------------------------------------------------- Stereo Tool processing
  const BLANKS = /^[ \t\r\n]+|[ \t\r\n]+$/g;  // the server's trim_blanks

  // Why a typed licence key has the wrong shape (key_shape_error of the server), "" when it is fine
  // or blank (blank = keep the stored key). Never quotes the key.
  L.keyShapeError = (text) => {
    const key = String(text ?? "").replace(BLANKS, "");
    if (!key) return "";
    if (key.length > L.LIMITS.keyMaxChars) return `może mieć najwyżej ${L.LIMITS.keyMaxChars} znaków`;
    if (!/^[\x20-\x7e]*$/.test(key)) return "może zawierać tylko drukowalne znaki ASCII (bez polskich liter i znaków sterujących)";
    if (key.length < 2 || key[0] !== "<" || key.at(-1) !== ">") return "musi zaczynać się znakiem „<” i kończyć znakiem „>” (wklej cały klucz z nawiasami)";
    return "";
  };

  const DEVICE = /^(con|prn|aux|nul|com[0-9]|lpt[0-9])$/i;
  const deviceStem = (name) => DEVICE.test(name.slice(0, (name.indexOf(".") + 1 || name.length + 1) - 1).replace(BLANKS, ""));

  // valid_preset_name of the server: letters, digits, space, "-", "_", ".", no leading space, ".sts",
  // at most 64 characters, a letter or digit before the extension, no Windows device name.
  L.presetNameError = (name) => {
    const n = String(name ?? "");
    const rule = `litery, cyfry, spacja, „-”, „_” i „.”, bez spacji na początku, z rozszerzeniem .sts, najwyżej ${L.LIMITS.presetNameMaxChars} znaki`;
    if (n.length <= 4 || n.length > L.LIMITS.presetNameMaxChars || n[0] === " " || !/^[A-Za-z0-9 _.-]+$/.test(n) ||
      n.slice(-4).toLowerCase() !== ".sts" || !/[A-Za-z0-9]/.test(n.slice(0, -4))) return `nieprawidłowa nazwa presetu (${rule})`;
    if (deviceStem(n)) return "nazwa presetu zarezerwowana przez Windows (CON, PRN, AUX, NUL, COM0–9, LPT0–9)";
    return "";
  };

  // A preset name typed without the extension gets ".sts".
  L.withSts = (name) => {
    const n = String(name ?? "").replace(BLANKS, "");
    return !n || n.toLowerCase().endsWith(".sts") ? n : `${n}.sts`;
  };

  // The name an uploaded file is stored under: its base name with Polish (and other Latin) letters
  // plain, every other character the server refuses as "_", ".sts" added, cut to 64 characters.
  L.presetUploadName = (fileName) => {
    let n = String(fileName ?? "").split(/[\\/]/).pop()
      .replace(/ł/g, "l").replace(/Ł/g, "L").normalize("NFD").replace(/[\u0300-\u036f]/g, "")
      .replace(/[^A-Za-z0-9 _.-]/g, "_").replace(/^ +/, "");
    let base = n.toLowerCase().endsWith(".sts") ? n.slice(0, -4) : n;
    const ext = n.toLowerCase().endsWith(".sts") ? n.slice(-4) : ".sts";
    if (deviceStem(base + ext)) {
      const dot = base.indexOf(".");
      base = dot < 0 ? `${base}_` : `${base.slice(0, dot)}_${base.slice(dot)}`;
    }
    base = base.slice(0, L.LIMITS.presetNameMaxChars - ext.length);
    if (!/[A-Za-z0-9]/.test(base)) base = "preset";
    return base + ext;
  };

  // The preset select: "" first, every uploaded preset, and the station's preset when it is not
  // uploaded (kept selectable, so opening the editor never changes the station).
  L.presetChoices = (presets, current) => {
    const cur = String(current || "");
    const found = (presets || []).find((p) => p.name.toLowerCase() === cur.toLowerCase());
    const out = [{ value: "", label: "— wybierz preset —", selected: !cur }];
    for (const p of presets || []) out.push({ value: p.name, label: p.name, selected: !!cur && p === found });
    if (cur && !found) out.push({ value: cur, label: `${cur} (nie ma go w folderze presetów)`, selected: true, missing: true });
    return out;
  };

  // Spec §2: Stereo Tool using more of the processor than this gets a warning (list and editor).
  L.CPU_WARN_PCT = 80;
  const cpuHigh = (p) => p?.state === "running" && Number(p.cpu_pct) > L.CPU_WARN_PCT;

  // The warning of a running station whose Stereo Tool uses more than CPU_WARN_PCT of the
  // processor (its time over the audio time), "" otherwise.
  L.cpuWarning = (p) => {
    if (!p?.enabled || !cpuHigh(p)) return "";
    return `Stereo Tool zajmuje ${L.fmtPct(p.cpu_pct)} czasu procesora (ponad ${L.CPU_WARN_PCT} %): przy chwilowym obciążeniu komputera może nie nadążyć i stacja przejdzie na sygnał bez processingu. Wybierz lżejszy preset, zmniejsz liczbę stacji z processingiem albo użyj szybszego komputera.`;
  };

  // The processing of a station (/api/live stations[].processing) as { kind, text, title }: a short
  // text for the rows, the full reason of the service in the title.
  L.processingState = (p, stationOn) => {
    if (!p || !p.enabled) return { kind: "", text: "wyłączony" };
    if (!stationOn) return { kind: "", text: "stacja wyłączona" };
    const title = p.reason || "";
    if (p.state === "running") {
      const s = { kind: "on", text: `działa · CPU ${L.fmtPct(p.cpu_pct)}`, title: `działa · procesor ${L.fmtPct(p.cpu_pct)} · opóźnienie ${L.fmtMs(p.latency_ms)}` };
      if (cpuHigh(p)) {
        s.kind = "warn";
        s.text += ` (ponad ${L.CPU_WARN_PCT} %)`;
        s.title += ` — procesor ponad ${L.CPU_WARN_PCT} %: Stereo Tool może nie nadążyć`;
      }
      return s;
    }
    if (p.state === "bypass" || p.state === "error") {
      const warn = (text) => ({ kind: "warn", text, title: title || text });
      const err = (text) => ({ kind: "err", text, title: title || text });
      switch (p.reason_code) {
        case "starting": return warn("uruchamianie…");
        case "licence_check": return warn("sprawdzanie licencji…");
        case "saving": return warn("zapis presetu…");
        case "restart_waits": return warn("czeka na Stereo Tool…");
        case "too_slow": return warn(p.retry_in_s >= 0 ? `nie nadąża · ponowna próba za ${L.fmtWait(p.retry_in_s)}` : "nie nadąża");
        case "licence": {
          const s = err(p.unlicensed_features ? `licencja: brak ${p.unlicensed_features}` : "licencja nie obejmuje ustawień");
          if (p.unlicensed_features) s.title = `${s.title}: ${p.unlicensed_features}`;
          return s;
        }
        case "crash": return err("awaria: uruchom ponownie usługę");
        case "previous_crash": return err("wyłączony po awarii usługi · uruchom ponownie processing");
        // processing is configured, the playing source is not one of its sources: Stereo Tool waits, nothing is wrong
        case "source_bypassed": return { kind: "", text: "źródło bez processingu", title: title || "źródło bez processingu" };
        // processing is configured but no source is selected: no Stereo Tool runs; a setting to fix, not a fault
        case "no_source": return { kind: "warn", text: "nie wybrano źródła processingu", title: title || "nie wybrano źródła processingu" };
        case "process": return err("błąd Stereo Tool");
        case "setup": return err(p.reason || "błąd uruchomienia Stereo Tool");
        default: return err(p.reason || "bez processingu");
      }
    }
    return { kind: "err", text: p.reason || "nie działa", title };
  };

  // The line of a station's "Processing" row in the station list while Stereo Tool runs ("" otherwise):
  // the CPU and the delay first, then what is processed. The cell has a fixed width with an ellipsis,
  // which then cuts the list of inputs and never the numbers.
  L.processingSetText = (p) => {
    if (p?.state !== "running") return "";
    const base = `CPU ${L.fmtPct(p.cpu_pct)}${cpuHigh(p) ? ` (ponad ${L.CPU_WARN_PCT} %)` : ""} · opóźnienie ${L.fmtMs(p.latency_ms)}`;
    const what = L.processedInputsText(p);
    return what ? `${base} · ${what}` : base;
  };

  // The title (tooltip) of that cell: the whole text, then the CPU warning when there is one.
  L.processingSetTitle = (p) => {
    const text = L.processingSetText(p), warn = L.cpuWarning(p);
    return warn ? (text ? `${text} — ${warn}` : warn) : text;
  };

  // The processing cell of a station in Statistics: what is processed while Stereo Tool runs,
  // otherwise its state as everywhere ("—" when the station has no processing).
  L.processingStatsText = (p, stationOn) => {
    if (!p?.enabled) return "—";
    if (stationOn && p.state === "running") return L.processedInputsText(p) || L.processingState(p, stationOn).text;
    return L.processingState(p, stationOn).text;
  };

  // The licence warning of a station whose licence does not cover its settings, "" otherwise
  // (also while the licence has not been checked yet).
  L.licenceWarning = (p) => {
    if (!p?.enabled || !(p.reason_code === "licence" || (p.license_valid === false && p.unlicensed_features))) return "";
    const what = p.unlicensed_features ? `nie obejmuje funkcji: ${p.unlicensed_features}` : "nie obejmuje funkcji używanych w ustawieniach";
    return `Licencja Stereo Tool ${what}. Stacja nadaje sygnał bez processingu: wyłącz te funkcje w presecie (interfejs WWW) albo użyj klucza z odpowiednią licencją.`;
  };

  // The Stereo Tool web interface of a station while its instance is up, "" otherwise. Built from
  // the port only: it is always on 127.0.0.1 (the service binds it there).
  L.webUiUrl = (p) => {
    const port = Number(p?.web_port);
    if (!Number.isInteger(port) || port <= 0 || port > 65535) return "";
    if (p.state !== "running" && p.state !== "bypass") return "";
    return `http://127.0.0.1:${port}/`;
  };

  // The library line (/api/live stereotool or GET /api/stereotool library): { text, warn }. An
  // abandoned instance (a crash inside Stereo Tool) needs a restart of the service.
  L.libraryText = (lib) => {
    if (!lib || (!lib.checked && !lib.loading)) return { text: "Stereo Tool", warn: false };
    if (lib.loading) return { text: "Stereo Tool: wczytywanie biblioteki…", warn: false };
    if (!lib.available) return { text: `Stereo Tool niedostępny: ${lib.error}`, warn: true };
    if (lib.abandoned > 0) return { text: `Stereo Tool ${lib.version_text}: awaria Stereo Tool — uruchom ponownie usługę Bounce Encoder`, warn: true };
    return { text: `Stereo Tool ${lib.version_text}`, warn: false };
  };

  // The panel is open on the encoder computer itself (127.0.0.1 then reaches Stereo Tool).
  L.isLocalHost = (hostname) => {
    const h = String(hostname || "").toLowerCase();
    return h === "localhost" || h === "[::1]" || h === "::1" || /^127\.\d+\.\d+\.\d+$/.test(h);
  };
  // ---------------------------------------------------------------- export and import of the configuration
  L.EXPORT_SECRETS_WARNING = "Plik będzie zawierał hasła do serwerów Icecast i klucze licencji Stereo Tool. Chroń go jak hasło.";

  // The file name of a Content-Disposition header ("attachment; filename=\"x.json\""), a fallback
  // when the header is missing or has no usable name (a name never carries a path).
  L.exportFileName = (header, fallback = "bounce-encoder.json") => {
    const m = /filename\s*=\s*(?:"([^"]*)"|([^;\s]+))/i.exec(String(header || ""));
    const name = ((m && (m[1] ?? m[2])) || "").split(/[\\/]/).pop().trim();
    return name || fallback;
  };

  // The global settings an import changes (names of the configuration keys), in Polish.
  L.SETTING_LABELS = {
    interface_ip: "karta sieciowa AoIP", ptp_domain: "domena PTP", http_bind: "adres panelu", http_port: "port panelu",
    meter_reference_dbfs: "poziom odniesienia mierników", stereotool_web_port_base: "port bazowy interfejsu WWW Stereo Tool",
    stereotool_default_key: "domyślny klucz licencji Stereo Tool",
    ptp_role: "rola PTP", ptp_priority1: "priorytet PTP 1", ptp_priority2: "priorytet PTP 2",
    icecast_interface_ip: "karta sieciowa Icecast",
    http_bind_icecast: "adres panelu (wybór „karta sieciowa Icecast”)",
    aoip_bind_card: "wiązanie gniazd AoIP z kartą (aoip_bind_card)",
  };

  const names = (list) => (list || []).map((n) => `„${n}”`).join(", ");

  // The answer of POST /api/config/import (a preview or the result) as lines { kind, text } for the
  // dialog: kind "info" (what changes), "warn" (a warning or a notice) or "err" (an error). `done`:
  // the import has happened (past tense) instead of being previewed.
  L.importPreviewLines = (preview, { done = false } = {}) => {
    const out = [];
    const p = preview || {};
    for (const e of p.errors || []) out.push({ kind: "err", text: e.message });
    const st = p.stations || {};
    const group = (list, label) => { if (list?.length) out.push({ kind: "info", text: `${label} (${list.length}): ${names(list)}` }); };
    group(st.added, "Stacje dodane");
    group(st.changed, "Stacje zmienione");
    group(st.removed, "Stacje usunięte");
    if (!st.added?.length && !st.changed?.length && !st.removed?.length && !(p.errors || []).length)
      out.push({ kind: "info", text: "Stacje bez zmian." });
    const settings = p.settings_changed || [];
    if (settings.length) out.push({ kind: "info", text: `Ustawienia wspólne, które ${done ? "się zmieniły" : "się zmienią"}: ${settings.map((k) => L.SETTING_LABELS[k] || k).join(", ")}` });
    if (settings.includes("http_port") || settings.includes("http_bind") || settings.includes("http_bind_icecast"))
      out.push({ kind: "warn", text: "Zmienia się adres lub port panelu: nowy adres zadziała po ponownym uruchomieniu usługi, a panel pod starym adresem przestanie działać." });
    if (settings.includes("interface_ip"))
      out.push({ kind: "warn", text: "Zmienia się karta sieciowa AoIP: wejścia AES67 i zegar PTP przejdą na nią od razu." });
    // the PTP role and priorities are never imported (the server warns when the file's differ, in `warnings`)
    for (const d of p.streams_disabled || [])
      out.push({ kind: "warn", text: `Strumień ${d.mount ? `„${d.mount}” ` : ""}stacji „${d.station}” ${done ? "został wyłączony" : "zostanie wyłączony"}: brak hasła (wpisz je${done ? "" : " po imporcie"} i włącz strumień).` });
    for (const w of p.warnings || []) out.push({ kind: "warn", text: w.message });
    for (const n of p.notices || []) out.push({ kind: "warn", text: n });
    return out;
  };

  // The messages of a failed import call. The service answers with the preview shape ({ errors:
  // [{ field, message }] }, status 400/500) or, for a body that is not JSON or too large, with
  // { error } (400/413); anything else becomes the status.
  L.importErrors = (status, data) => {
    if (Array.isArray(data?.errors) && data.errors.length) return data.errors.map((e) => e.message || String(e));
    if (typeof data?.error === "string" && data.error) return [data.error];
    if (status === 413) return ["plik jest za duży (najwyżej 1 MB)"];
    return [`Błąd importu (HTTP ${status})`];
  };

  // ---------------------------------------------------------------- network and PTP clock (Bounce Encoder 1.5)
  // The PTP roles of the settings (config key ptp_role), in the order of the select.
  L.PTP_ROLES = [
    { value: "slave", label: "tylko slave" },
    { value: "auto", label: "automatyczna" },
    { value: "preferred", label: "preferowany master" },
  ];
  L.PTP_ROLE_DEFAULT = "slave";
  L.PTP_PRIORITY1_DEFAULT = 250;
  L.PTP_PRIORITY2_DEFAULT = 128;
  L.PTP_PRIORITY1_PREFERRED = 100;  // like BounceAES Master: a preferred master starts with a stronger priority 1

  // The role as the settings and the statistics show it; an unknown or missing role is "slave" (an
  // old configuration), a value this panel does not know is shown as it is.
  L.ptpRoleValue = (role) => (role === undefined || role === null || role === "" ? L.PTP_ROLE_DEFAULT : String(role));
  L.ptpRoleLabel = (role) => {
    const v = L.ptpRoleValue(role);
    const r = L.PTP_ROLES.find((x) => x.value === v);
    return r ? r.label : v;
  };

  L.PTP_ROLE_HINTS = {
    slave: "Komputer nigdy nie nadaje zegara PTP.",
    auto: "Komputer zostaje masterem tylko wtedy, gdy w sieci nie ma lepszego zegara.",
    preferred: "Uwaga: komputer może przejąć zegar całej sieci AoIP.",
  };
  L.ptpRoleHint = (role) => L.PTP_ROLE_HINTS[L.ptpRoleValue(role)] || "";

  L.PTP_ROLE_WARNING = "Jeśli masterem zegara w sieci ma być Orban, zostaw „tylko slave” — inaczej enkoder może przejąć zegar całej sieci.";
  // The warning is visible whenever the role is not "slave" (the text, "" when it is hidden).
  // `cardAuto`: the AoIP card is on "automatycznie"; with a role that can send the clock the warning
  // then also asks for a card chosen by hand (the first card found may be the office network).
  L.PTP_ROLE_WARNING_CARD = "Wybierz kartę sieciową AoIP ręcznie.";
  L.ptpRoleWarning = (role, cardAuto = false) =>
    L.ptpRoleValue(role) === "slave" ? "" : cardAuto === true ? `${L.PTP_ROLE_WARNING} ${L.PTP_ROLE_WARNING_CARD}` : L.PTP_ROLE_WARNING;
  L.ptpRoleWarningVisible = (role) => L.ptpRoleWarning(role) !== "";

  // The name of the computer that is the master, as the statistics show it: "ten komputer" with its
  // own clock identity (the service reports it as the grandmaster while it is the master) so it can be
  // compared with what the other devices show.
  L.ptpSelfLabel = (identity) => (identity ? `ten komputer (${identity})` : "ten komputer");

  // The priorities mean nothing to a computer that is only a slave (the fields are disabled then).
  L.ptpPrioritiesEnabled = (role) => L.ptpRoleValue(role) !== "slave";

  // Priority 1 follows the role while the user has not changed it from the default of the other
  // role (as in BounceAES Master). `prio1` is the field as typed (text or number). An empty or
  // invalid value (not a whole number from 0 to 255) counts as "unset" and gets the default of the
  // role (slave/auto 250, preferred 100) - never 0, the strongest priority. Returns the new priority 1.
  // Leaving "preferred" for "slave" keeps the typed value (100): a slave never sends announces.
  L.priority1ForRole = (role, prio1) => {
    const text = typeof prio1 === "string" ? prio1.trim() : prio1;
    const n = text === "" || text === null || text === undefined || typeof text === "boolean" ? NaN : Number(text);
    const set = Number.isInteger(n) && n >= 0 && n <= 255;
    if (!set) return role === "preferred" ? L.PTP_PRIORITY1_PREFERRED : L.PTP_PRIORITY1_DEFAULT;
    if (role === "preferred" && n === L.PTP_PRIORITY1_DEFAULT) return L.PTP_PRIORITY1_PREFERRED;
    if (role === "auto" && n === L.PTP_PRIORITY1_PREFERRED) return L.PTP_PRIORITY1_DEFAULT;
    return n;
  };

  // The control of the settings form that a server validation error names (issue.field), or "" when
  // the field has no control. Used to focus the field after a refused save.
  L.SETTINGS_FIELD_CONTROLS = {
    interface_ip: "#set-iface", ptp_domain: "#set-domain", ptp_role: "#set-role",
    ptp_priority1: "#set-prio1", ptp_priority2: "#set-prio2", icecast_interface_ip: "#set-icecast-iface",
    http_bind: "#set-bind", http_bind_icecast: "#set-bind-mode", http_port: "#set-port", stereotool_web_port_base: "#set-st-port",
    meter_reference_dbfs: "#set-meter-ref", stereotool_default_key: "#set-st-key",
  };
  L.settingsFieldControl = (field) => Object.hasOwn(L.SETTINGS_FIELD_CONTROLS, field) ? L.SETTINGS_FIELD_CONTROLS[field] : "";

  // A PTP priority field (text) checked: { ok, value, error }. A whole number from 0 to 255.
  L.checkPtpPriority = (text, name) => {
    const n = L.checkNumber(text, { integer: true });
    if (!n.ok || n.value < 0 || n.value > 255)
      return { ok: false, value: n.value, error: `${name}: wpisz liczbę całkowitą od 0 do 255` };
    return { ok: true, value: n.value, error: "" };
  };

  // The values of the network and clock fields of a settings form (texts as typed) checked: { values, errors }.
  L.ptpSettingsCheck = ({ role, prio1, prio2 }) => {
    const errors = [];
    const r = L.ptpRoleValue(role);
    const a = L.checkPtpPriority(prio1, "Priorytet PTP 1");
    const b = L.checkPtpPriority(prio2, "Priorytet PTP 2");
    if (!a.ok) errors.push(a.error);
    if (!b.ok) errors.push(b.error);
    return { values: { ptp_role: r, ptp_priority1: a.value, ptp_priority2: b.value }, errors };
  };

  // The options of an interface select: a first "automatic" option ("" = the system chooses), then
  // each interface that has an IPv4 address, then the configured address when no interface has it
  // now (a missing interface stays visible and selectable). `interfaces` is GET /api/interfaces.
  L.interfaceOptions = (interfaces, current, autoLabel) => {
    const list = (interfaces || []).filter((i) => i && i.ipv4);
    const out = [{ value: "", label: autoLabel }, ...list.map((i) => ({
      value: i.ipv4, label: `${i.ipv4} · ${i.description || i.name}${i.up ? "" : " (rozłączona)"}`,
    }))];
    if (current && !list.some((i) => i.ipv4 === current)) out.push({ value: current, label: `${current} (obecne ustawienie)` });
    return out;
  };
  L.ICECAST_IFACE_AUTO = "automatycznie (system)";

  // ---------------------------------------------------------------- the panel address (1.7)
  // The „Adres panelu” choices. "icecast" (the default) = the panel listens on the Icecast network
  // card's address; the service always also listens on 127.0.0.1. The others set http_bind itself.
  L.PANEL_BIND_CHOICES = [
    { value: "icecast", label: "karta sieciowa Icecast" },
    { value: "all", label: "wszystkie karty sieciowe (0.0.0.0)" },
    { value: "local", label: "tylko ten komputer (127.0.0.1)" },
    { value: "custom", label: "inny adres" },
  ];

  // The choice that a configuration (GET /api/config) shows.
  L.panelBindChoice = (c) => {
    if (c?.http_bind_icecast === true) return "icecast";
    if (c?.http_bind === "0.0.0.0") return "all";
    if (c?.http_bind === "127.0.0.1") return "local";
    return c?.http_bind ? "custom" : "icecast";
  };

  // The two fields a save sends for a choice. `typed`: the text of the "inny adres" field;
  // `current`: the configuration, whose http_bind is sent back unchanged for "icecast" (the
  // service derives it from the card, so a save without a change stays a save without a change).
  L.panelBindValues = (choice, typed, current) => {
    switch (choice) {
      case "all": return { http_bind_icecast: false, http_bind: "0.0.0.0" };
      case "local": return { http_bind_icecast: false, http_bind: "127.0.0.1" };
      case "custom": return { http_bind_icecast: false, http_bind: String(typed ?? "").trim() };
      default: return { http_bind_icecast: true, http_bind: current?.http_bind ?? "127.0.0.1" };
    }
  };

  // The warning under „Adres panelu”: the panel follows the Icecast card while that card is
  // „automatycznie (system)" (an empty address).
  L.PANEL_LOCAL_ONLY_WARNING = "Panel będzie dostępny tylko na tym komputerze (127.0.0.1), dopóki nie wybierzesz karty sieciowej Icecast.";
  L.panelBindWarning = (choice, icecastIp) => (choice === "icecast" && !String(icecastIp ?? "").trim() ? L.PANEL_LOCAL_ONLY_WARNING : "");

  // Where the panel listens now, from the "panel" object of the status ({ port, addresses, waiting_for }):
  // one line for the hint, or "" when the status has none (an older service, no status yet).
  L.panelAddressesText = (panel) => {
    if (!panel || !Array.isArray(panel.addresses) || !panel.addresses.length) return "";
    const where = panel.addresses.map((a) => `${a === "0.0.0.0" ? "wszystkie karty" : a}:${panel.port}`).join(", ");
    const waiting = panel.waiting_for ? ` Czeka na adres ${panel.waiting_for}:${panel.port} (karta sieciowa jest niedostępna), próbuje co kilka sekund.` : "";
    return `Teraz panel działa pod: ${where}.${waiting}`;
  };

  // The settings sent with a save: always every field of the section (rule R4), taken from the
  // current config for anything missing (an old configuration has no ptp_role and the like).
  L.networkSettingsDefaults = (c) => ({
    ptp_role: L.ptpRoleValue(c?.ptp_role),
    ptp_priority1: c?.ptp_priority1 ?? L.PTP_PRIORITY1_DEFAULT,
    ptp_priority2: c?.ptp_priority2 ?? L.PTP_PRIORITY2_DEFAULT,
    icecast_interface_ip: c?.icecast_interface_ip ?? "",
  });

  // THE ONE PLACE where the live status JSON (the "ptp" object) is read for the role. If the service
  // names the fields differently, change only this function. Reads ptp.role (string) and
  // ptp.master_self (bool: this computer is the PTP master right now). Returns { role, roleLabel, isMaster }; a computer with PTP off is never a master.
  L.ptpRoleStatus = (ptp) => {
    const p = ptp || {};
    const role = L.ptpRoleValue(p.role);
    const isMaster = p.master_self === true && p.enabled !== false;
    return { role, roleLabel: L.ptpRoleLabel(role), isMaster };
  };

  // ---------------------------------------------------------------- meter wall (spec §3)
  // Ballistics and scale of one meter. Levels are dBFS; a meter's scale runs from floorRel dB
  // under the reference up to full scale (the top).
  L.METER = { floorRel: -50, decayDbPerS: 20 / 1.7, holdMs: 2000, clipDbfs: -0.1, clipMs: 2000 };

  // Full scale on the reference scale: reference -9 gives +9.
  L.meterTopRel = (ref) => -ref;

  // Bar position 0..1 from the bottom, clamped. NaN and -Infinity give 0.
  L.meterPos = (dbfs, ref) => {
    const span = L.meterTopRel(ref) - L.METER.floorRel;
    const p = (dbfs - ref - L.METER.floorRel) / span;
    return p > 0 ? Math.min(1, p) : 0;
  };

  // Scale ticks. The top is labelled "FS"; a tick equal to the top is not repeated, and a tick
  // above the top is not drawn.
  L.meterTicks = (ref) => {
    const top = L.meterTopRel(ref);
    const span = top - L.METER.floorRel;
    const label = (rel) => (rel > 0 ? `+${rel}` : rel === 0 ? "0" : `${MINUS}${-rel}`);
    const ticks = [5, 0, -3, -6, -10, -15, -20, -25, -30, -40, -50]
      .filter((rel) => rel < top)
      .map((rel) => ({ rel, pos: (rel - L.METER.floorRel) / span, label: label(rel) }));
    return [{ rel: top, pos: 1, label: "FS" }, ...ticks];
  };

  // Red from 0 dB (full scale on the reference scale) up, green below.
  L.meterZone = (rel) => (rel >= 0 ? "red" : "green");

  // One ballistics step. Attack is instant; the level falls 20 dB per 1.7 s. The hold keeps the
  // highest level for holdMs, then it follows the falling level until a higher level is reached.
  // A missing or NaN peak counts as silence; a missing, NaN or negative time step adds no fall.
  L.meterStep = (st, peakDbfs, nowMs, dtMs) => {
    const peak = peakDbfs >= -Infinity ? peakDbfs : -Infinity;
    const dt = dtMs > 0 ? dtMs : 0;
    const fall = Math.min((L.METER.decayDbPerS * dt) / 1000, 1e6); // capped: Infinity - Infinity is NaN
    const level = Math.max(peak, st.level - fall);
    let { hold, holdAt } = st;
    if (level >= hold) {
      hold = level;
      holdAt = nowMs;
    } else if (nowMs - holdAt >= L.METER.holdMs) {
      hold = level;
    }
    const clipAt = peak >= L.METER.clipDbfs ? nowMs : st.clipAt;
    return { level, hold, holdAt, clipAt };
  };

  // The clip lamp is lit for clipMs after the last clip: on from the clip up to, not including,
  // clipAt + 2000 ms.
  L.meterClip = (st, nowMs) => nowMs - st.clipAt < L.METER.clipMs;

  // Which screen to show without a session: setup (no password yet, or no auth state), meters (a
  // password and at least one meter), or login.
  L.authScreen = (authState, layout) =>
    !(authState && authState.password_set) ? "setup" : (layout && layout.groups && layout.groups.length ? "meters" : "login");
})(typeof module !== "undefined" && module.exports ? module.exports : (window.EncoderLogic = {}));
