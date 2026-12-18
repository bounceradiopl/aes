// SPDX-License-Identifier: GPL-3.0-or-later
// Bounce Encoder panel: the pure helpers of encoder/panel/logic.js. Runs with node's built-in
// test runner (no dependencies): node --test tests/panel/encoder_panel_logic.test.js (also a ctest
// entry when node is installed).
"use strict";

const test = require("node:test");
const assert = require("node:assert/strict");
const path = require("node:path");
const L = require(path.join(__dirname, "..", "..", "encoder", "panel", "logic.js"));

// The /api/codecs answer in its real shape (task 8), trimmed to what the helpers read.
const MP3_STEPS = [32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320];
const codecs = {
  rates: [48000, 44100, 32000, 24000, 22050],
  codecs: [
    { id: "mp3", label: "MP3", available: true, reason: "", lossless: false, min_kbps: 32, max_kbps: 320,
      rates: [{ sample_rate: 48000, min_kbps: 32, max_kbps: 320, steps: MP3_STEPS },
        { sample_rate: 44100, min_kbps: 32, max_kbps: 320, steps: MP3_STEPS },
        { sample_rate: 22050, min_kbps: 32, max_kbps: 160, steps: [32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160] }] },
    { id: "aac", label: "AAC-LC", available: false, reason: "kodek AAC-LC niedostępny: brak biblioteki libfdk-aac obok programu",
      lossless: false, min_kbps: 32, max_kbps: 320,
      rates: [{ sample_rate: 48000, min_kbps: 32, max_kbps: 320, steps: null },
        { sample_rate: 44100, min_kbps: 32, max_kbps: 320, steps: null },
        { sample_rate: 24000, min_kbps: 32, max_kbps: 288, steps: null }] },
    { id: "he-aac", label: "HE-AAC", available: true, reason: "", lossless: false, min_kbps: 24, max_kbps: 128,
      rates: [{ sample_rate: 48000, min_kbps: 24, max_kbps: 128, steps: null }, { sample_rate: 44100, min_kbps: 24, max_kbps: 128, steps: null }] },
    { id: "he-aac-v2", label: "HE-AACv2", available: true, reason: "", lossless: false, min_kbps: 16, max_kbps: 64,
      rates: [{ sample_rate: 48000, min_kbps: 16, max_kbps: 64, steps: null }, { sample_rate: 32000, min_kbps: 16, max_kbps: 40, steps: null }] },
    { id: "flac", label: "FLAC", available: true, reason: "", lossless: true, min_kbps: null, max_kbps: null,
      rates: [48000, 44100, 32000, 24000, 22050].map((r) => ({ sample_rate: r, min_kbps: null, max_kbps: null, steps: null })) },
  ],
  mp3_equivalents: [
    { codec: "he-aac-v2", min_kbps: 32, max_kbps: 32, mp3: "~96 kb/s" },
    { codec: "he-aac", min_kbps: 48, max_kbps: 64, mp3: "~128 kb/s" },
    { codec: "aac", min_kbps: 96, max_kbps: 96, mp3: "~128–160 kb/s" },
    { codec: "aac", min_kbps: 128, max_kbps: 128, mp3: "~192 kb/s" },
    { codec: "aac", min_kbps: 192, max_kbps: null, mp3: "~256–320 kb/s" },
  ],
  recommendations: [
    { codec: "he-aac-v2", min_kbps: null, max_kbps: 48 },
    { codec: "he-aac", min_kbps: 48, max_kbps: 96 },
    { codec: "aac", min_kbps: 96, max_kbps: null },
  ],
  recommendation_text: "HE-AACv2 do 48 kb/s, HE-AAC 48–96 kb/s, AAC-LC powyżej 96 kb/s",
};

test("formatting uses Polish decimals, a real minus and silence as −∞", () => {
  assert.equal(L.fmtGain(3), "+3,0 dB");
  assert.equal(L.fmtGain(0), "0,0 dB");
  assert.equal(L.fmtGain(-6.5), "−6,5 dB");
  assert.equal(L.fmtPeak(-120), "−∞");
  assert.equal(L.fmtPeak(-12.34), "−12,3");
  assert.equal(L.fmtDelay(2.5), "2,5 s");
  assert.equal(L.fmtRate(44100), "44,1 kHz");
  assert.equal(L.fmtRate(48000), "48 kHz");
  assert.equal(L.fmtRate(22050), "22,05 kHz");
  assert.equal(L.fmtKbps(128.44), "128,4 kb/s");
  assert.equal(L.fmtBytes(999), "999 B");
  assert.equal(L.fmtBytes(1500000), "1,5 MB");
  assert.equal(L.fmtUptime(90061), "1 d 01:01:01");
  assert.equal(L.fmtUptime(59), "00:00:59");
});

test("hand-typed numbers accept a decimal comma", () => {
  assert.equal(L.parseNumber("2,5"), 2.5);
  assert.equal(L.parseNumber(" 12.3 "), 12.3);
  assert.ok(Number.isNaN(L.parseNumber("")));
  assert.ok(Number.isNaN(L.parseNumber("abc")));
});

test("Polish plurals", () => {
  assert.equal(L.plural(1, "strumień", "strumienie", "strumieni"), "strumień");
  assert.equal(L.plural(3, "strumień", "strumienie", "strumieni"), "strumienie");
  assert.equal(L.plural(5, "strumień", "strumienie", "strumieni"), "strumieni");
  assert.equal(L.plural(12, "strumień", "strumienie", "strumieni"), "strumieni");
  assert.equal(L.plural(22, "strumień", "strumienie", "strumieni"), "strumienie");
});

test("bitrate choices come from /api/codecs only (rule E2)", () => {
  // MP3: the listed steps, per sample rate
  assert.deepEqual(L.bitrateChoices(codecs, "mp3", 44100), MP3_STEPS);
  assert.equal(Math.max(...L.bitrateChoices(codecs, "mp3", 22050)), 160);
  // AAC-LC: any value min..max, offered as min, max and multiples of 8
  const lc24 = L.bitrateChoices(codecs, "aac", 24000);
  assert.equal(lc24[0], 32);
  assert.equal(lc24[lc24.length - 1], 288);
  assert.ok(lc24.every((v) => v === 32 || v === 288 || v % 8 === 0));
  // a stored value inside the range is offered even when it is not a multiple of 8
  assert.ok(L.bitrateChoices(codecs, "aac", 48000, 100).includes(100));
  assert.ok(!L.bitrateChoices(codecs, "aac", 48000, 400).includes(400));
  // HE-AACv2 at 32 kHz stops at 40
  assert.deepEqual(L.bitrateChoices(codecs, "he-aac-v2", 32000), [16, 24, 32, 40]);
  // FLAC has no bitrate; an unlisted rate has no choices
  assert.deepEqual(L.bitrateChoices(codecs, "flac", 48000), []);
  assert.deepEqual(L.bitrateChoices(codecs, "he-aac", 22050), []);
});

test("a codec change keeps the stream on an allowed rate and bitrate", () => {
  const s = { codec: "he-aac-v2", sample_rate: 44100, bitrate_kbps: 128 };
  L.adjustStream(codecs, s);
  assert.equal(s.sample_rate, 48000);  // 44.1 kHz is not listed for HE-AACv2 in the fixture
  assert.equal(s.bitrate_kbps, 64);
  const m = { codec: "mp3", sample_rate: 22050, bitrate_kbps: 320 };
  L.adjustStream(codecs, m);
  assert.equal(m.bitrate_kbps, 160);
  const f = { codec: "flac", sample_rate: 44100, bitrate_kbps: 128 };
  L.adjustStream(codecs, f);
  assert.deepEqual(f, { codec: "flac", sample_rate: 44100, bitrate_kbps: 128 });
  assert.equal(L.nearest([32, 40, 48], 44), 40);
});

test("the bitrate hint shows the MP3 equivalent and the codec advice of spec §8", () => {
  assert.deepEqual(L.bitrateHint(codecs, "he-aac-v2", 32), { mp3: "~96 kb/s", advice: "", text: codecs.recommendation_text });
  assert.equal(L.bitrateHint(codecs, "he-aac", 48).mp3, "~128 kb/s");
  assert.equal(L.bitrateHint(codecs, "he-aac", 64).mp3, "~128 kb/s");
  assert.equal(L.bitrateHint(codecs, "aac", 96).mp3, "~128–160 kb/s");
  assert.equal(L.bitrateHint(codecs, "aac", 128).mp3, "~192 kb/s");
  assert.equal(L.bitrateHint(codecs, "aac", 256).mp3, "~256–320 kb/s");
  assert.equal(L.bitrateHint(codecs, "aac", 112).mp3, "");  // no row: no equivalent shown
  // a profile outside its recommended range gets advice
  assert.equal(L.bitrateHint(codecs, "aac", 32).advice, "przy 32 kb/s lepiej: HE-AACv2");
  assert.equal(L.bitrateHint(codecs, "he-aac-v2", 64).advice, "przy 64 kb/s lepiej: HE-AAC");
  assert.equal(L.bitrateHint(codecs, "he-aac", 128).advice, "przy 128 kb/s lepiej: AAC-LC");
  assert.equal(L.bitrateHint(codecs, "he-aac", 96).advice, "");  // 96: HE-AAC and AAC-LC both fit
  // MP3 and FLAC: no AAC hint at all
  assert.equal(L.bitrateHint(codecs, "mp3", 128), null);
  assert.equal(L.bitrateHint(codecs, "flac", 0), null);
});

test("the AAC ↔ MP3 table rows", () => {
  assert.deepEqual(L.equivalentRows(codecs).map((r) => `${r.aac} = ${r.mp3}`), [
    "HE-AACv2 32 kb/s = ~96 kb/s",
    "HE-AAC 48–64 kb/s = ~128 kb/s",
    "AAC-LC 96 kb/s = ~128–160 kb/s",
    "AAC-LC 128 kb/s = ~192 kb/s",
    "AAC-LC 192+ kb/s = ~256–320 kb/s",
  ]);
  assert.equal(L.reasonDetail(codecs.codecs[1].reason), "brak biblioteki libfdk-aac obok programu");
});

test("SDP summary", () => {
  const sdp = "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=Studio A\r\nc=IN IP4 239.69.230.1/1\r\nt=0 0\r\n" +
    "m=audio 15230 RTP/AVP 98\r\na=rtpmap:98 L24/48000/2\r\na=ptime:1\r\n";
  const info = L.sdpInfo(sdp);
  assert.deepEqual(info, { name: "Studio A", address: "239.69.230.1", port: 15230, encoding: "L24", rate: 48000, channels: 2, ptime: 1 });
  assert.equal(L.sdpSummary(info), "239.69.230.1:15230 · L24 · 48 kHz · stereo · 1 ms");
  assert.equal(L.sdpSummary(L.sdpInfo("v=0\ns=x\na=rtpmap:96 L16/48000\na=ptime:0.333")), "L16 · 48 kHz · mono · 0,333 ms");
  assert.equal(L.sdpInfo("  \n"), null);
});

test("validation issues map onto the edited station's fields", () => {
  const issues = [
    { field: "stations[2].streams[0].port", message: "port" },
    { field: "stations[2].streams[1]", message: "kodek" },
    { field: "stations[2].streams[1].mount", message: "mount 1" },
    { field: "stations[2].streams[1].mount", message: "mount 2" },
    { field: "stations[0].streams[0].mount", message: "inna stacja" },
    { field: "", message: "nieprawidłowy JSON" },
  ];
  const m = L.mapIssues(issues, 2);
  assert.deepEqual(m.fields, { "streams[0].port": ["port"], "streams[1]": ["kodek"], "streams[1].mount": ["mount 1", "mount 2"] });
  assert.deepEqual(m.general, ["inna stacja", "nieprawidłowy JSON"]);
  // stations[1] is not a prefix of stations[12]
  assert.deepEqual(L.mapIssues([{ field: "stations[12].name", message: "x" }], 1), { fields: {}, general: ["x"] });
  assert.deepEqual(L.mapIssues([{ field: "stations[0].name", message: "x" }], -1), { fields: {}, general: ["x"] });
});

test("rule E7: a stored password is not carried to another server", () => {
  const saved = { id: "str1", host: "Stream.Example", port: 8000, password_set: true };
  assert.equal(L.needsPasswordAgain(saved, { host: "stream.example", port: 8000, password: "" }), false);  // host case does not matter
  assert.equal(L.needsPasswordAgain(saved, { host: "other.example", port: 8000, password: "" }), true);
  assert.equal(L.needsPasswordAgain(saved, { host: "stream.example", port: 8001, password: "" }), true);
  assert.equal(L.needsPasswordAgain(saved, { host: "other.example", port: 8000, password: "nowe" }), false);
  assert.equal(L.needsPasswordAgain({ ...saved, password_set: false }, { host: "other.example", port: 8000, password: "" }), false);
  assert.equal(L.needsPasswordAgain(null, { host: "x", port: 1, password: "" }), false);  // a new stream
});

test("the station body drops panel-only keys and password_set", () => {
  const body = L.stationBody({ id: "s1", name: "R", enabled: true, inputs: [{ _k: 0, sdp: "v=0" }],
    streams: [{ id: "str1", password: "", password_set: true, host: "h" }] });
  assert.deepEqual(body, { id: "s1", name: "R", enabled: true, inputs: [{ sdp: "v=0" }], streams: [{ id: "str1", password: "", host: "h" }] });
});

test("new items have the defaults of the configuration", () => {
  assert.deepEqual(L.newInput(), { enabled: true, name: "", sdp: "", gain_db: 0, delay_s: 0, latency_us: 5000, meter: false, processing: true });
  const s = L.newStream(codecs);
  assert.equal(s.codec, "mp3");
  assert.equal(s.user, "source");
  assert.equal(s.bitrate_kbps, 128);
  assert.equal(s.sample_rate, 44100);
  assert.equal("id" in s, false);  // the server gives it an id
  const onlyFlac = { ...codecs, codecs: codecs.codecs.map((c) => ({ ...c, available: c.id === "flac" })) };
  assert.equal(L.newStream(onlyFlac).codec, "flac");
  assert.deepEqual(L.newStation().streams, []);
  assert.equal(L.newStation().meter_output, false);  // always sent: the server replaces the station whole
});

test("live states in Polish", () => {
  assert.deepEqual(L.streamState({ enabled: true, codec_available: true, state: "streaming", kbps: 128.2 }, true), { kind: "on", text: "nadaje · 128,2 kb/s", kbps: 128.2 });
  assert.deepEqual(L.streamState({ enabled: true, codec_available: true, state: "error", error: "serwer nieosiągalny" }, true), { kind: "err", text: "serwer nieosiągalny" });
  assert.equal(L.streamState({ enabled: true, codec_available: true, state: "connecting" }, true).kind, "warn");
  assert.equal(L.streamState({ enabled: true, codec_available: false, state: "idle" }, true).text, "kodek niedostępny");
  assert.equal(L.streamState({ enabled: true, codec_available: true, encoder_failed: true, encoder_error: "x" }, true).text, "błąd kodera: x");
  assert.equal(L.streamState({ enabled: false }, true).text, "wyłączony");
  assert.equal(L.streamState({ enabled: true }, false).text, "stacja wyłączona");
  assert.deepEqual(L.inputState({ enabled: true, signal: true, error: "" }, true), { kind: "on", text: "sygnał" });
  assert.deepEqual(L.inputState({ enabled: true, signal: false, error: "" }, true), { kind: "err", text: "brak sygnału" });
  assert.equal(L.inputState({ enabled: true, signal: false, error: "nieprawidłowy SDP: x" }, true).text, "nieprawidłowy SDP: x");
  assert.equal(L.stationState({ enabled: true, running: true, uptime_s: 61 }).text, "działa · 00:01:01");
  assert.equal(L.stationState({ enabled: false }).text, "wyłączona");
});

test("the station shape is the same for /api/config and /api/live stations", () => {
  const cfg = [{ id: "s1", name: "R", enabled: true, inputs: [{ sdp: "" }], streams: [{ id: "str1", enabled: true, codec: "mp3", host: "h", port: 8000, mount: "/a", password: "" }] }];
  const live = [{ id: "s1", name: "R", enabled: true, running: true, inputs: [{ index: 0, signal: false }],
    streams: [{ id: "str1", enabled: true, codec: "mp3", host: "h", port: 8000, mount: "/a", state: "idle" }] }];
  assert.equal(L.stationsShape(cfg), L.stationsShape(live));
  live[0].streams[0].mount = "/b";
  assert.notEqual(L.stationsShape(cfg), L.stationsShape(live));
});

// ---------------------------------------------------------------- fix round 1
test("a configuration reload keeps a clean editor unless its station changed or went away", () => {
  const s1 = { id: "s1", name: "R1", enabled: true, inputs: [], streams: [] };
  const s2 = { id: "s2", name: "R2", enabled: true, inputs: [], streams: [] };
  // another panel renamed s2: the clean s1 editor stays as it is
  assert.equal(L.editorReload("s1", false, [s1, { ...s2, name: "R2 FM" }], s1), "keep");
  // s1 itself changed: reopen it with the new values
  assert.equal(L.editorReload("s1", false, [{ ...s1, enabled: false }, s2], s1), "reopen");
  // s1 was deleted: close the editor
  assert.equal(L.editorReload("s1", false, [s2], s1), "close");
  // unsaved edits are never touched; a new station is not on the server yet
  assert.equal(L.editorReload("s1", true, [{ ...s1, enabled: false }], s1), "keep");
  assert.equal(L.editorReload("s1", true, [s2], s1), "keep");
  assert.equal(L.editorReload("new", false, [s1], null), "keep");
  assert.equal(L.editorReload(null, false, [s1], null), "keep");
});

test("an open draft survives a new login while its station exists", () => {
  const stations = [{ id: "s1" }, { id: "s3" }];
  assert.equal(L.keepDraft("s1", stations), true);
  assert.equal(L.keepDraft("s2", stations), false);
  assert.equal(L.keepDraft("new", stations), true);
  assert.equal(L.keepDraft(null, stations), false);
});

test("a new station is dirty only once something was typed", () => {
  const original = L.draftJson(L.newStation());
  assert.equal(L.draftJson(L.newStation()), original);
  const typed = L.newStation();
  typed.name = "Radio";
  assert.notEqual(L.draftJson(typed), original);
  // panel-only keys do not make a draft dirty
  const s = { id: "s1", name: "R", inputs: [{ sdp: "" }], streams: [{ id: "str1", password: "", password_set: true }] };
  const d = JSON.parse(JSON.stringify(s));
  d.inputs[0]._k = 0;
  assert.equal(L.draftJson(d), L.draftJson(s));
});

test("a station changed in another panel under an open draft is noticed", () => {
  const saved = { id: "s1", name: "R", enabled: true, streams: [{ id: "str1", password_set: true }] };
  assert.equal(L.changedElsewhere(saved, JSON.parse(JSON.stringify(saved))), false);
  assert.equal(L.changedElsewhere(saved, { ...saved, name: "R FM" }), true);
  assert.equal(L.changedElsewhere(saved, undefined), true);  // deleted
  assert.equal(L.changedElsewhere(null, undefined), false);  // a new station
});

test("hand-typed numbers: both decimal separators, a real minus, and errors instead of silent values", () => {
  assert.equal(L.parseNumber("2,5"), 2.5);
  assert.equal(L.parseNumber("2.5"), 2.5);
  assert.equal(L.parseNumber("−3"), -3);
  assert.deepEqual(L.checkNumber("2,5"), { ok: true, value: 2.5, error: "" });
  assert.deepEqual(L.checkNumber(" -6 "), { ok: true, value: -6, error: "" });
  assert.equal(L.checkNumber("abc").ok, false);
  assert.equal(L.checkNumber("").ok, false);
  assert.equal(L.checkNumber("1e3").ok, false);  // only plain decimals
  assert.equal(L.checkNumber("8000", { integer: true }).value, 8000);
  assert.equal(L.checkNumber("80,5", { integer: true }).ok, false);
  assert.match(L.checkNumber("x").error, /liczbę/);
  assert.equal(L.numberText(-3), "-3");
  assert.equal(L.numberText(2.5), "2,5");
});

test("the AAC profiles come from /api/codecs", () => {
  assert.deepEqual([...L.aacCodecs(codecs)].sort(), ["aac", "he-aac", "he-aac-v2"]);
  const renamed = { ...codecs, recommendations: [{ codec: "x-aac", min_kbps: null, max_kbps: null }], mp3_equivalents: [] };
  assert.deepEqual([...L.aacCodecs(renamed)], ["x-aac"]);
});

test("renaming a running station warns that its streams reconnect", () => {
  const saved = { id: "s1", name: "Radio", enabled: true, streams: [{ id: "str1", enabled: true }] };
  assert.equal(L.renameRestartsStreams(saved, { ...saved, name: "Radio Dwa" }), true);
  assert.equal(L.renameRestartsStreams(saved, { ...saved }), false);  // the name unchanged
  assert.equal(L.renameRestartsStreams(null, { ...saved, name: "Nowa" }), false);  // a new station
  assert.equal(L.renameRestartsStreams({ ...saved, enabled: false }, { ...saved, name: "X" }), false);  // not running
  assert.equal(L.renameRestartsStreams(saved, { ...saved, name: "X", enabled: false }), false);  // stops anyway
  assert.equal(L.renameRestartsStreams(saved, { ...saved, name: "X", streams: [{ id: "str1", enabled: false }] }), false);
});

// ---------------------------------------------------------------- Stereo Tool processing (1.1)
const TEST_KEY = "<TESTKEY1234>";

test("licence key shape: the server's rule, and the message never quotes the key", () => {
  assert.equal(L.keyShapeError(""), "");
  assert.equal(L.keyShapeError("   "), "");  // blank = no change
  assert.equal(L.keyShapeError(TEST_KEY), "");
  assert.equal(L.keyShapeError(`  ${TEST_KEY} `), "");  // the server trims blanks
  assert.match(L.keyShapeError("TESTKEY1234"), /„<” .* „>”/);
  assert.match(L.keyShapeError("<TESTKEY1234"), /„<” .* „>”/);
  assert.match(L.keyShapeError("<TESTKĘY1234>"), /ASCII/);
  assert.match(L.keyShapeError("<TEST\tKEY>"), /ASCII/);
  assert.match(L.keyShapeError(`<${"A".repeat(255)}>`), /256/);
  assert.equal(L.keyShapeError(`<${"A".repeat(254)}>`), "");
  for (const bad of ["TESTKEY1234", "<TESTKĘY1234>", `<${"A".repeat(255)}>`]) assert.equal(L.keyShapeError(bad).includes("TESTK"), false);
});

test("preset names: the server's rule (valid_preset_name)", () => {
  for (const ok of ["FM Rock.sts", "a.sts", "Radio_1-b.STS", "x.y.sts", "COM10.sts", "console.sts"]) assert.equal(L.presetNameError(ok), "", ok);
  for (const bad of ["", ".sts", "FM.txt", " FM.sts", "Mój.sts", "a/b.sts", "a\\b.sts", "..sts", "-.sts", " .sts",
    "CON.sts", "nul.sts", "com1.sts", "LPT9.sts", "con .sts", `${"a".repeat(61)}.sts`, "<TESTKEY1234>.sts"])
    assert.notEqual(L.presetNameError(bad), "", bad);
  assert.equal(L.presetNameError(`${"a".repeat(60)}.sts`), "");
});

test("a file name becomes a preset name the server accepts", () => {
  assert.equal(L.presetUploadName("FM Rock.sts"), "FM Rock.sts");
  assert.equal(L.presetUploadName("Mój Łódź preset.sts"), "Moj Lodz preset.sts");
  assert.equal(L.presetUploadName("radio (2).STS"), "radio _2_.STS");
  assert.equal(L.presetUploadName("  ustawienia"), "ustawienia.sts");
  assert.equal(L.presetUploadName("C:\\presety\\x.sts"), "x.sts");
  assert.equal(L.presetUploadName("con.sts"), "con_.sts");
  assert.equal(L.presetUploadName("ąę.sts"), "ae.sts");
  assert.equal(L.presetUploadName("ж.sts"), "preset.sts");
  const long = L.presetUploadName(`${"b".repeat(100)}.sts`);
  assert.equal(long.length, 64);
  assert.equal(L.presetNameError(long), "");
  for (const f of ["Mój Łódź preset.sts", "radio (2).STS", "con.sts", "ж.sts", "  .sts", "....", "<x>"]) assert.equal(L.presetNameError(L.presetUploadName(f)), "", f);
  assert.equal(L.withSts("Strojony"), "Strojony.sts");
  assert.equal(L.withSts(" Strojony.STS "), "Strojony.STS");
  assert.equal(L.withSts(""), "");
});

test("the station body never carries license_key_set; a typed key and the clear flag go through", () => {
  const st = { id: "s1", name: "R", enabled: true, inputs: [], streams: [],
    processing: { enabled: true, license_key: "", preset: "FM.sts", web_port_slot: 2, license_key_set: true } };
  assert.deepEqual(L.stationBody(st).processing, { enabled: true, license_key: "", preset: "FM.sts", web_port_slot: 2 });
  st.processing.license_key_clear = true;
  assert.equal(L.stationBody(st).processing.license_key_clear, true);
  assert.deepEqual(L.newStation().processing, { enabled: false, sources: { aes67: true, icecast: false }, license_key: "", preset: "", web_port_slot: -1 });
});

test("processing states in Polish", () => {
  const p = (x) => ({ enabled: true, preset: "FM.sts", state: "running", reason_code: "", reason: "", latency_ms: 7.7, cpu_pct: 12.34,
    license_valid: true, unlicensed_features: "", web_port: 8100, web_url: "http://127.0.0.1:8100/", retries: 0, retry_in_s: -1, ...x });
  assert.deepEqual(L.processingState(null, true), { kind: "", text: "wyłączony" });
  assert.equal(L.processingState(p({ enabled: false, state: "off" }), true).text, "wyłączony");
  assert.equal(L.processingState(p({}), false).text, "stacja wyłączona");
  assert.equal(L.processingState(p({}), true).kind, "on");
  assert.equal(L.processingState(p({}), true).text, "działa · CPU 12,3 %");
  // spec §2: above 80 % of the processor a warning, in the list and in the editor
  const busy = L.processingState(p({ cpu_pct: 85.4 }), true);
  assert.equal(busy.kind, "warn");
  assert.equal(busy.text, "działa · CPU 85,4 % (ponad 80 %)");
  assert.match(busy.title, /procesor ponad 80 %/);
  assert.equal(L.processingState(p({ cpu_pct: 80 }), true).kind, "on");  // 80 % itself is fine
  assert.match(L.cpuWarning(p({ cpu_pct: 85.4 })), /^Stereo Tool zajmuje 85,4 % czasu procesora \(ponad 80 %\)/);
  assert.equal(L.cpuWarning(p({ cpu_pct: 79.9 })), "");
  assert.equal(L.cpuWarning(p({ cpu_pct: 95, state: "bypass", reason_code: "too_slow" })), "");  // not running: the state says it
  assert.equal(L.cpuWarning(p({ cpu_pct: 95, enabled: false })), "");
  assert.equal(L.processingState(p({ state: "bypass", reason_code: "starting", reason: "uruchamianie Stereo Tool" }), true).kind, "warn");
  const slow = L.processingState(p({ state: "bypass", reason_code: "too_slow", reason: "Stereo Tool nie nadąża (…) — sygnał bez processingu", retry_in_s: 25 }), true);
  assert.equal(slow.kind, "warn");
  assert.equal(slow.text, "nie nadąża · ponowna próba za 25 s");
  assert.match(slow.title, /sygnał bez processingu/);
  assert.equal(L.processingState(p({ state: "bypass", reason_code: "too_slow", retry_in_s: 125 }), true).text, "nie nadąża · ponowna próba za 2 min 5 s");
  assert.equal(L.processingState(p({ state: "bypass", reason_code: "too_slow", retry_in_s: -1 }), true).text, "nie nadąża");
  const lic = L.processingState(p({ state: "bypass", reason_code: "licence", license_valid: false, unlicensed_features: "Fake: Declipper" }), true);
  assert.equal(lic.kind, "err");
  assert.equal(lic.text, "licencja: brak Fake: Declipper");
  assert.equal(L.processingState(p({ state: "bypass", reason_code: "crash" }), true).text, "awaria: uruchom ponownie usługę");
  assert.equal(L.processingState(p({ state: "error", reason_code: "setup", reason: "nie można wczytać presetu" }), true).text, "nie można wczytać presetu");
  assert.equal(L.processingState(p({ state: "bypass", reason_code: "saving" }), true).text, "zapis presetu…");
  // the crash-loop guard: off after an unclean end of the service, until restarted by hand
  const held = L.processingState(p({ state: "error", reason_code: "previous_crash", reason: "awaria przy poprzednim uruchomieniu — processing wyłączony, uruchom ponownie ręcznie" }), true);
  assert.equal(held.kind, "err");
  assert.equal(held.text, "wyłączony po awarii usługi · uruchom ponownie processing");
  assert.match(held.title, /awaria przy poprzednim uruchomieniu/);
  // configured, but the playing source is not one the processing is applied to: neutral, not an error
  const bypassed = L.processingState(p({ state: "bypass", reason_code: "source_bypassed", reason: "źródło bez processingu — grające źródło stacji nie jest wybrane do processingu (Stereo Tool czeka)" }), true);
  assert.equal(bypassed.kind, "");
  assert.equal(bypassed.text, "źródło bez processingu");
  assert.match(bypassed.title, /nie jest wybrane do processingu/);
  const none = L.processingState(p({ state: "bypass", reason_code: "no_source", reason: "processing skonfigurowany, ale nie wybrano żadnego źródła — sygnał stacji idzie bez processingu" }), true);
  assert.equal(none.kind, "warn");
  assert.equal(none.text, "nie wybrano źródła processingu");
  assert.match(none.title, /nie wybrano żadnego źródła/);
  assert.equal(L.processingState(p({ state: "off", web_port: 0 }), true).kind, "err");
  assert.equal(L.fmtPct(12.34), "12,3 %");
  assert.equal(L.fmtMs(7.66), "7,7 ms");
});

test("licence warning, Stereo Tool web interface and its note", () => {
  const p = { enabled: true, state: "running", reason_code: "", license_valid: true, unlicensed_features: "", web_port: 8100, web_url: "http://127.0.0.1:8100/" };
  assert.equal(L.licenceWarning(p), "");
  assert.equal(L.licenceWarning({ ...p, license_valid: false }), "");  // not checked yet
  assert.match(L.licenceWarning({ ...p, state: "bypass", reason_code: "licence", license_valid: false, unlicensed_features: "Fake: Declipper, Fake: Multiband" }),
    /nie obejmuje funkcji: Fake: Declipper, Fake: Multiband/);
  assert.match(L.licenceWarning({ ...p, state: "bypass", reason_code: "licence", license_valid: false }), /nie obejmuje funkcji/);
  assert.equal(L.webUiUrl(p), "http://127.0.0.1:8100/");
  assert.equal(L.webUiUrl({ ...p, state: "bypass" }), "http://127.0.0.1:8100/");  // up, bypassed: still tunable
  assert.equal(L.webUiUrl({ ...p, web_port: 0, web_url: "" }), "");
  assert.equal(L.webUiUrl({ ...p, state: "off" }), "");
  assert.equal(L.webUiUrl({ ...p, state: "error" }), "");
  assert.equal(L.webUiUrl({ ...p, web_port: 70000 }), "");
  assert.equal(L.webUiUrl({ ...p, web_url: "http://evil.example/" }), "http://127.0.0.1:8100/");  // only ever 127.0.0.1
  assert.equal(L.webUiUrl(null), "");
  assert.equal(L.isLocalHost("127.0.0.1"), true);
  assert.equal(L.isLocalHost("localhost"), true);
  assert.equal(L.isLocalHost("[::1]"), true);
  assert.equal(L.isLocalHost("192.168.1.20"), false);
});

test("preset choices keep a preset that is not uploaded", () => {
  const presets = [{ name: "A.sts" }, { name: "b.sts" }];
  assert.deepEqual(L.presetChoices(presets, "a.STS").map((o) => o.value), ["", "A.sts", "b.sts"]);
  assert.equal(L.presetChoices(presets, "a.STS").find((o) => o.selected).value, "A.sts");  // any case
  const missing = L.presetChoices(presets, "Gone.sts");
  assert.deepEqual(missing.at(-1), { value: "Gone.sts", label: "Gone.sts (nie ma go w folderze presetów)", selected: true, missing: true });
  assert.equal(L.presetChoices(presets, "")[0].selected, true);
  assert.equal(L.presetChoices([], "")[0].label, "— wybierz preset —");
});

test("the station shape includes processing (switch and preset)", () => {
  const cfg = [{ id: "s1", name: "R", enabled: true, inputs: [], streams: [], processing: { enabled: true, preset: "A.sts", license_key: "", web_port_slot: 0 } }];
  const live = [{ id: "s1", name: "R", enabled: true, running: true, inputs: [], streams: [], processing: { enabled: true, preset: "A.sts", state: "running" } }];
  assert.equal(L.stationsShape(cfg), L.stationsShape(live));
  live[0].processing.preset = "B.sts";
  assert.notEqual(L.stationsShape(cfg), L.stationsShape(live));
  assert.equal(L.stationsShape([{ id: "s1", inputs: [], streams: [] }]), L.stationsShape([{ id: "s1", inputs: [], streams: [], processing: { enabled: false, preset: "" } }]));
});

test("the Stereo Tool library line, also after a crash", () => {
  assert.deepEqual(L.libraryText(null), { text: "Stereo Tool", warn: false });
  assert.deepEqual(L.libraryText({ checked: false, loading: true }), { text: "Stereo Tool: wczytywanie biblioteki…", warn: false });
  assert.deepEqual(L.libraryText({ checked: true, loading: false, available: true, version_text: "11.08", abandoned: 0 }), { text: "Stereo Tool 11.08", warn: false });
  assert.deepEqual(L.libraryText({ checked: true, available: false, error: "brak biblioteki", abandoned: 0 }), { text: "Stereo Tool niedostępny: brak biblioteki", warn: true });
  assert.deepEqual(L.libraryText({ checked: true, available: true, version_text: "11.08", abandoned: 1 }),
    { text: "Stereo Tool 11.08: awaria Stereo Tool — uruchom ponownie usługę Bounce Encoder", warn: true });
  assert.equal(L.plural(64, "preset", "presety", "presetów"), "presety");
});

test("aes67 helpers", () => {
  assert.equal(L.aes67DefaultAddress(0), "239.69.110.1");
  assert.equal(L.aes67DefaultAddress(-1), "");
  assert.equal(L.aes67AddressError(""), "");
  assert.equal(L.aes67AddressError("239.1.2.3"), "");
  assert.match(L.aes67AddressError("10.0.0.1"), /239/);
  assert.match(L.aes67AddressError("239.1.2"), /239/);
  assert.equal(L.aes67StateLabel({ state: "sending", address: "239.69.110.1" }), "nadaje · 239.69.110.1");
  assert.equal(L.aes67StateLabel({ state: "waiting_for_ptp", reason: "czeka na zegar PTP" }), "czeka na zegar PTP");
  assert.equal(L.aes67Dot({ state: "sending", conflict: "" }), "ok");
  assert.equal(L.aes67Dot({ state: "sending", conflict: "X (127.0.0.2)" }), "warn");
  assert.equal(L.aes67Dot({ state: "holdover" }), "warn");
  assert.equal(L.aes67Dot({ state: "error" }), "err");
  assert.equal(L.aes67Dot({ state: "off" }), "off");
});

test("meter wall: positions and ticks follow the reference level", () => {
  assert.equal(L.meterTopRel(-9), 9);
  assert.equal(L.meterPos(0, -9), 1);           // full scale at the top
  assert.equal(L.meterPos(-59, -9), 0);         // -50 under the reference at the bottom
  assert.ok(Math.abs(L.meterPos(-9, -9) - 50 / 59) < 1e-9);
  assert.equal(L.meterPos(-200, -9), 0);
  assert.equal(L.meterPos(6, -9), 1);           // clamped
  const t = L.meterTicks(-9);
  assert.deepEqual(t.map((x) => x.label), ["FS", "+5", "0", "−3", "−6", "−10", "−15", "−20", "−25", "−30", "−40", "−50"]);
  const t0 = L.meterTicks(0);                    // reference at full scale: nothing above 0
  assert.equal(t0[0].label, "FS");
  assert.ok(!t0.some((x) => x.label === "+5"));
  const t18 = L.meterTicks(-18);                 // top +18: +5 drawn, FS at 18
  assert.equal(t18[0].rel, 18);
  assert.equal(L.meterZone(0), "red");
  assert.equal(L.meterZone(-0.1), "green");
});

test("meter wall: PPM ballistics (instant attack, 20 dB in 1.7 s, 2 s hold, clip lamp)", () => {
  let s = { level: -120, hold: -120, holdAt: 0, clipAt: -1e9 };
  s = L.meterStep(s, -10, 0, 50);
  assert.equal(s.level, -10);
  s = L.meterStep(s, -120, 1700, 1700);
  assert.ok(Math.abs(s.level - -30) < 1e-6);
  assert.equal(s.hold, -10);                    // held
  s = L.meterStep(s, -120, 2100, 400);
  assert.ok(s.hold < -10);                      // released after 2 s
  s = L.meterStep(s, -0.05, 2200, 100);
  assert.ok(L.meterClip(s, 4100));
  assert.ok(!L.meterClip(s, 4300));
});

test("meter wall: which screen shows without a session", () => {
  assert.equal(L.authScreen({ password_set: false }, { groups: [{}] }), "setup");
  assert.equal(L.authScreen({ password_set: true }, { groups: [] }), "login");
  assert.equal(L.authScreen({ password_set: true }, null), "login");
  assert.equal(L.authScreen({ password_set: true }, { groups: [{ station: "A", meters: [{}] }] }), "meters");
});

test("meter wall: decay does not depend on the frame rate", () => {
  for (const fps of [10, 60, 1000]) {
    const dt = 1000 / fps;
    const steps = Math.round(1700 / dt);
    let s = { level: -10, hold: -10, holdAt: 0, clipAt: -1e9 };
    for (let i = 1; i <= steps; i++) s = L.meterStep(s, -120, i * dt, dt);
    assert.ok(Math.abs(s.level - -30) < 1e-6, `fps ${fps}: level ${s.level}`);
  }
});

test("meter wall: odd time steps and silence", () => {
  const st = { level: -10, hold: -10, holdAt: 0, clipAt: -1e9 };
  assert.equal(L.meterStep(st, -120, 100, 0).level, -10);          // no time, no fall
  assert.equal(L.meterStep(st, -120, 100, 1e9).level, -120);       // long gap: back to the peak
  assert.equal(L.meterStep(st, -120, 100, Infinity).level, -120);
  assert.deepEqual(L.meterStep(st, -Infinity, 100, 50), L.meterStep(st, -120, 100, 50));
});

test("meter wall: NaN or missing peak and time never poison the state", () => {
  const bad = [NaN, undefined];
  let s = { level: -120, hold: -120, holdAt: 0, clipAt: -1e9 };
  for (const p of bad) for (const dt of bad) s = L.meterStep(s, p, 100, dt);
  for (const v of [s.level, s.hold, s.holdAt, s.clipAt]) assert.ok(!Number.isNaN(v));
  s = L.meterStep(s, -5, 200, 50);
  assert.equal(s.level, -5);                    // a later real peak still registers
  assert.equal(s.hold, -5);
});

test("meter wall: a negative time step does not raise the level", () => {
  const st = { level: -30, hold: -30, holdAt: 0, clipAt: -1e9 };
  assert.equal(L.meterStep(st, -120, 100, -1000).level, -30);
  assert.equal(L.meterStep(st, -120, 100, -Infinity).level, -30);
});

test("meter wall: clip lamp is off at exactly 2 s after the clip", () => {
  const s = { level: -0.05, hold: -0.05, holdAt: 2200, clipAt: 2200 };
  assert.ok(L.meterClip(s, 4199));              // lit until 2000 ms
  assert.ok(!L.meterClip(s, 4200));             // off at exactly 2000 ms
});

test("meter wall: non-finite positions and missing auth state", () => {
  assert.equal(L.meterPos(NaN, -9), 0);
  assert.equal(L.meterPos(undefined, -9), 0);
  assert.equal(L.meterPos(Infinity, -9), 1);
  assert.equal(L.meterPos(-Infinity, -9), 0);
  assert.equal(L.authScreen(null, { groups: [{}] }), "setup");
  assert.equal(L.authScreen(undefined, null), "setup");
});

// ---------------------------------------------------------------- Bounce Encoder 1.4: source, Icecast input, export and import
test("1.4 defaults: a new station carries every new object (rule R4: the editor sends it whole)", () => {
  assert.deepEqual(L.newSource(), { primary: "aes67", failover: false, silence_dbfs: -50, silence_s: 10, return_s: 10 });
  assert.deepEqual(L.newIcecastInput(), { enabled: false, url: "", user: "", password: "", gain_db: 0, delay_s: 0, meter: false });
  const st = L.newStation();
  assert.deepEqual(st.source, L.newSource());
  assert.deepEqual(st.icecast_input, L.newIcecastInput());
  assert.deepEqual(st.processing.sources, { aes67: true, icecast: false });
  // objects are never shared between stations
  st.source.failover = true;
  st.processing.sources.icecast = true;
  assert.equal(L.newStation().source.failover, false);
  assert.equal(L.newStation().processing.sources.icecast, false);
  // the body keeps all of it and drops only the panel-only keys and password_set
  const body = L.stationBody({ ...L.newStation(), icecast_input: { ...L.newIcecastInput(), password_set: true, _x: 1 } });
  assert.deepEqual(Object.keys(body.icecast_input), ["enabled", "url", "user", "password", "gain_db", "delay_s", "meter"]);
  assert.deepEqual(body.source, L.newSource());
  assert.deepEqual(body.processing.sources, { aes67: true, icecast: false });
});

test("1.4 an older station copy gets the new objects with defaults; the processing sources follow the old switch", () => {
  const old = { id: "s1", name: "R", inputs: [], streams: [], processing: { enabled: true, preset: "A.sts" } };
  L.withSourceObjects(old);
  assert.deepEqual(old.source, L.newSource());
  assert.deepEqual(old.icecast_input, L.newIcecastInput());
  assert.deepEqual(old.processing.sources, { aes67: true, icecast: false });
  const kept = L.withSourceObjects({ source: { primary: "icecast" }, icecast_input: { enabled: true, url: "http://a:1/x", password_set: true },
    processing: { enabled: false, sources: { aes67: false, icecast: true } } });
  assert.equal(kept.source.primary, "icecast");
  assert.equal(kept.source.silence_s, 10);
  assert.equal(kept.icecast_input.password_set, true);
  assert.equal(kept.icecast_input.gain_db, 0);
  assert.deepEqual(kept.processing.sources, { aes67: false, icecast: true });
});

test("1.4 the source rules the server checks (spec §4): Icecast main source and failover", () => {
  const st = (over) => ({ inputs: [{ enabled: true }], icecast_input: { enabled: true }, source: { ...L.newSource(), ...over } });
  assert.deepEqual(L.sourceRules(st({})), { icecast: true, aes67: true, failover: true });
  assert.equal(L.sourceRules({ inputs: [{ enabled: false }], icecast_input: { enabled: true } }).failover, false);
  assert.equal(L.sourceRules({ inputs: [{ enabled: true }], icecast_input: { enabled: false } }).failover, false);
  // switching the Icecast input off sends the main source back to AES67 and the failover off
  const a = st({ primary: "icecast", failover: true });
  a.icecast_input.enabled = false;
  assert.equal(L.fixSource(a), true);
  assert.equal(a.source.primary, "aes67");
  assert.equal(a.source.failover, false);
  // no enabled AES67 input: the failover goes off, the Icecast main source stays
  const b = st({ primary: "icecast", failover: true });
  b.inputs[0].enabled = false;
  assert.equal(L.fixSource(b), true);
  assert.equal(b.source.primary, "icecast");
  assert.equal(b.source.failover, false);
  assert.equal(L.fixSource(st({ failover: true })), false);  // nothing to fix
  // the ranges of the failover fields (spec §4)
  const l = L.LIMITS;
  assert.deepEqual([l.silenceDbfsMin, l.silenceDbfsMax, l.silenceSMin, l.silenceSMax, l.returnSMin, l.returnSMax], [-80, -20, 2, 120, 2, 600]);
});

test("1.4 processing: the sources are chosen, and none chosen is warned about", () => {
  assert.equal(L.processingSourcesWarning({ enabled: true, sources: { aes67: true, icecast: false } }), "");
  assert.equal(L.processingSourcesWarning({ enabled: true, sources: { aes67: false, icecast: true } }), "");
  assert.match(L.processingSourcesWarning({ enabled: true, sources: { aes67: false, icecast: false } }), /Nie wybrano żadnego źródła/);
  assert.equal(L.processingSourcesWarning({ enabled: false, sources: { aes67: false, icecast: false } }), "");
});

test("1.4 Icecast address: the rules and the words of the server", () => {
  const err = (u) => L.icecastUrlError(u);
  assert.equal(err("http://stream.example.pl:8000/radio.mp3"), "");
  assert.equal(err("HTTP://Stream.Example/x?y=1"), "");
  assert.equal(err("http://192.168.1.20"), "");          // no path: "/"
  assert.equal(err("http://host?x=1"), "");
  assert.equal(err("http://my_host-1.example:65535/a"), "");
  assert.equal(err(""), "podaj adres strumienia (np. http://serwer:8000/radio.mp3)");
  assert.equal(err("https://stream.example/x"), "HTTPS nie jest obsługiwane");
  assert.equal(err("HTTPS://stream.example/x"), "HTTPS nie jest obsługiwane");
  assert.equal(err("ftp://x/y"), "adres musi zaczynać się od „http://”");
  assert.equal(err("stream.example/x"), "adres musi zaczynać się od „http://”");
  assert.equal(err("http://a b/x"), "adres nie może zawierać spacji ani znaków sterujących");
  assert.equal(err("http://a/x\n"), "adres nie może zawierać spacji ani znaków sterujących");
  assert.match(err("http://user:pass@host/x"), /^nieprawidłowa nazwa serwera/);
  assert.match(err("http://ho$t/x"), /^nieprawidłowa nazwa serwera/);
  assert.match(err("http://zażółć.pl/x"), /^nieprawidłowa nazwa serwera/);
  assert.equal(err("http:///x"), "w adresie brakuje nazwy serwera");
  assert.equal(err("http://:8000/x"), "w adresie brakuje nazwy serwera");
  for (const bad of ["http://h:0/x", "http://h:65536/x", "http://h:/x", "http://h:80a/x", "http://h:123456/x"])
    assert.equal(err(bad), "port w adresie musi być w zakresie 1–65535", bad);
  assert.equal(err(`http://h/${"a".repeat(1030)}`), "adres może mieć najwyżej 1024 bajty");
  assert.equal(err(`http://h/${"a".repeat(1010)}`), "");  // 1017 bytes: fine
  assert.deepEqual(L.parseIcecastUrl("http://Host.example:8001/a/b?c"), { host: "Host.example", port: 8001, path: "/a/b?c" });
  assert.deepEqual(L.parseIcecastUrl("http://h?x"), { host: "h", port: 80, path: "/?x" });
});

test("1.4 the stored Icecast password follows the server (host without case, and port)", () => {
  const saved = { url: "http://Stream.Example:8000/a.mp3", password_set: true };
  assert.equal(L.icecastServerChanged(saved.url, "http://stream.example:8000/other"), false);
  assert.equal(L.icecastServerChanged(saved.url, "http://stream.example:8001/a.mp3"), true);
  assert.equal(L.icecastServerChanged(saved.url, "http://other.example:8000/a.mp3"), true);
  assert.equal(L.icecastServerChanged(saved.url, "stream.example"), true);  // an address that does not parse is another server
  assert.equal(L.icecastPasswordDropped(saved, { url: "http://other:8000/a", password: "" }), true);
  assert.equal(L.icecastPasswordDropped(saved, { url: "http://other:8000/a", password: "nowe" }), false);
  assert.equal(L.icecastPasswordDropped(saved, { url: "http://stream.example:8000/z", password: "" }), false);
  assert.equal(L.icecastPasswordDropped({ ...saved, password_set: false }, { url: "http://other:8000/a", password: "" }), false);
  assert.equal(L.icecastPasswordDropped(null, { url: "http://other:8000/a", password: "" }), false);
  // no hint while the new address is still half typed (it does not parse yet)
  for (const half of ["", "h", "http://", "http://other:", "http://other:80x/a"])
    assert.equal(L.icecastPasswordDropped(saved, { url: half, password: "" }), false, half);
  assert.equal(L.icecastPasswordDropped(saved, { url: "http://oth", password: "" }), true);  // parses, names another server
});

test("1.4 the state of the station source in Polish", () => {
  const st = (source, over = {}) => ({ enabled: true, running: true, source: { primary: "aes67", playing: "aes67", on_backup: false, reason: "", ...source }, ...over });
  assert.deepEqual(L.sourceStateText(null), { kind: "", text: "—" });
  assert.deepEqual(L.sourceStateText({ enabled: true }), { kind: "", text: "—" });  // a server without the 1.4 status
  assert.deepEqual(L.sourceStateText(st({})), { kind: "on", text: "gra: wejścia AES67" });
  assert.deepEqual(L.sourceStateText(st({ primary: "icecast", playing: "icecast" })), { kind: "on", text: "gra: wejście Icecast" });
  assert.deepEqual(L.sourceStateText(st({ primary: "aes67", playing: "icecast", on_backup: true, reason: "brak sygnału AES67" })),
    { kind: "warn", text: "gra: wejście Icecast · na zapasie: brak sygnału AES67" });
  assert.deepEqual(L.sourceStateText(st({ primary: "icecast", playing: "aes67", on_backup: true, reason: "cisza w strumieniu Icecast" })),
    { kind: "warn", text: "gra: wejścia AES67 · na zapasie: cisza w strumieniu Icecast" });
  assert.equal(L.sourceStateText(st({ on_backup: true, playing: "icecast" })).text, "gra: wejście Icecast · na zapasie");  // no reason given
  assert.equal(L.sourceStateText(st({}, { enabled: false })).text, "stacja wyłączona");
  assert.equal(L.sourceStateText(st({}, { running: false })).kind, "");  // enabled but not running: no green
});

test("1.4 the state of the Icecast input in Polish", () => {
  const ic = (x) => ({ state: "playing", error: "", retry_in_s: 0, codec: "MP3", sample_rate: 44100, channels: 2, bitrate_kbps: 128, ...x });
  assert.deepEqual(L.icecastState(null, true), { kind: "", text: "—" });
  assert.equal(L.icecastState(ic({}), false).text, "stacja wyłączona");
  assert.deepEqual(L.icecastState(ic({ state: "off" }), true), { kind: "", text: "wyłączone" });
  assert.deepEqual(L.icecastState(ic({ state: "connecting" }), true), { kind: "warn", text: "łączy się…" });
  // connected, but the buffer is filling (or ran dry): nothing plays yet
  assert.deepEqual(L.icecastState(ic({ state: "buffering" }), true), { kind: "warn", text: "buforowanie…" });
  assert.deepEqual(L.icecastState(ic({}), true), { kind: "on", text: "gra: MP3 128 kb/s 44,1 kHz stereo" });
  assert.equal(L.icecastState(ic({ codec: "FLAC", bitrate_kbps: 0, sample_rate: 48000, channels: 1 }), true).text, "gra: FLAC 48 kHz mono");
  assert.equal(L.icecastState(ic({ codec: "", bitrate_kbps: 0, sample_rate: 0, channels: 0 }), true).text, "gra: strumień");
  // an error and the next try go together
  assert.deepEqual(L.icecastState(ic({ state: "error", error: "serwer odpowiedział 404", retry_in_s: 5 }), true),
    { kind: "err", text: "brak strumienia: serwer odpowiedział 404, ponowne łączenie za 5 s" });
  assert.equal(L.icecastState(ic({ state: "error", error: "błędny login (401)", retry_in_s: 125 }), true).text,
    "brak strumienia: błędny login (401), ponowne łączenie za 2 min 5 s");
  assert.equal(L.icecastState(ic({ state: "error", error: "HTTPS nie jest obsługiwane", retry_in_s: 0 }), true).text, "brak strumienia: HTTPS nie jest obsługiwane");
  assert.equal(L.icecastState(ic({ state: "error", error: "", retry_in_s: 0 }), true).text, "brak strumienia: błąd połączenia");
  assert.equal(L.icecastFormat(ic({ channels: 6 })), "MP3 128 kb/s 44,1 kHz 6 kan.");
});

test("1.4 the processing reasons of the source switch", () => {
  const p = (reason_code) => ({ enabled: true, state: "bypass", reason_code, reason: "", retry_in_s: -1 });
  assert.deepEqual(L.processingState(p("source_bypassed"), true), { kind: "", text: "źródło bez processingu", title: "źródło bez processingu" });
  assert.equal(L.processingState(p("no_source"), true).kind, "warn");
  assert.equal(L.processingState(p("no_source"), true).text, "nie wybrano źródła processingu");
});

test("1.4 export: the file name comes from Content-Disposition", () => {
  assert.equal(L.exportFileName('attachment; filename="bounce-encoder-Studio-2026-12-08.json"'), "bounce-encoder-Studio-2026-12-08.json");
  assert.equal(L.exportFileName("attachment; filename=plik.json"), "plik.json");
  assert.equal(L.exportFileName('attachment; filename="../../etc/x.json"'), "x.json");  // never a path
  assert.equal(L.exportFileName(null), "bounce-encoder.json");
  assert.equal(L.exportFileName('attachment; filename=""'), "bounce-encoder.json");
  assert.match(L.EXPORT_SECRETS_WARNING, /Chroń go jak hasło\.$/);
});

test("1.4 import preview: what changes, what is switched off, the warnings", () => {
  const preview = {
    ok: true, errors: [], notices: ["Stacja „Radio”: opóźnienie zaokrąglone do 0,1 s"],
    warnings: [{ field: "stations[1].icecast_input.password", message: "Stacja Jazz: wejście Icecast ma użytkownika, ale nie ma hasła — wpisz je po imporcie" }],
    stations: { added: ["Jazz"], changed: ["Radio", "Rock"], removed: [] },
    streams_disabled: [{ station: "Radio", mount: "/radio.mp3" }],
    settings_changed: ["http_port", "meter_reference_dbfs"],
  };
  const lines = L.importPreviewLines(preview);
  const text = lines.map((l) => `${l.kind}: ${l.text}`);
  assert.deepEqual(text, [
    "info: Stacje dodane (1): „Jazz”",
    "info: Stacje zmienione (2): „Radio”, „Rock”",
    "info: Ustawienia wspólne, które się zmienią: port panelu, poziom odniesienia mierników",
    "warn: Zmienia się adres lub port panelu: nowy adres zadziała po ponownym uruchomieniu usługi, a panel pod starym adresem przestanie działać.",
    "warn: Strumień „/radio.mp3” stacji „Radio” zostanie wyłączony: brak hasła (wpisz je po imporcie i włącz strumień).",
    "warn: Stacja Jazz: wejście Icecast ma użytkownika, ale nie ma hasła — wpisz je po imporcie",
    "warn: Stacja „Radio”: opóźnienie zaokrąglone do 0,1 s",
  ]);
  // after the import itself: the past tense
  const done = L.importPreviewLines(preview, { done: true }).map((l) => l.text);
  assert.ok(done.includes("Ustawienia wspólne, które się zmieniły: port panelu, poziom odniesienia mierników"));
  assert.ok(done.includes("Strumień „/radio.mp3” stacji „Radio” został wyłączony: brak hasła (wpisz je i włącz strumień)."));
  assert.deepEqual(L.importPreviewLines({ ok: true, errors: [], warnings: [], notices: [], streams_disabled: [], settings_changed: [],
    stations: { added: [], changed: [], removed: ["Stara"] } }).map((l) => l.text), ["Stacje usunięte (1): „Stara”"]);
  assert.deepEqual(L.importPreviewLines({ ok: true, stations: { added: [], changed: [], removed: [] } }).map((l) => l.text), ["Stacje bez zmian."]);
  assert.match(L.importPreviewLines({ ok: true, stations: {}, settings_changed: ["interface_ip"] }).map((l) => l.text).join("\n"), /karta sieciowa AoIP/);
  assert.match(L.importPreviewLines({ ok: true, stations: {}, settings_changed: ["aoip_bind_card"] }).map((l) => l.text).join("\n"), /aoip_bind_card/);
  assert.equal(L.importPreviewLines({ ok: true, stations: {}, settings_changed: ["interface_ip"] }).some((l) => l.kind === "warn" && /karta sieciowa/.test(l.text)), true);
  // errors come first and no "no changes" line is added next to them
  const bad = L.importPreviewLines({ ok: false, errors: [{ field: "stations", message: "to nie jest plik konfiguracji Bounce Encoder" }],
    stations: { added: [], changed: [], removed: [] } });
  assert.deepEqual(bad, [{ kind: "err", text: "to nie jest plik konfiguracji Bounce Encoder" }]);
  assert.deepEqual(L.importPreviewLines(null), [{ kind: "info", text: "Stacje bez zmian." }]);
});

test("1.4 import errors: the preview shape and the plain { error } shape both read", () => {
  assert.deepEqual(L.importErrors(400, { ok: false, errors: [{ field: "x", message: "a" }, { field: "", message: "b" }] }), ["a", "b"]);
  assert.deepEqual(L.importErrors(400, { error: "nieprawidłowy JSON" }), ["nieprawidłowy JSON"]);
  assert.deepEqual(L.importErrors(413, { error: "treść żądania jest za duża" }), ["treść żądania jest za duża"]);
  assert.deepEqual(L.importErrors(413, null), ["plik jest za duży (najwyżej 1 MB)"]);
  assert.deepEqual(L.importErrors(500, "oops"), ["Błąd importu (HTTP 500)"]);
  assert.deepEqual(L.importErrors(400, { errors: [] }), ["Błąd importu (HTTP 400)"]);
});

test("1.5 PTP role: labels, hints, default for an old configuration", () => {
  assert.deepEqual(L.PTP_ROLES.map((r) => r.value), ["slave", "auto", "preferred"]);
  assert.equal(L.ptpRoleLabel("slave"), "tylko slave");
  assert.equal(L.ptpRoleLabel("auto"), "automatyczna");
  assert.equal(L.ptpRoleLabel("preferred"), "preferowany master");
  assert.equal(L.ptpRoleLabel(undefined), "tylko slave");  // an old configuration or status
  assert.equal(L.ptpRoleLabel(""), "tylko slave");
  assert.equal(L.ptpRoleLabel("grandmaster"), "grandmaster");  // unknown: shown as it is
  assert.equal(L.ptpRoleHint("slave"), "Komputer nigdy nie nadaje zegara PTP.");
  assert.equal(L.ptpRoleHint("auto"), "Komputer zostaje masterem tylko wtedy, gdy w sieci nie ma lepszego zegara.");
  assert.equal(L.ptpRoleHint("preferred"), "Uwaga: komputer może przejąć zegar całej sieci AoIP.");
  assert.equal(L.ptpRoleHint("bogus"), "");
});

test("1.5 PTP role warning shows whenever the role is not slave", () => {
  assert.equal(L.ptpRoleWarningVisible("slave"), false);
  assert.equal(L.ptpRoleWarningVisible(undefined), false);
  assert.equal(L.ptpRoleWarning("slave"), "");
  for (const r of ["auto", "preferred", "weird"]) {
    assert.equal(L.ptpRoleWarningVisible(r), true);
    assert.equal(L.ptpRoleWarning(r),
      "Jeśli masterem zegara w sieci ma być Orban, zostaw „tylko slave” — inaczej enkoder może przejąć zegar całej sieci.");
  }
  assert.equal(L.ptpPrioritiesEnabled("slave"), false);
  assert.equal(L.ptpPrioritiesEnabled("auto"), true);
  assert.equal(L.ptpPrioritiesEnabled("preferred"), true);
});

test("1.5 PTP priorities: 0 to 255, whole numbers; priority 1 follows the role like in BounceAES Master", () => {
  for (const ok of ["0", "250", "255", " 128 "]) assert.equal(L.checkPtpPriority(ok, "P").ok, true, ok);
  for (const bad of ["", "-1", "256", "1,5", "abc", "1000"]) {
    const r = L.checkPtpPriority(bad, "Priorytet PTP 1");
    assert.equal(r.ok, false, bad);
    assert.equal(r.error, "Priorytet PTP 1: wpisz liczbę całkowitą od 0 do 255");
  }
  assert.equal(L.checkPtpPriority("42", "P").value, 42);
  const good = L.ptpSettingsCheck({ role: "auto", prio1: "250", prio2: "128" });
  assert.deepEqual(good, { values: { ptp_role: "auto", ptp_priority1: 250, ptp_priority2: 128 }, errors: [] });
  const bad = L.ptpSettingsCheck({ role: "slave", prio1: "300", prio2: "x" });
  assert.deepEqual(bad.errors, ["Priorytet PTP 1: wpisz liczbę całkowitą od 0 do 255", "Priorytet PTP 2: wpisz liczbę całkowitą od 0 do 255"]);
  assert.equal(L.priority1ForRole("preferred", 250), 100);
  assert.equal(L.priority1ForRole("auto", 100), 250);
  assert.equal(L.priority1ForRole("preferred", 77), 77);
  assert.equal(L.priority1ForRole("slave", 250), 250);
});

test("1.5 priority 1 on a role change: empty or invalid is unset and gets the role default, never 0", () => {
  for (const unset of ["", "  ", "abc", "1,5", "-1", "256", NaN, null, undefined, 1.5]) {
    assert.equal(L.priority1ForRole("slave", unset), 250, String(unset));
    assert.equal(L.priority1ForRole("auto", unset), 250, String(unset));
    assert.equal(L.priority1ForRole("preferred", unset), 100, String(unset));
  }
  assert.equal(L.priority1ForRole("preferred", ""), 100);
  assert.equal(L.priority1ForRole("auto", "100"), 250);
  assert.equal(L.priority1ForRole("preferred", " 250 "), 100);
  assert.equal(L.priority1ForRole("auto", "0"), 0);  // a typed 0 is a real value
  assert.equal(L.priority1ForRole("slave", 100), 100);  // preferred -> slave keeps 100 (a slave never sends)
  assert.equal(L.priority1ForRole("slave", "100"), 100);
});

test("1.5 the settings control that a server error names", () => {
  for (const [f, id] of [["ptp_priority1", "#set-prio1"], ["ptp_priority2", "#set-prio2"], ["icecast_interface_ip", "#set-icecast-iface"],
    ["ptp_domain", "#set-domain"], ["interface_ip", "#set-iface"]]) assert.equal(L.settingsFieldControl(f), id, f);
  assert.equal(L.settingsFieldControl(""), "");
  assert.equal(L.settingsFieldControl("stations"), "");
  assert.equal(L.settingsFieldControl("constructor"), "");
});

test("1.5 network settings defaults and the interface options", () => {
  assert.deepEqual(L.networkSettingsDefaults({}), { ptp_role: "slave", ptp_priority1: 250, ptp_priority2: 128, icecast_interface_ip: "" });
  assert.deepEqual(L.networkSettingsDefaults({ ptp_role: "preferred", ptp_priority1: 0, ptp_priority2: 0, icecast_interface_ip: "10.0.0.5" }),
    { ptp_role: "preferred", ptp_priority1: 0, ptp_priority2: 0, icecast_interface_ip: "10.0.0.5" });  // 0 is a value, not "missing"
  const ifs = [{ name: "en0", description: "Ethernet", ipv4: "192.168.1.10", up: true }, { name: "en1", ipv4: "10.0.0.2", up: false }, { name: "lo0", ipv4: "" }];
  const opts = L.interfaceOptions(ifs, "", L.ICECAST_IFACE_AUTO);
  assert.deepEqual(opts, [
    { value: "", label: "automatycznie (system)" },
    { value: "192.168.1.10", label: "192.168.1.10 · Ethernet" },
    { value: "10.0.0.2", label: "10.0.0.2 · en1 (rozłączona)" },
  ]);
  // a configured address that is gone stays selectable
  const gone = L.interfaceOptions(ifs, "172.16.0.9", L.ICECAST_IFACE_AUTO);
  assert.deepEqual(gone[gone.length - 1], { value: "172.16.0.9", label: "172.16.0.9 (obecne ustawienie)" });
  assert.equal(L.interfaceOptions(null, "", "auto").length, 1);
});

test("1.5 status mapping: ptp.role and ptp.master_self (the one place to adjust)", () => {
  assert.deepEqual(L.ptpRoleStatus({ role: "preferred", master_self: true, enabled: true }), { role: "preferred", roleLabel: "preferowany master", isMaster: true });
  assert.deepEqual(L.ptpRoleStatus({ role: "auto", master_self: false }), { role: "auto", roleLabel: "automatyczna", isMaster: false });
  assert.deepEqual(L.ptpRoleStatus({}), { role: "slave", roleLabel: "tylko slave", isMaster: false });  // an older service
  assert.deepEqual(L.ptpRoleStatus(null), { role: "slave", roleLabel: "tylko slave", isMaster: false });
  assert.equal(L.ptpRoleStatus({ role: "auto", master_self: true, enabled: false }).isMaster, false);  // PTP off: never a master
  assert.equal(L.ptpRoleStatus({ role: "auto", master_self: "yes" }).isMaster, false);  // only a real true
});

test("1.5 import preview: the PTP role is never listed as changed, the server's warning is shown", () => {
  const lines = L.importPreviewLines({ ok: true, stations: {}, settings_changed: ["icecast_interface_ip"] });
  assert.match(lines.map((l) => l.text).join("\n"), /karta sieciowa Icecast/);
  // an old service that still lists the role: no claim that the computer may start sending the clock
  const old = L.importPreviewLines({ ok: true, stations: {}, settings_changed: ["ptp_role", "ptp_priority1"] });
  assert.equal(old.some((l) => /nadawa/.test(l.text)), false);
  const msg = "Rola i priorytety PTP z pliku („preferowany master”, 100/128) nie zostały przeniesione — ten komputer zostaje „tylko slave” 250/128. Zmień je w Ustawieniach, jeśli trzeba.";
  const withWarning = L.importPreviewLines({ ok: true, stations: {}, settings_changed: [], warnings: [{ field: "ptp_role", message: msg }] });
  assert.deepEqual(withWarning.filter((l) => l.kind === "warn").map((l) => l.text), [msg]);
});

test("1.5 role warning asks for an AoIP card chosen by hand while the card is automatic", () => {
  assert.equal(L.ptpRoleWarning("slave", true), "");
  assert.equal(L.ptpRoleWarning("auto", false), L.PTP_ROLE_WARNING);
  assert.equal(L.ptpRoleWarning("auto"), L.PTP_ROLE_WARNING);
  assert.equal(L.ptpRoleWarning("preferred", true), `${L.PTP_ROLE_WARNING} Wybierz kartę sieciową AoIP ręcznie.`);
  assert.equal(L.ptpRoleWarningVisible("preferred"), true);
});

test("1.5 statistics: the master line names this computer with its clock identity", () => {
  assert.equal(L.ptpSelfLabel("3a-1c-9f-ff-fe-52-7b-e0"), "ten komputer (3a-1c-9f-ff-fe-52-7b-e0)");
  assert.equal(L.ptpSelfLabel(""), "ten komputer");
  assert.equal(L.ptpSelfLabel(undefined), "ten komputer");
});

// ---------------------------------------------------------------- Bounce Encoder 1.6: processing per input
test("1.6 a new input is processed when every other AES input of the station is", () => {
  assert.equal(L.newInputProcessing({ inputs: [] }), true);
  assert.equal(L.newInputProcessing({ inputs: [{ processing: true }, { processing: true }] }), true);
  assert.equal(L.newInputProcessing({ inputs: [{ processing: true }, { processing: false }] }), false);
  assert.equal(L.newInputProcessing({ inputs: [{ processing: false }] }), false);
  assert.equal(L.newInputProcessing({ inputs: [{ enabled: false }] }), false);  // a missing flag is not selected
  assert.equal(L.newInputProcessing(undefined), true);
  assert.equal(L.newInput({ inputs: [{ processing: true }, { processing: false }] }).processing, false);
  assert.equal(L.newInput({ inputs: [{ processing: true }] }).processing, true);
  assert.equal(L.newStation().inputs[0].processing, true);
});

test("1.6 old data without a flag per input shows its inputs as selected when sources.aes67 was on", () => {
  assert.equal(L.inputProcessing({ processing: false }, true), false);
  assert.equal(L.inputProcessing({ processing: true }, false), true);
  assert.equal(L.inputProcessing({}, true), true);
  assert.equal(L.inputProcessing({}, false), false);
  const on = L.withSourceObjects({ inputs: [{}, {}], processing: { enabled: true, sources: { aes67: true, icecast: false } } });
  assert.deepEqual(on.inputs.map((i) => i.processing), [true, true]);
  const off = L.withSourceObjects({ inputs: [{}, {}], processing: { enabled: true, sources: { aes67: false, icecast: true } } });
  assert.deepEqual(off.inputs.map((i) => i.processing), [false, false]);
  // a pre-1.4 station: no sources object, the switch decides
  assert.deepEqual(L.withSourceObjects({ inputs: [{}], processing: { enabled: true } }).inputs.map((i) => i.processing), [true]);
  assert.deepEqual(L.withSourceObjects({ inputs: [{}], processing: { enabled: false } }).inputs.map((i) => i.processing), [false]);
  // a 1.6 station keeps its own flags
  assert.deepEqual(L.withSourceObjects({ inputs: [{ processing: true }, { processing: false }], processing: { enabled: true, sources: { aes67: true, icecast: false } } })
    .inputs.map((i) => i.processing), [true, false]);
});

test("1.6 the save sends the flag of every input and sources.aes67 as any input selected", () => {
  const st = L.newStation();
  st.inputs = [{ ...L.newInput(), processing: false }, { ...L.newInput(), processing: false }];
  st.processing.sources = { aes67: true, icecast: true };
  let body = L.stationBody(st);
  assert.deepEqual(body.inputs.map((i) => i.processing), [false, false]);
  assert.deepEqual(body.processing.sources, { aes67: false, icecast: true });
  st.inputs[1].processing = true;
  body = L.stationBody(st);
  assert.deepEqual(body.inputs.map((i) => i.processing), [false, true]);
  assert.deepEqual(body.processing.sources, { aes67: true, icecast: true });
  // a disabled input is still saved with its flag
  st.inputs[1].enabled = false;
  assert.equal(L.stationBody(st).inputs[1].processing, true);
  // an old copy without flags is sent with the migrated ones
  const old = { inputs: [{ enabled: true }], processing: { enabled: true, sources: { aes67: true, icecast: false } } };
  assert.deepEqual(L.stationBody(old).inputs.map((i) => i.processing), [true]);
  // draftJson changes when a flag changes
  const before = L.draftJson(st);
  st.inputs[0].processing = true;
  assert.notEqual(L.draftJson(st), before);
});

test("1.6 the label of an input toggle is „AES n · name”", () => {
  assert.equal(L.processingInputLabel({ name: "Studio A" }, 0), "AES 1 · Studio A");
  assert.equal(L.processingInputLabel({ name: "Mikrofon", sdp: "" }, 2), "AES 3 · Mikrofon");
  assert.equal(L.processingInputLabel({ name: "" }, 1), "AES 2 · Wejście 2");
  assert.equal(L.processingInputLabel({ name: "", sdp: "v=0\ns=Z SDP\nc=IN IP4 239.69.1.1/32\nm=audio 5004 RTP/AVP 98\na=rtpmap:98 L24/48000/2\n" }, 0), "AES 1 · Z SDP");
});

test("1.6 switching processing on with nothing selected selects every AES input", () => {
  const inputs = [{ enabled: true, processing: false }, { enabled: false, processing: false }];
  const p = { enabled: true, sources: { aes67: false, icecast: false } };
  assert.equal(L.selectAllInputsIfNone(p, inputs), true);
  assert.deepEqual(inputs.map((i) => i.processing), [true, true]);
  assert.equal(p.sources.aes67, true);
  // something is selected already: nothing changes
  const some = [{ processing: false }, { processing: true }];
  assert.equal(L.selectAllInputsIfNone({ sources: { aes67: true, icecast: false } }, some), false);
  assert.deepEqual(some.map((i) => i.processing), [false, true]);
  const ice = [{ processing: false }];
  assert.equal(L.selectAllInputsIfNone({ sources: { aes67: false, icecast: true } }, ice), false);
  assert.equal(ice[0].processing, false);
});

test("1.6 the hint about unprocessed inputs shows only for a mixed selection", () => {
  const p = { enabled: true, sources: { aes67: true, icecast: false } };
  const hint = L.processingMixedHint(p, [{ enabled: true, processing: true }, { enabled: true, processing: false }]);
  assert.equal(hint, "Wejścia bez processingu omijają Stereo Tool i grają z tym samym opóźnieniem; zwykle będą cichsze od przetworzonych — ustaw ich gain.");
  assert.equal(L.processingMixedHint(p, [{ enabled: true, processing: true }, { enabled: true, processing: true }]), "");
  assert.equal(L.processingMixedHint(p, [{ enabled: true, processing: false }, { enabled: true, processing: false }]), "");
  assert.equal(L.processingMixedHint(p, [{ enabled: true, processing: true }]), "");
  // a disabled input plays nothing: it does not make the selection mixed
  assert.equal(L.processingMixedHint(p, [{ enabled: true, processing: true }, { enabled: false, processing: false }]), "");
  // processing off: no hint
  assert.equal(L.processingMixedHint({ ...p, enabled: false }, [{ enabled: true, processing: true }, { enabled: true, processing: false }]), "");
  // a station saved before 1.6 follows its old switch (all or none): never mixed
  assert.equal(L.processingMixedHint(p, [{ enabled: true }, { enabled: true }]), "");
});

test("1.6 the warning for no selected source counts the inputs' own flags", () => {
  const p = { enabled: true, sources: { aes67: true, icecast: false } };
  assert.match(L.processingSourcesWarning(p, [{ processing: false }, { processing: false }]), /Nie wybrano żadnego źródła/);
  assert.equal(L.processingSourcesWarning(p, [{ processing: false }, { processing: true }]), "");
  assert.equal(L.processingSourcesWarning({ ...p, sources: { aes67: false, icecast: true } }, [{ processing: false }]), "");
  assert.equal(L.processingSourcesWarning({ ...p, enabled: false }, [{ processing: false }]), "");
  // the server's rule (ruling 1.6-R7): a selected input counts whether it is enabled or not, Icecast when sources.icecast is set
  assert.equal(L.processingSourcesWarning(p, [{ enabled: false, processing: true }, { enabled: true, processing: false }]), "");
  assert.equal(L.processingSourcesWarning({ ...p, sources: { aes67: false, icecast: true } }, [{ enabled: false, processing: false }]), "");
});

test("1.6 a disabled input's toggle says so for a screen reader and in a tooltip", () => {
  assert.equal(L.processingToggleAria({ name: "Studio A", enabled: true }, 0), "Przetwarzaj AES 1 · Studio A");
  assert.equal(L.processingToggleAria({ name: "Studio B", enabled: false }, 1), "Przetwarzaj AES 2 · Studio B (wyłączone)");
  assert.equal(L.processingToggleTitle({ enabled: true }), "");
  assert.equal(L.processingToggleTitle({ enabled: false }), "Wejście wyłączone — zapisane, ale nie gra");
});

test("1.6 the processing line names the processed inputs from the status", () => {
  assert.equal(L.processedInputsText({ processed_inputs: ["AES 1", "Icecast"] }), "przetwarza: AES 1, Icecast");
  assert.equal(L.processedInputsText({ processed_inputs: ["Studio A"] }), "przetwarza: Studio A");
  assert.equal(L.processedInputsText({ processed_inputs: [] }), "");
  assert.equal(L.processedInputsText({}), "");
  assert.equal(L.processedInputsText(null), "");
  assert.equal(L.processedInputsText({ processed_inputs: ["", "Icecast"] }), "przetwarza: Icecast");  // an empty name is left out
  assert.equal(L.processedInputsText({ processed_inputs: [""] }), "");
  const run = { enabled: true, state: "running", cpu_pct: 12.3, latency_ms: 40 };
  // station list: without the list the text is as before 1.6
  assert.equal(L.processingSetText(run), `CPU ${L.fmtPct(12.3)} · opóźnienie ${L.fmtMs(40)}`);
  // the numbers come first: in a narrow cell the ellipsis cuts the list of inputs, never the CPU and the delay
  assert.equal(L.processingSetText({ ...run, processed_inputs: ["AES 1", "Icecast"] }), `CPU ${L.fmtPct(12.3)} · opóźnienie ${L.fmtMs(40)} · przetwarza: AES 1, Icecast`);
  // the row's title: the whole text, then the CPU warning when there is one
  const hot = { ...run, cpu_pct: 90, processed_inputs: ["AES 1"] };
  assert.equal(L.processingSetTitle(run), L.processingSetText(run));
  assert.equal(L.processingSetTitle({ ...run, processed_inputs: ["AES 1"] }), `CPU ${L.fmtPct(12.3)} · opóźnienie ${L.fmtMs(40)} · przetwarza: AES 1`);
  assert.equal(L.processingSetTitle(hot), `${L.processingSetText(hot)} — ${L.cpuWarning(hot)}`);
  assert.equal(L.processingSetTitle(null), "");
  assert.equal(L.processingSetTitle({ ...run, state: "bypass" }), "");
  assert.equal(L.processingSetText({ ...run, state: "bypass", processed_inputs: ["AES 1"] }), "");
  // statistics: the line while running, the state otherwise
  assert.equal(L.processingStatsText({ ...run, processed_inputs: ["AES 1", "Icecast"] }, true), "przetwarza: AES 1, Icecast");
  assert.equal(L.processingStatsText(run, true), L.processingState(run, true).text);
  assert.equal(L.processingStatsText({ ...run, state: "bypass", reason_code: "starting", processed_inputs: ["AES 1"] }, true), "uruchamianie…");
  assert.equal(L.processingStatsText({ enabled: false }, true), "—");
  assert.equal(L.processingStatsText(undefined, true), "—");
});

test("1.7 the panel address choices: the Icecast card first, and what each choice sends", () => {
  assert.deepEqual(L.PANEL_BIND_CHOICES.map((o) => o.value), ["icecast", "all", "local", "custom"]);
  assert.equal(L.PANEL_BIND_CHOICES[0].label, "karta sieciowa Icecast");
  // what a configuration shows
  assert.equal(L.panelBindChoice({ http_bind_icecast: true, http_bind: "10.0.0.5" }), "icecast");  // http_bind is the card's address then
  assert.equal(L.panelBindChoice({ http_bind_icecast: false, http_bind: "0.0.0.0" }), "all");
  assert.equal(L.panelBindChoice({ http_bind_icecast: false, http_bind: "127.0.0.1" }), "local");
  assert.equal(L.panelBindChoice({ http_bind_icecast: false, http_bind: "192.168.1.5" }), "custom");
  assert.equal(L.panelBindChoice({ http_bind: "0.0.0.0" }), "all");  // an older service has no flag
  assert.equal(L.panelBindChoice({}), "icecast");
  assert.equal(L.panelBindChoice(null), "icecast");
  // what a save sends
  const cur = { http_bind: "10.0.0.5", http_bind_icecast: true };
  assert.deepEqual(L.panelBindValues("icecast", "ignored", cur), { http_bind_icecast: true, http_bind: "10.0.0.5" });
  assert.deepEqual(L.panelBindValues("all", "", cur), { http_bind_icecast: false, http_bind: "0.0.0.0" });
  assert.deepEqual(L.panelBindValues("local", "", cur), { http_bind_icecast: false, http_bind: "127.0.0.1" });
  assert.deepEqual(L.panelBindValues("custom", "  192.168.1.5 ", cur), { http_bind_icecast: false, http_bind: "192.168.1.5" });
  assert.deepEqual(L.panelBindValues("custom", undefined, cur), { http_bind_icecast: false, http_bind: "" });  // the server refuses it
  assert.deepEqual(L.panelBindValues("icecast", "", null), { http_bind_icecast: true, http_bind: "127.0.0.1" });
  // choice -> values -> choice
  for (const choice of ["icecast", "all", "local"]) assert.equal(L.panelBindChoice(L.panelBindValues(choice, "", cur)), choice);
});

test("1.7 the warning when the panel follows an Icecast card that is automatic", () => {
  const text = "Panel będzie dostępny tylko na tym komputerze (127.0.0.1), dopóki nie wybierzesz karty sieciowej Icecast.";
  assert.equal(L.panelBindWarning("icecast", ""), text);
  assert.equal(L.panelBindWarning("icecast", undefined), text);
  assert.equal(L.panelBindWarning("icecast", "  "), text);
  assert.equal(L.panelBindWarning("icecast", "10.0.0.5"), "");
  for (const choice of ["all", "local", "custom"]) assert.equal(L.panelBindWarning(choice, ""), "", choice);
});

test("1.7 where the panel listens now, from the status", () => {
  assert.equal(L.panelAddressesText({ port: 8070, addresses: ["127.0.0.1"] }), "Teraz panel działa pod: 127.0.0.1:8070.");
  assert.equal(L.panelAddressesText({ port: 8070, addresses: ["127.0.0.1", "10.0.0.5"] }), "Teraz panel działa pod: 127.0.0.1:8070, 10.0.0.5:8070.");
  assert.equal(L.panelAddressesText({ port: 8070, addresses: ["0.0.0.0"] }), "Teraz panel działa pod: wszystkie karty:8070.");
  const waiting = L.panelAddressesText({ port: 8070, addresses: ["127.0.0.1"], waiting_for: "10.0.0.5" });
  assert.match(waiting, /Czeka na adres 10\.0\.0\.5:8070/);
  assert.equal(L.panelAddressesText(undefined), "");
  assert.equal(L.panelAddressesText({ port: 8070, addresses: [] }), "");
  assert.equal(L.settingsFieldControl("http_bind_icecast"), "#set-bind-mode");
  assert.equal(L.settingsFieldControl("http_bind"), "#set-bind");
});

test("1.7 an import that changes the panel choice says the address changes", () => {
  const lines = L.importPreviewLines({ ok: true, stations: {}, settings_changed: ["http_bind_icecast"] });
  assert.match(lines.map((l) => l.text).join("\n"), /adres panelu \(wybór „karta sieciowa Icecast”\)/);
  assert.equal(lines.some((l) => l.kind === "warn" && /ponownym uruchomieniu usługi/.test(l.text)), true);
  const warned = L.importPreviewLines({ ok: true, stations: {}, warnings: [{ field: "http_bind", message: "Panel będzie dostępny tylko na tym komputerze (127.0.0.1), dopóki nie wybierzesz karty sieciowej Icecast." }] });
  assert.equal(warned.some((l) => l.kind === "warn" && /127\.0\.0\.1/.test(l.text)), true);
});
