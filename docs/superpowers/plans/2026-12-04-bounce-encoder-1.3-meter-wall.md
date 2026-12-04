# Bounce Encoder 1.3 — ekran mierników: plan wdrożenia

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A public, read-only meter wall in the Bounce Encoder panel (vertical stereo PPM meters of selected inputs and station outputs), shown whenever nobody is logged in.

**Architecture:** The station thread already publishes input and mix peaks to atomics every 100 ms; it gets a second, 50 ms "meter" window (status keeps its 100 ms window). The processing worker meters what it delivers to the streams. `EncoderEngine` exposes `meter_layout()` and `meter_levels()` for the selected meters only. The HTTP server adds two public routes (`/api/meters`, `/api/meters/live` SSE at 20 Hz, at most 16 feeds). The panel shows the meter screen instead of the login card when the layout is not empty; ballistics run in the browser.

**Tech Stack:** C++20, cpp-httplib, nlohmann::json, doctest (bam_tests), vanilla JS panel embedded into the binary, node:test for panel logic.

**Spec:** docs/superpowers/specs/2026-12-04-bounce-encoder-meter-wall-design.md (read it; it is the authority — sections are cited as §n).

## Global Constraints

- Bounce Encoder version **1.3.0**; BounceAES Master behaviour unchanged (no edits to `core/`, `panel/`, `service/` beyond what a shared build needs — none expected).
- New config fields: `stations[].inputs[].meter` (bool, false), `stations[].meter_output` (bool, false), `meter_reference_dbfs` (int, −9, range −24…0); missing fields = defaults, no migration (§4).
- Validation message, verbatim: `Poziom odniesienia mierników: od −24 do 0 dBFS` (field `meter_reference_dbfs`).
- Public routes only `GET /api/meters` and `GET /api/meters/live`; nothing in them may contain SDP, addresses, ports, passwords, keys, stream names or servers (§6).
- Live feed: event `levels` every 50 ms; event `layout` then close when the layout version changes; at most **16** public feeds, the 17th gets **503** with `{"error":"Za dużo otwartych ekranów mierników (16)"}`.
- Meter keys: `s<station index>i<input index>` and `s<station index>o` (indexes in `config.stations` / `inputs`, 0-based). Output label: `wyjście`.
- Ballistics (§3): instant attack; decay 20 dB per 1.7 s; peak hold 2 s; clip lamp when a sample ≥ −0.1 dBFS, lit 2 s.
- Scale (§3): from −50 relative to the reference up to 0 dBFS; ticks +9 (labelled `FS` when it is the digital top), +5, 0, −3, −6, −10, −15, −20, −25, −30, −40, −50, ticks above full scale not drawn; `scale = dBFS − reference`.
- Visual: tokens from `panel-common/common.css` only; green `--led-green` below 0, red `--err-fg` from 0 to full scale, `--led-off` unlit; pink `--brand` only on the clip lamp. System fonts, no external URLs (CSP `'self'`).
- User-facing copy is Polish. Encoder C++ tests live inside `#ifdef BAM_WITH_CODECS` like the other encoder tests; test case names start with `encoder config:`, `encoder engine:`, `encoder HTTP:` (they are in the macOS CI filter).
- Tests and demos use 127.0.0.1 only; never send multicast to a real network. Never read or use a Stereo Tool licence key; tests use the fake library like the existing processing tests.
- Build gates per task: `cmake --build build -j8` with no new warnings; the focused test cases; `node --test tests/panel/*.test.js` when panel files change. Cross builds (`build-win`, `build-win32`) at the end of the last task.
- Commits: coherent steps, message ends with a blank line and `Co-Authored-By: Claude <your model name> <noreply@anthropic.com>`. Do not push.

## File map

| File | Change |
|---|---|
| `encoder/include/bam/encoder/config.hpp`, `encoder/src/config.cpp` | 3 fields, JSON in/out (file and API), validation |
| `encoder/include/bam/encoder/dsp.hpp` (+ `encoder/src/dsp*.cpp` if the class needs a .cpp) | `PeakMeter`: single-writer peak window published to atomics |
| `encoder/src/station.cpp`, `encoder/src/engine_internal.hpp` | 50 ms meter window beside the 100 ms status window |
| `encoder/src/processing_worker.cpp`, `engine_internal.hpp` | output meter in `deliver()` |
| `encoder/include/bam/encoder/engine.hpp`, `encoder/src/engine.cpp` | `MeterLayout`, `MeterLevels`, `meter_layout()`, `meter_levels()`, layout version |
| `encoder/src/http_server.cpp` | two public routes, feed limit, `kHttpThreads` 48, settings in status/config API already carry the fields |
| `encoder/panel/logic.js`, `tests/panel/encoder_panel_logic.test.js` | scale, ticks, ballistics, screen choice |
| `encoder/panel/index.html`, `style.css`, `app.js` | meter screen, admin toggles, reference field |
| `tests/test_encoder_config.cpp`, `tests/test_encoder_engine.cpp`, `tests/test_encoder_http.cpp`, `tests/test_encoder_dsp.cpp` | tests |
| `docs/ENCODER-INSTALL.md`, `docs/ENCODER-TESTING.md`, `README.md`, version files, installer | docs and 1.3.0 |

---

### Task 1: Configuration fields

**Files:**
- Modify: `encoder/include/bam/encoder/config.hpp` (InputConfig, StationConfig, EncoderConfig)
- Modify: `encoder/src/config.cpp` (config_to_json ~line 240–300, config_from_json ~line 340–415, validate_config ~line 440)
- Test: `tests/test_encoder_config.cpp`

**Interfaces:**
- Produces: `bool InputConfig::meter = false;`, `bool StationConfig::meter_output = false;`, `int EncoderConfig::meter_reference_dbfs = kDefaultMeterReferenceDbfs;` with `inline constexpr int kDefaultMeterReferenceDbfs = -9, kMinMeterReferenceDbfs = -24, kMaxMeterReferenceDbfs = 0;` in config.hpp. JSON keys `meter`, `meter_output`, `meter_reference_dbfs` in both the file and the API form.

- [ ] **Step 1: Write the failing tests** (append inside the existing `#ifdef BAM_WITH_CODECS` region of `tests/test_encoder_config.cpp`, using its existing helpers for a valid station)

```cpp
TEST_CASE("encoder config: meter wall fields default off and survive a round trip") {
  be::EncoderConfig c = be::default_encoder_config();
  CHECK(c.meter_reference_dbfs == -9);
  // an old file without the fields
  std::string err;
  auto old = be::config_from_json(R"({"version":1,"stations":[{"name":"A","inputs":[{"sdp":""}]}]})", &err);
  REQUIRE_MESSAGE(old, err);
  CHECK(old->meter_reference_dbfs == -9);
  CHECK_FALSE(old->stations[0].meter_output);
  CHECK_FALSE(old->stations[0].inputs[0].meter);

  old->meter_reference_dbfs = -18;
  old->stations[0].meter_output = true;
  old->stations[0].inputs[0].meter = true;
  for (const std::string& text : {be::config_to_json(*old), be::config_to_api_json(*old)}) {
    auto back = be::config_from_json(text, &err);
    REQUIRE_MESSAGE(back, err);
    CHECK(back->meter_reference_dbfs == -18);
    CHECK(back->stations[0].meter_output);
    CHECK(back->stations[0].inputs[0].meter);
  }
}

TEST_CASE("encoder config: meter reference level range") {
  be::EncoderConfig c = be::default_encoder_config();
  for (int ok : {-24, -18, -9, 0}) {
    c.meter_reference_dbfs = ok;
    CHECK(be::validate_config(c).empty());
  }
  for (int bad : {-25, 1, 20}) {
    c.meter_reference_dbfs = bad;
    const auto issues = be::validate_config(c);
    REQUIRE(issues.size() == 1);
    CHECK(issues[0].field == "meter_reference_dbfs");
    CHECK(issues[0].message == "Poziom odniesienia mierników: od −24 do 0 dBFS");
  }
}
```

- [ ] **Step 2: Run them to see them fail** — `cmake --build build -j8 2>&1 | tail -3` fails to compile (`meter_reference_dbfs` is not a member).

- [ ] **Step 3: Implement**
  - config.hpp: the constants and three fields (with one-line comments citing spec §4).
  - config.cpp `config_to_json`: `j["meter_reference_dbfs"] = c.meter_reference_dbfs;` next to `ptp_domain`; each input object gets `{"meter", in.meter}`; each station object gets `{"meter_output", st.meter_output}`. `config_to_api_json` builds on the same code path — verify the API form carries the three keys.
  - `config_from_json`: `read_field(j, "meter_reference_dbfs", c.meter_reference_dbfs, "");`, `read_field(ij, "meter", in.meter, ip);`, `read_field(sj, "meter_output", st.meter_output, sp);` beside the neighbouring reads.
  - `validate_config`: `if (c.meter_reference_dbfs < kMinMeterReferenceDbfs || c.meter_reference_dbfs > kMaxMeterReferenceDbfs) add("meter_reference_dbfs", "Poziom odniesienia mierników: od −24 do 0 dBFS");`
- [ ] **Step 4: Run** `./build/bam_tests -tc="encoder config:*"` — all pass.
- [ ] **Step 5: Commit** `encoder config: meter wall fields (inputs, station output, reference level)`.

---

### Task 2: Engine — meter windows, output meter, meter API

**Files:**
- Modify: `encoder/include/bam/encoder/dsp.hpp` (+ its .cpp if it has one) — `PeakMeter`
- Modify: `encoder/src/engine_internal.hpp`, `encoder/src/station.cpp` — 50 ms meter window
- Modify: `encoder/src/engine_internal.hpp`, `encoder/src/processing_worker.cpp` — output meter
- Modify: `encoder/include/bam/encoder/engine.hpp`, `encoder/src/engine.cpp` — API and layout version
- Test: `tests/test_encoder_dsp.cpp`, `tests/test_encoder_engine.cpp`

**Interfaces:**
- Consumes: Task 1 fields.
- Produces (engine.hpp, namespace `bam::encoder`):

```cpp
// The meter wall (spec 2026-12-04 §5, §6): what is shown, and the levels.
struct MeterInfo {
  std::string key;    // "s<station index>i<input index>" or "s<station index>o" (indexes in the configuration)
  std::string label;  // the input name ("Wejście <n>" when empty), "wyjście" for the station output
  bool output = false;
};
struct MeterGroup {
  std::string station;  // the station name
  std::vector<MeterInfo> meters;  // inputs in configuration order, then the output
};
struct MeterLayout {
  uint64_t version = 0;  // grows with every configuration change that changes the layout or the reference
  int reference_dbfs = -9;
  std::vector<MeterGroup> groups;  // enabled stations with at least one selected meter, configuration order
};
struct MeterLevel {
  std::string key;
  float peak_db[2] = {-120, -120};  // the highest sample of the last 50 ms window, dBFS (floor -120)
  bool signal = false;  // input: packets within the last second; output: the station runs
};
struct MeterLevels {
  uint64_t version = 0;  // the layout these levels belong to
  std::vector<MeterLevel> levels;  // one per meter of the layout, same order
};
// class EncoderEngine, public:
MeterLayout meter_layout() const;
MeterLevels meter_levels() const;  // cheap: no status document is built
```

- Internal: `class PeakMeter` (dsp.hpp, namespace `bam::encoder::detail` or `bam::encoder`, follow the file):

```cpp
// A peak window with one writer (an audio thread) and any number of readers: add() keeps the
// highest absolute sample per channel; every `window` frames the window is published and a new
// one starts. last() is the newest published window, never reset by reading; it reads -120 dBFS
// (0.0 linear) once nothing was published for `stale_ns` (a writer that stopped).
class PeakMeter {
 public:
  explicit PeakMeter(uint32_t window_frames, int64_t stale_ns = 200'000'000);
  void add(const float* stereo, size_t frames, int64_t now_ns);  // interleaved L/R
  void publish(float l, float r, int64_t now_ns);  // for a writer that already has the window's peaks
  std::array<float, 2> last(int64_t now_ns) const;  // linear 0..
 private: ...  // two std::atomic<float> + std::atomic<int64_t> published_ns; plain floats + counter for the writer
};
```

- Station (engine_internal.hpp / station.cpp): `kMeterFrames = kStationRate / 20` (50 ms). In `process()`, every `kMeterFrames` call `publish_meters()`: `take_peaks()` → store into new `input_meter_`/`mix_meter_` atomics AND fold into status accumulators; every second meter window (100 ms) publish the accumulators into the existing `input_peak_`/`mix_peak_` and reset them. Status semantics (`~100 ms`) stay exactly as before. New accessors: `std::optional<std::array<float,2>> input_meter(const DelayLine*) const;`, `std::array<float,2> mix_meter() const;` (same lookup as `input_peak`).
- ProcessingWorker: member `PeakMeter out_meter_{kStationRate / 20};`; `deliver()` calls `out_meter_.add(stereo, frames, platform::monotonic_ns())` first; accessor `std::array<float,2> output_meter() const` → `out_meter_.last(platform::monotonic_ns())`.

- [ ] **Step 1: PeakMeter test** (tests/test_encoder_dsp.cpp, inside `#ifdef BAM_WITH_CODECS`):

```cpp
TEST_CASE("encoder dsp: peak meter windows are published, read without reset, and go stale") {
  be::PeakMeter m(480, 1'000'000);  // window 480 frames, stale after 1 ms
  std::vector<float> buf(960, 0.0f);
  buf[2 * 100] = -0.5f;  // L
  buf[2 * 300 + 1] = 0.25f;  // R
  m.add(buf.data(), 470, 0);
  CHECK(m.last(0)[0] == 0.0f);  // nothing published before a full window
  m.add(buf.data() + 940, 10, 0);
  auto a = m.last(10);
  CHECK(a[0] == doctest::Approx(0.5f));
  CHECK(a[1] == doctest::Approx(0.25f));
  CHECK(m.last(10)[0] == doctest::Approx(0.5f));  // reading does not reset
  CHECK(m.last(2'000'000)[0] == 0.0f);            // stale
}
```
(adjust the namespace qualifier to where you put the class).

- [ ] **Step 2: Engine tests** (tests/test_encoder_engine.cpp, reuse its loopback helpers: `AesSender`, `wait_for`, the engine options used by the AES67 tests with `aes67_require_ptp = false`, `enable_sap = false`, and the fake Stereo Tool setup used by the existing processing tests):

```cpp
TEST_CASE("encoder engine: the meter layout lists only selected meters of enabled stations") {
  // 3 stations: s0 enabled, input 0 and output selected, input 1 not; s1 enabled, nothing selected;
  // s2 disabled with input 0 selected. Reference -12.
  // expect: version > 0, reference_dbfs == -12, one group "<s0 name>" with keys {"s0i0","s0o"},
  // labels {<input 0 name>, "wyjście"}, output flags {false, true}.
  // apply_config with s1 input 0 selected -> version grows, two groups.
  // apply_config with only a stream bitrate changed -> version unchanged.
}

TEST_CASE("encoder engine: meter levels follow the input and the station output") {
  // one station, one loopback AES67 input sending a -6 dBFS sine (AesSender), input meter and output
  // meter selected, no processing. wait_for: levels[0].signal and peak_db within -6 ± 1 dB (before the
  // input gain: set input gain -10 dB and check the input meter still reads ~-6 while the output reads ~-16).
  // levels.version == layout.version. Reading levels twice in a row gives the same window (no reset)
  // and the status peaks (status().stations[0].inputs[0].peak_db) still read ~-6 (unchanged semantics).
  // Stop the sender: within 2 s levels[0].signal == false.
}

TEST_CASE("encoder engine: the output meter reads what the streams get with processing") {
  // fake Stereo Tool with a fixed gain preset (as the existing processing tests do, e.g. fake_sts(gain, latency)):
  // gain +6 dB; input at -12 dBFS; once processing is Running the output meter reads ~-6 and the input ~-12.
  // switch processing off (apply_config): the output meter falls back to the mix (~-12) within 1 s.
}
```
Write these as real tests with the helpers the file already has (read the AES67 and processing tests first; mirror their setup and timeouts).

- [ ] **Step 3: Run to see them fail** (compile errors are the expected failure).

- [ ] **Step 4: Implement**
  - `PeakMeter` as specified (writer: plain floats + frame counter; on a full window `publish()`; `last()` compares `now_ns - published_ns > stale_ns`).
  - Station: meter window and status accumulators as specified; keep `publish_peaks()` behaviour for status.
  - ProcessingWorker: `out_meter_` and `output_meter()`.
  - Engine `Impl`: `uint64_t meter_version = 0; MeterLayout meter_cache;` computed by a helper `MeterLayout compute_meter_layout(const EncoderConfig&)` (pure: no runtime state; labels: `in.name` or `"Wejście " + std::to_string(i + 1)`). In `start()` and `apply_config()` (under `m`): compute; if `groups`/labels/keys/reference differ from `meter_cache` (compare field by field, ignore `version`) → `meter_cache = new; meter_cache.version = ++meter_version;`. `start()` always sets version ≥ 1.
  - `meter_layout()`: lock `m`, return `meter_cache`.
  - `meter_levels()`: lock `m`; for each meter of `meter_cache`: find station runtime by `config.stations[index].id` in `stations` (absent → signal false, -120). Input: `rt->inputs[i]` → `rt->station->input_meter(e->delay.get())`, `signal = rx.stream && rx.stream->has_signal(now)`. Output: `signal = true`; peaks = `rt->proc.worker ? rt->proc.worker->output_meter() : rt->station->mix_meter()`; if the worker exists but its meter is stale (both 0 and the station mix is not), use `mix_meter()` (a worker that is fading out or not delivering). Convert with `detail::level_db`.
- [ ] **Step 5: Run** `./build/bam_tests -tc="encoder dsp:*,encoder engine:*,processing:*,aes67 output*,AES67 output*"` — all pass; then the full `./build/bam_tests` once (known timing flakes: re-run alone and note).
- [ ] **Step 6: Commit** in two commits: `encoder: 50 ms meter windows and the processing output meter` and `encoder engine: meter layout and levels for the meter wall`.

---

### Task 3: HTTP — public meter routes

**Files:**
- Modify: `encoder/src/http_server.cpp`
- Test: `tests/test_encoder_http.cpp`

**Interfaces:**
- Consumes: `EncoderEngine::meter_layout()`, `meter_levels()` (Task 2), config fields (Task 1).
- Produces: `GET /api/meters` → `{"version":N,"reference_dbfs":R,"groups":[{"station":"…","meters":[{"key":"s0i0","label":"…","kind":"input"|"output"}]}]}`; before a password is set `{"version":0,"reference_dbfs":R,"groups":[]}`. `GET /api/meters/live` → `text/event-stream`, events `event: levels\ndata: {"v":N,"m":{"s0i0":[-23.4,-24.1,1],…}}\n\n` every 50 ms; `event: layout\ndata: {"v":N}\n\n` then end when the engine's layout version differs from the one the feed started with; 503 JSON error over 16 feeds.

- [ ] **Step 1: Tests** (use `Fixture`, `station_json`; new stations get `inputs[0].meter = true`, `meter_output = true` via the JSON):

```cpp
TEST_CASE("encoder HTTP: meter wall routes are public, read only and carry no secrets") {
  Fixture f;
  // before the password: empty layout, live feed answers but has no meters
  json m = json::parse(f.client->Get("/api/meters")->body);
  CHECK(m["groups"].empty());
  f.setup_and_login();
  json st = station_json("Radio Test", true, "zrodlo123");
  st["inputs"][0]["meter"] = true;
  st["meter_output"] = true;
  REQUIRE(f.post("/api/stations", st)->status == 200);
  // without the session cookie
  auto r = f.client->Get("/api/meters");
  REQUIRE(r);
  CHECK(r->status == 200);
  m = json::parse(r->body);
  REQUIRE(m["groups"].size() == 1);
  CHECK(m["groups"][0]["station"] == "Radio Test");
  CHECK(m["groups"][0]["meters"][0]["kind"] == "input");
  CHECK(m["groups"][0]["meters"][1] == json{{"key", "s0o"}, {"label", "wyjście"}, {"kind", "output"}});
  CHECK(m["reference_dbfs"] == -9);
  for (const char* secret : {"zrodlo123", "239.69.230.1", "15230", "v=0", "radio.mp3", "127.0.0.1", "source"})
    CHECK_MESSAGE(r->body.find(secret) == std::string::npos, secret);
  // the live feed without a session
  std::string live;
  f.client->Get("/api/meters/live", [&](const char* d, size_t n) { live.append(d, n); return live.find("\n\n") == std::string::npos; });
  REQUIRE(live.rfind("event: levels\ndata: ", 0) == 0);
  const json ev = json::parse(live.substr(20, live.find("\n\n") - 20));
  CHECK(ev["v"] == m["version"]);
  CHECK(ev["m"].contains("s0i0"));
  CHECK(ev["m"]["s0o"].size() == 3);
  CHECK(live.find("zrodlo123") == std::string::npos);
  // write methods are not public
  CHECK(f.client->Post("/api/meters", "{}", "application/json")->status != 200);
}

TEST_CASE("encoder HTTP: a meter feed ends with a layout event when the selection changes") {
  // open /api/meters/live in a thread (no cookie), wait for the first levels event, then (logged in)
  // PUT the station with meter_output = false; the feed must deliver "event: layout" and end within 2 s.
}

TEST_CASE("encoder HTTP: at most 16 meter feeds") {
  // open 16 feeds in threads (each reads until told to stop), then a 17th GET -> 503 with the Polish
  // error; close one -> a new GET succeeds within 2 s. Stop every thread before the Fixture ends.
}
```
Write the two sketched tests as real code (threads + std::atomic stop flags, `httplib::Client` per thread, read timeout 5 s).

- [ ] **Step 2: Run to fail.**
- [ ] **Step 3: Implement**
  - `constexpr int kHttpThreads = 48;` (comment: panel feeds + up to 16 meter feeds), `constexpr int kMaxMeterFeeds = 16; constexpr int64_t kMeterIntervalNs = 50'000'000;`, `std::atomic<int> meter_feeds{0};` in Impl.
  - `json meter_layout_json(const MeterLayout&)` and `json meter_levels_json(const MeterLevels&)` (values `round1`, signal as 0/1).
  - `get("/api/meters", kPublic, …)`: if `engine.config().password_hash.empty()` → layout with empty groups (keep version 0 and the reference); else `meter_layout_json(engine.meter_layout())`. Header `Cache-Control: no-store`.
  - `get("/api/meters/live", kPublic, …)`: if `meter_feeds.fetch_add(1) >= kMaxMeterFeeds` → `fetch_sub`, `send_error(res, 503, "Za dużo otwartych ekranów mierników (16)")`, return. Otherwise like `/api/live`: chunked provider capturing the start version; each round: `const MeterLevels l = engine.meter_levels();` if `l.version != v0` → write the `layout` event, return false; else write `levels`; sleep `kMeterIntervalNs`; `return !stopping`. Decrement `meter_feeds` exactly once when the provider ends (use the `set_chunked_content_provider` resource-releaser overload, or a shared_ptr guard captured by the lambda). Password not set → feed with empty `m`.
  - Confirm the request guard treats GET without a body as allowed for public routes (it does for `/api/health`).
- [ ] **Step 4: Run** `./build/bam_tests -tc="encoder HTTP:*"` — all pass.
- [ ] **Step 5: Commit** `encoder HTTP: public meter wall routes (layout, 20 Hz feed, 16 feeds)`.

---

### Task 4: Panel logic — scale, ticks, ballistics, screen choice

**Files:**
- Modify: `encoder/panel/logic.js` (inside the existing IIFE, before `})(...)`)
- Test: `tests/panel/encoder_panel_logic.test.js`

**Interfaces (all on `L`, used by Task 5):**

```js
// Meter wall (spec 2026-12-04 §3). A meter's scale runs from -50 dB under the reference up to full scale.
L.METER = { floorRel: -50, decayDbPerS: 20 / 1.7, holdMs: 2000, clipDbfs: -0.1, clipMs: 2000 };
L.meterTopRel = (ref) => -ref;                       // full scale on the reference scale (ref -9 -> +9)
L.meterPos = (dbfs, ref) => /* 0..1 from bottom: (dbfs - ref - floorRel) / (topRel - floorRel), clamped */;
L.meterTicks = (ref) => /* [{rel, pos, label}] for [+5,0,-3,-6,-10,-15,-20,-25,-30,-40,-50] with rel <= top,
                          plus {rel: top, label: "FS"} at pos 1; labels "+5", "0", "−3" (U+2212) ... */;
L.meterZone = (rel) => rel >= 0 ? "red" : "green";
// Ballistics state for one channel: {level, hold, holdAt, clipAt} in dBFS / ms.
L.meterStep = (st, peakDbfs, nowMs, dtMs) => /* new state: level = max(peak, level - decay*dt/1000);
     hold = level>=hold || nowMs-holdAt>holdMs ? level-with-time : hold; clipAt = peak >= clipDbfs ? nowMs : clipAt */;
L.meterClip = (st, nowMs) => nowMs - st.clipAt < L.METER.clipMs;
// Which screen to show without a session: "setup" (no password), "meters" (password set and at least
// one meter), "login".
L.authScreen = (authState, layout) => !authState.password_set ? "setup" : (layout && layout.groups && layout.groups.length ? "meters" : "login");
```

- [ ] **Step 1: Tests** (append):

```js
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
```
- [ ] **Step 2: Run to fail** — `node --test tests/panel/encoder_panel_logic.test.js`.
- [ ] **Step 3: Implement** the functions (pure, no DOM; hold release: after `holdMs` the hold follows the decaying level).
- [ ] **Step 4: Run** — all node tests pass.
- [ ] **Step 5: Commit** `encoder panel: meter wall scale, ticks and PPM ballistics`.

---

### Task 5: Panel UI — meter screen and settings

**Files:**
- Modify: `encoder/panel/index.html`, `encoder/panel/style.css`, `encoder/panel/app.js`
- Optional create: `encoder/panel/meters.js` (embedded automatically: `bam_embed_files` takes the whole folder; add a `<script>` tag after logic.js) if app.js would otherwise grow by more than ~250 lines.

**Interfaces:**
- Consumes: `/api/meters`, `/api/meters/live` (Task 3), `L.meter*`, `L.authScreen` (Task 4), the config fields (Task 1) through the existing `/api/config` and station editor save path.

**Requirements (spec §3, §7):**
1. **Screen choice.** `showAuth()` fetches `/api/auth-state` and `/api/meters` and uses `L.authScreen()`: `"meters"` shows `#meters` (new section) and hides `#auth`; `"login"`/`"setup"` as today. The meter screen has a top bar (brand from `#brand-template`, no tabs) with two text buttons on the right: `Pełny ekran` (Fullscreen API on `document.documentElement`; hidden when unsupported) and `Zaloguj` (opens the existing login card over the screen: `#auth` shown on top with a `Anuluj` button and Escape returning to the meters). A 401 during work still calls `showAuth()` → meters with the login card open (keep drafts as today). Successful login: close the meter feed, hide `#meters`, `boot()`.
2. **Layout.** Groups by station: station name as an `h2` (small caps, the common.css style), meters in a row; each meter = two vertical LED bars (L, P) with one shared scale between or beside them, label under (the input name / `wyjście`), state line `brak sygnału` when `signal` is 0 (bars dimmed like `.off`). The whole screen fits the window height (no vertical page scroll; use `100dvh` minus the top bar); bars shrink with many meters (min bar width 10 px); groups scroll horizontally inside their container if they do not fit. At 390 px wide groups stack and bars get shorter.
3. **Drawing.** Segmented LED look consistent with the horizontal `.meter` in common.css (green `--led-green` below 0 on the reference scale, red `--err-fg` from 0 to FS, unlit `--led-off`), held peak as one lit segment, clip lamp on top (`--brand` when lit, `--led-off` otherwise). Ticks from `L.meterTicks(reference)` in `--muted` 9.5–11 px mono. Render with `requestAnimationFrame`; feed values via `L.meterStep` per channel; use CSS custom properties or a canvas — whichever keeps 12 meters at 60 fps on a modest PC without layout thrash (no reflow per frame: transform/clip-path or canvas only).
4. **Feed.** `EventSource("/api/meters/live")`; on `layout` → refetch `/api/meters`, rebuild, reconnect; on error → retry after 10 s (also covers 503) with a small `--muted` note `Ponowne łączenie…` in the top bar; close the feed when leaving the screen. While the tab is hidden (`document.hidden`) close the feed and reopen on return.
5. **Admin controls.** Station editor: in each input block body a switch `Na ekranie mierników` bound to `input.meter`; in the station section a switch `Wyjście stacji na ekranie mierników` bound to `station.meter_output`. Settings dialog: number field `Poziom odniesienia mierników (0 na skali)` with unit `dBFS`, min −24, max 0, step 1, hint `−9 dBFS: maksymalny dopuszczalny poziom EBU; −18 dBFS: poziom wyrównania EBU.` bound to `meter_reference_dbfs`. Use the existing switch / field markup and the existing dirty-tracking and save paths; validation errors from the server show like the other fields.
6. **Design.** Load the `impeccable` skill for product-UI guidance (owner's rule for app UI), but the design system is `panel-common/common.css` and the reference look is the existing panel: no new colours, fonts, radii or shadows; pink only on the clip lamp. Do not leave `.impeccable` or other tool folders in the repo.
7. **Verify** with the global `playwright-cli` (chromium; session `meters`; run from the session scratchpad; close + delete-data after) against the real service binary started on 127.0.0.1 with a throwaway config dir and loopback-only inputs (the test helpers' loopback SDP style; never a real network), screenshots at 1920×1080, 1440×900 and 390×844 with 1, 4 and 12 meters, the login card over the meters, and the admin toggles. Console: no errors. Save screenshots outside the repo and list their paths in the report.

- [ ] **Step 1:** Markup and CSS for `#meters` (static), check the screenshot with fake data injected from the console.
- [ ] **Step 2:** Rendering loop and feed.
- [ ] **Step 3:** Screen choice, login over the meters, logout → meters.
- [ ] **Step 4:** Admin controls.
- [ ] **Step 5:** `node --test tests/panel/*.test.js`; `cmake --build build -j8`; `./build/bam_tests -tc="encoder HTTP: the embedded panel files"`; screenshots.
- [ ] **Step 6: Commit** `encoder panel: meter wall screen and its settings` (split into 2–3 commits if natural).

---

### Task 6: Documentation, version 1.3.0, final builds

**Files:**
- Modify: `docs/ENCODER-INSTALL.md` (new chapter 12 „Ekran mierników” after „Wyjście AES67”; renumber 12–17 → 13–18 and every cross-reference in the text, including „rozdz. 13” → „rozdz. 14” style references to PTP), „Co nowego w 1.3.0” paragraph above „Co nowego w 1.2.0”.
- Modify: `docs/ENCODER-TESTING.md` (new manual tests after the last one: monitor in a studio for a whole shift; logout shows the meters; session expiry; selection change with the screen open; 17th tab gets the message; reference level change).
- Modify: `README.md` (a „Wersja 1.3.0: ekran mierników” bullet like the 1.2.0 one, link to the spec).
- Modify: version 1.2.0 → 1.3.0 in `encoder/include/bam/encoder/version.hpp`, `encoder/src/icecast_client.cpp` (User-Agent), `encoder/*.rc` / tray `.rc` and manifest (find with `git grep -n "1\.2\.0" -- encoder installer`), `installer/nsis/BounceEncoder-setup.nsi` (`VER`, `VIProductVersion "1.3.0.0"`; also its chapter references if the PTP chapter number changed — the English PtpWarn text names the chapter). Keep the UTF-8 BOM of the .nsi.
- Modify: `docs/superpowers/specs/2026-12-04-bounce-encoder-meter-wall-design.md` only if implementation rulings changed a detail (note it in a short „Ustalenia z wdrożenia” section).

Chapter content (Polish, short sentences, like chapter 11): what the screen is; how to choose meters (input switch, station output switch); the reference level and how to read the scale (0 = reference, red above, FS at the top, example −9 → +9); ballistics in one sentence; when it shows (no session; login button); **security note: every computer in the local network that opens the panel address sees station and selected input names and levels; do not select inputs whose names are confidential**; the 16-screen limit; full screen tip for a studio monitor (browser kiosk mode mention without vendor-specific flags).

- [ ] **Step 1:** Docs and version edits.
- [ ] **Step 2:** `git grep -n "1\.2\.0" -- encoder installer` shows only history notes; `makensis -INPUTCHARSET CP1252 -V4 -DPAYLOAD=/nonexistent installer/nsis/BounceEncoder-setup.nsi 2>&1 | grep -m1 "UTF8"` still reports UTF8.
- [ ] **Step 3:** Full builds: `cmake --build build -j8 && (cd build && timeout 900 ./bam_tests)`, `node --test tests/panel/*.test.js`, `cmake --build build-win -j8`, `cmake --build build-win32 -j8` — no warnings.
- [ ] **Step 4: Commit** `Bounce Encoder 1.3.0: meter wall documentation and version`.
