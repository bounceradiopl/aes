# Bounce Encoder 1.4 — źródło stacji, wejście Icecast, processing według źródła, eksport/import: plan wdrożenia

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Each station plays either its AES67 inputs or one decoded Icecast input (with optional automatic failover), Stereo Tool processes the sources the user picks, and the whole configuration can be exported to and imported from a file.

**Architecture:** A new Icecast input module (HTTP client on `bam::platform::TcpStream`, decoders over the already shipped LAME `hip_*`, fdk-aac `aacDecoder_*` and libFLAC Ogg, clock matching with the existing `bam::DriftResampler` + `bam::RateController`) delivers 48 kHz stereo into a buffer the station thread reads like an input. The station thread switches between the AES67 mix and the Icecast signal with the existing 5 ms ramps; a pure failover state machine in the housekeeper decides the playing source. Processing is bypassed or used depending on whether the playing source is selected. Export/import are two session-protected HTTP routes built on the existing config parse/validate/merge code.

**Tech Stack:** C++20, cpp-httplib, nlohmann::json, doctest (bam_tests), libmp3lame (run-time loaded), fdk-aac (run-time loaded), libFLAC/libogg (static), libsamplerate (via bam::DriftResampler), vanilla JS panel, node:test.

**Spec:** docs/superpowers/specs/2026-12-07-bounce-encoder-icecast-input-design.md (the authority; sections cited as §n).

## Global Constraints

- Bounce Encoder version **1.4.0**; BounceAES Master behaviour unchanged.
- No new third-party library: MP3 via LAME `hip_decode*` (same run-time library as the encoder), AAC/HE-AAC/HE-AACv2 ADTS via fdk-aac `aacDecoder_*`, FLAC in Ogg via libFLAC; resampling via `bam::DriftResampler` + `bam::RateController` (core/include/bam/rate_control.hpp).
- Decoder symbols are **optional**: a codec library without its decoder functions must still encode; the Icecast input then reports the codec as unavailable for decoding.
- Config fields and defaults exactly as spec §4 (`source.primary` "aes67", `failover` false, `silence_dbfs` −50 (−80…−20), `silence_s` 10 (2…120), `return_s` 10 (2…600); `icecast_input.*`; `processing.sources.aes67` = old `processing.enabled`, `icecast` false). Old files load with unchanged behaviour.
- Icecast input: `http://` only (`https://` → „HTTPS nie jest obsługiwane”); reconnect 1, 2, 5, then every 10 s; 10 s read timeout; buffer target 1 s, rate correction ≤ ±500 ppm, overflow above 3 s; signal = connected and buffer not empty.
- Source switch and processing in/out use the existing 5 ms ramps / processing fades — no clicks, no repeated samples on any output.
- Export never contains `password_hash` or `next_station_number`; without `secrets=1` no stream passwords, no Icecast-input password, no Stereo Tool keys. Import: dry run first, backup `config.json.bak-<RRRRMMDD-GGMMSS>`, missing passwords merged by the `merge_passwords` rule, still-missing enabled streams imported disabled, panel password unchanged.
- User-facing copy Polish; encoder C++ tests inside `#ifdef BAM_WITH_CODECS`; test names prefixed `encoder config:`, `encoder engine:`, `encoder HTTP:`, `encoder input:` (add `encoder input:*` to the macOS CI filter in .github/workflows/build.yml).
- Tests only on 127.0.0.1 (local TCP listeners for fake Icecast servers); never multicast to a real network; never use a Stereo Tool licence key.
- Build gates per task: `cmake --build build -j8` no new warnings; focused tests; node panel tests when panel files change; `build-win`/`build-win32` in the last task.
- Commits: coherent steps, message ends with a blank line and `Co-Authored-By: Claude <your model name> <noreply@anthropic.com>`. Do not push.

## File map

| File | Responsibility |
|---|---|
| encoder/include/bam/encoder/config.hpp, encoder/src/config.cpp | `SourceConfig`, `IcecastInputConfig`, `ProcessingConfig::sources`, JSON, validation, migration, password masking/merging |
| encoder/src/stream_decoder.hpp/.cpp (new) | format detection + `StreamDecoder` (MP3 / AAC ADTS / FLAC-Ogg) → float stereo at the stream rate |
| encoder/src/codec_lame.cpp, codec_fdk.cpp, codec_impl.hpp | optional decoder symbols on `LameApi` / `FdkApi` |
| encoder/src/icecast_input_buffer.hpp/.cpp (new) | pure clock-matching buffer: push decoded PCM at its rate, pull 48 kHz frames; RateController + DriftResampler |
| encoder/src/icecast_input.hpp/.cpp (new) | thread: HTTP GET, ICY metadata stripping, reconnect, decode, push into the buffer; status |
| encoder/src/source_selector.hpp/.cpp (new) | pure failover state machine |
| encoder/src/station.cpp, engine_internal.hpp, engine.cpp, encoder/include/bam/encoder/engine.hpp | station source switch, Icecast input in the runtime, processing per source, status, meters |
| encoder/src/http_server.cpp | status/config JSON for the new fields, export/import routes |
| encoder/panel/* | source section, Icecast input block, processing sources, export/import dialogs |
| docs/*, version files, installer | 1.4.0 docs and version |

---

### Task 1: Configuration

**Files:** Modify config.hpp, config.cpp. Test tests/test_encoder_config.cpp.

**Interfaces (Produces):**
```cpp
enum class StationSource { Aes67, Icecast };   // JSON "aes67" / "icecast"
struct SourceConfig {
  StationSource primary = StationSource::Aes67;
  bool failover = false;
  double silence_dbfs = -50;   // -80..-20
  double silence_s = 10;       // 2..120
  double return_s = 10;        // 2..600
};
struct IcecastInputConfig {
  bool enabled = false;
  std::string url;             // http://host[:port]/path, <= 1024 bytes
  std::string user;            // <= 255
  std::string password;        // secret, <= 255
  double gain_db = 0;          // -60..+12 step 0.5
  double delay_s = 0;          // 0..60 step 0.1
  bool meter = false;
};
struct ProcessingSources { bool aes67 = false; bool icecast = false; };
// ProcessingConfig gains: ProcessingSources sources;  (migration: absent -> aes67 = enabled)
// StationConfig gains: SourceConfig source; IcecastInputConfig icecast_input;
struct HttpUrl { std::string host; uint16_t port = 80; std::string path; };
std::optional<HttpUrl> parse_icecast_url(std::string_view url, std::string* error);  // Polish error; "https://" -> "HTTPS nie jest obsługiwane"
```
JSON keys: `source{primary,failover,silence_dbfs,silence_s,return_s}`, `icecast_input{enabled,url,user,password,gain_db,delay_s,meter}`, `processing.sources{aes67,icecast}`. API form: `icecast_input.password` "" + `password_set`. `normalize_config` rounds gain 0.5 dB / delay 0.1 s like inputs. `merge_passwords`: empty Icecast-input password keeps the stored one when the station id matches and host (case-insensitive) + port are the same. `mask_passwords` empties it.

Validation (Polish messages, field paths like `stations[0].source.primary`): ranges above; `primary == Icecast` requires `icecast_input.enabled`; `failover` requires `icecast_input.enabled` and at least one enabled AES67 input; enabled input requires a valid URL; lengths.

- [ ] Tests first: defaults; round trip file + API (password masked in API with `password_set`); migration (`{"processing":{"enabled":true,...}}` without `sources` → `sources.aes67 == true`, `icecast == false`; `enabled:false` → both false); every validation rule (one CHECK per message); `parse_icecast_url` cases (`http://h/m`, `http://h:8000/m`, `HTTP://H:8000`, path default "/", `https://…`, `ftp://`, bad port, empty host, spaces); merge/mask of the new password (same server keeps, other port drops).
- [ ] Implement; `./build/bam_tests -tc="encoder config:*"`; full suite once; commit `encoder config: station source, Icecast input, processing sources`.

---

### Task 2: Stream decoders

**Files:** Create encoder/src/stream_decoder.hpp/.cpp. Modify codec_impl.hpp, codec_lame.cpp, codec_fdk.cpp (optional decoder symbols), CMake not needed (glob). Test: tests/test_encoder_input.cpp (new; add to the test target if tests are listed explicitly — check CMakeLists.txt).

**Interfaces (Produces):**
```cpp
namespace bam::encoder {
enum class StreamFormat { Unknown, Mp3, AacAdts, OggFlac, OggOther };
// From the Content-Type header and the first bytes (MP3 frame sync / ADTS sync 0xFFF + layer 0 / "OggS" + "\x7FFLAC" or "fLaC").
StreamFormat detect_stream_format(std::string_view content_type, std::span<const uint8_t> head);
std::string stream_format_name(StreamFormat);  // "MP3", "AAC", "FLAC", "Ogg (nieobsługiwany kodek)"

struct DecodedInfo { uint32_t sample_rate = 0; int channels = 0; int bitrate_kbps = 0; std::string codec; };  // "MP3", "AAC-LC", "HE-AAC", "HE-AACv2", "FLAC"
class StreamDecoder {
 public:
  virtual ~StreamDecoder() = default;
  // Feeds compressed bytes; appends decoded interleaved stereo float (mono duplicated, >2 channels: first two) to `out`.
  // false + Polish *error on an unrecoverable stream error.
  virtual bool feed(std::span<const uint8_t> bytes, std::vector<float>& out, std::string* error) = 0;
  virtual DecodedInfo info() const = 0;   // valid after the first decoded frame
};
// nullptr + Polish *error when the format is unsupported or the codec library/decoder is missing.
std::unique_ptr<StreamDecoder> make_stream_decoder(StreamFormat, std::string* error);
}
```
LameApi/FdkApi: add `hip_decode_init`, `hip_decode1_headers` (or `hip_decode_headers`), `hip_decode_exit` and `aacDecoder_Open/Fill/DecodeFrame/GetStreamInfo/Close/SetParam` as **optional** pointers (loaded, but the library still counts as available for encoding without them); decoders check them.

- [ ] Tests first (`encoder input:` prefix): encode a 1 kHz −6 dBFS stereo sine with the project's own encoders (MP3 128 kb/s 44.1 k; AAC-LC 128 k 48 k; HE-AAC 64 k; HE-AACv2 32 k; FLAC Ogg 48 k; also a mono MP3) → feed the bytes in odd-sized chunks (1, 7, 333, 4096 bytes) → decoded rate/channels/codec in `info()` correct, RMS within ±1 dB of the source after the decoder delay, frequency ~1 kHz (zero crossings); `detect_stream_format` on content types and on heads (including Ogg Vorbis head → OggOther); garbage bytes → decoder recovers or reports an error, never crashes.
- [ ] Implement; tests pass; commit `encoder: stream decoders for the Icecast input (MP3, AAC, FLAC)`.

---

### Task 3: Clock-matching buffer and the Icecast input thread

**Files:** Create encoder/src/icecast_input_buffer.hpp/.cpp and encoder/src/icecast_input.hpp/.cpp. Test tests/test_encoder_input.cpp.

**Interfaces (Produces):**
```cpp
// Pure, single producer (input thread) / single consumer (station thread); no clock of its own.
class IcecastInputBuffer {
 public:
  IcecastInputBuffer();                       // target 1 s, overflow 3 s, max ±500 ppm
  void push(const float* stereo, size_t frames, uint32_t rate);  // producer: decoded PCM at its own rate (rate change resets the resampler)
  // consumer: fills `frames` 48 kHz frames; returns false (and writes silence) while starved; refills to the
  // target before playing again (5 ms fade in). dt_seconds = time since the previous pull (drives the RateController).
  bool pull(float* out, size_t frames, double dt_seconds);
  struct Stats { double fill_ms = 0; double ratio_ppm = 0; uint64_t overflows = 0; uint64_t underruns = 0; bool playing = false; };
  Stats stats() const;
  void reset();                               // on reconnect
};

struct IcecastInputStatus {
  enum class State { Off, Connecting, Playing, Error } state = State::Off;
  std::string error;            // Polish, empty unless Error (also "ponowne łączenie za N s")
  DecodedInfo info;             // codec, rate, channels, bitrate
  IcecastInputBuffer::Stats buffer;
  uint64_t reconnects = 0;
};
class IcecastInput {
 public:
  IcecastInput(IcecastInputConfig cfg, std::string user_agent);  // starts its thread
  ~IcecastInput();                                               // stops and joins (bounded: socket timeouts <= 1 s per wait)
  bool pull(float* out, size_t frames, double dt_seconds);       // station thread; signal = returns true
  IcecastInputStatus status() const;
};
```
HTTP: `GET <path> HTTP/1.0`, `Host`, `User-Agent: Bounce Encoder/1.4.0`, `Icy-MetaData: 1`, Basic auth when `user` set (reuse the existing base64 from the Icecast client). Accept `HTTP/1.x 200` and `ICY 200 OK`; 401/403 → „błędny login (401)”, 404 → „serwer odpowiedział 404”, other → „serwer odpowiedział <kod>”; `icy-metaint` → strip metadata blocks; read timeout 10 s; reconnect schedule 1, 2, 5, 10, 10… s (reuse the client's retry schedule function if public, else the same constants); `detect_stream_format` on headers + first bytes; unsupported → Error „nieobsługiwany format: …” and retry later on the normal schedule.

- [ ] Buffer tests (simulated time, no threads): push a sine at 48 000 × (1 + 200e-6) frames per simulated second and pull 48 000 per second for 600 simulated seconds → fill stays within target ±100 ms after settling, `ratio_ppm` converges near +200, no underruns/overflows; same at −200 ppm; at 44 100 Hz input; starvation → pull returns false then resumes only after refilling 1 s; overflow beyond 3 s counted and trimmed; output continuity (no step > a small bound) across rate changes.
- [ ] Input tests with a local `bam::platform::TcpListener` fake server (helpers in the test file): MP3 stream with `icy-metaint` (metadata blocks with text) → plays, decoded RMS right, metadata bytes never reach the audio; server closes → reconnects (status counts it) and plays again; 401, 404, `https://` URL, Ogg Vorbis-like stream → the exact Polish errors; destructor returns within 2 s even while connected or waiting to reconnect.
- [ ] Implement; tests pass (generous waits, the Mac is shared); commit(s) `encoder: Icecast input buffer (clock matching)` and `encoder: Icecast input (HTTP, ICY, reconnect, decode)`.

---

### Task 4: Station source switch and failover

**Files:** Create encoder/src/source_selector.hpp/.cpp. Modify station.cpp, engine_internal.hpp, engine.cpp, engine.hpp. Test tests/test_encoder_engine.cpp (+ selector unit tests in test_encoder_input.cpp or test_encoder_engine.cpp).

**Interfaces (Produces):**
```cpp
// Pure failover logic (spec §6), driven by the housekeeper every ~100 ms.
class SourceSelector {
 public:
  struct Observation { bool signal = false; double peak_dbfs = -120; };  // per source, for the last tick
  explicit SourceSelector(SourceConfig cfg);
  void set_config(SourceConfig cfg);
  // Returns the source that should play; `reason` (Polish) set when it changed: "brak sygnału AES67",
  // "cisza na wejściach AES67", "brak strumienia Icecast", "cisza w strumieniu Icecast", "powrót do głównego źródła".
  StationSource update(Observation aes67, Observation icecast, double now_s, std::string* reason);
  StationSource playing() const;
  bool on_backup() const;
};
```
Rules: without failover → always primary. With failover: primary not ok = no signal for 2 s, or no tick above `silence_dbfs` for `silence_s`; switch to backup only if backup is ok (it has signal now and its peak was above `silence_dbfs` at least once within the last `silence_s`); return when primary ok continuously for `return_s`; both bad → primary.

Engine: the station runtime owns an optional `IcecastInput` (built when `icecast_input.enabled` and the station runs; rebuilt on URL/user/password change; gain/delay applied live). The station thread: Icecast signal → its own `DelayLine` + gain ramp + meter (input meter before gain, like AES67 inputs; status peak too); the station keeps computing the AES67 mix; a source ramp pair (5 ms) crossfades between "AES67 mix" and "Icecast signal" when the selected source changes (`std::atomic<int>` target set by the engine). The engine housekeeper builds Observations (AES67: any enabled input has signal, peak = max input peak dBFS; Icecast: status playing, peak), runs the selector, sets the station target, logs changes.
Status (engine.hpp): `StationStatus` gets `StationSource source_playing; bool on_backup; std::string source_reason; IcecastInputStatus icecast_input; float icecast_peak_db[2];`. Meter wall: Icecast input with `meter` → `MeterInfo{key "s<n>c", label "Icecast", output false}` after the AES67 inputs; levels with signal = playing.

- [ ] Selector unit tests (pure, simulated time): every rule above incl. both bad, failover off, threshold edge, return timer reset by a short dropout.
- [ ] Engine tests (loopback AES67 sender + local fake Icecast server serving a generated MP3 or FLAC stream with a different tone): primary Icecast plays the Icecast tone on the AES67 output/stream tap; switching primary AES67↔Icecast via apply_config crossfades (no step larger than the ramp bound, no repeated samples — reuse the AES67-output recording helpers); failover: stop the AES67 sender → after ~2 s the station plays Icecast and status says on_backup with reason; restart the sender → returns after return_s (use small values like 2 s in the test); meter layout includes `s0c` when `icecast_input.meter`; old config without the new fields behaves exactly as before (existing tests keep passing).
- [ ] Implement; focused + full suite; commit(s).

---

### Task 5: Processing per source

**Files:** Modify engine.cpp (processing plan), station.cpp if needed. Test tests/test_encoder_engine.cpp.

Rule (spec §6): processing configured (`processing.enabled` with preset/key) runs its Stereo Tool worker while `sources.aes67 || sources.icecast`; the station signal goes through it only while the **playing** source is in `sources`; otherwise the station bypasses it, using the existing seamless switch-on / fade-out paths (same as toggling processing today). The worker is not torn down on a source change.

- [ ] Tests (fake Stereo Tool, fixed gain preset as in the existing processing tests): sources = {aes67} → AES67 processed (+6 dB), Icecast played unprocessed after a switch; sources = {icecast} the reverse; both; switching sources keeps the same worker instance (no rebuild), no repeated samples on the AES67 output; migration case (old `enabled:true` file) still processes AES67.
- [ ] Implement; tests; commit `encoder: processing per station source`.

---

### Task 6: HTTP — status/config fields, export and import

**Files:** Modify encoder/src/http_server.cpp. Test tests/test_encoder_http.cpp.

**Interfaces (Produces):**
- Status JSON per station: `"source": {"primary":"aes67|icecast","playing":"aes67|icecast","on_backup":bool,"reason":"…"}`, `"icecast_input": {"state":"off|connecting|playing|error","error":"…","codec":"…","sample_rate":N,"channels":N,"bitrate_kbps":N,"fill_ms":x,"ratio_ppm":x,"overflows":N,"underruns":N,"reconnects":N,"peak_db":[L,R]}` (never the URL's credentials, never the password).
- Config API already carries the fields (Task 1); check `icecast_input.password` never leaves the server and `keep_station_parts` keeps `icecast_input.password` like other secrets where applicable.
- `GET /api/config/export?secrets=0|1` (session): JSON = file form + `"export": {"version":"1.4.0","computer":"<computer_name()>","date":"<ISO 8601 UTC>","secrets":bool}`; never `password_hash` / `next_station_number`; `secrets=0` empties stream passwords, Icecast-input password, Stereo Tool keys. `Content-Disposition: attachment; filename="bounce-encoder-<ascii computer>-<YYYY-MM-DD>.json"`, `Cache-Control: no-store`.
- `POST /api/config/import?dry_run=1` (session, body ≤ 1 MB, JSON): parse (`config_from_json`, the `export` object ignored), retire ids / merge passwords / normalize / validate exactly like `PUT /api/config`; enabled streams still without a password → set disabled and listed; response `{"ok":bool,"errors":[{field,message}],"warnings":[…],"stations":{"added":[names],"changed":[names],"removed":[names]},"streams_disabled":[{"station","mount"}],"settings_changed":["interface_ip","http_port",…]}`; nothing written.
- `POST /api/config/import` (no dry_run): same; on ok: copy the current config file to `config.json.bak-<RRRRMMDD-GGMMSS>` (local time) next to it, save, apply (as PUT /api/config), answer the preview plus `"backup":"<file name>"`. Panel password hash always kept from the current config.

- [ ] Tests: export without/with secrets (assert no passwords/keys/hash in the 0 variant, present in 1, never the hash); export → import round trip on a fresh fixture gives the same stations; dry run writes nothing (file unchanged); import of a 1.2-style file (no new fields) → defaults; invalid file → errors, nothing changed; missing stream password with no match → stream imported disabled and listed; matching station+stream+server → password kept; backup file created with the old content; panel password unchanged (login still works with the old password); size limit 413/400; both routes 401 without a session; status JSON has the new objects and no credentials.
- [ ] Implement; `encoder HTTP:*`; full suite; commit `encoder HTTP: Icecast input and source status, config export and import`.

---

### Task 7: Panel

**Files:** encoder/panel/index.html, app.js, logic.js, style.css (+ meters.js only if the meter wall needs a change for `s<n>c` — it should not). Test tests/panel/encoder_panel_logic.test.js.

Requirements (spec §3), with the existing panel patterns and common.css tokens only:
1. Station editor, new block „Źródło stacji”: radio/segmented „Wejścia AES67” / „Wejście Icecast”; switch „Przełączanie awaryjne” with the three fields (dBFS, s, s) and their ranges; live state line (playing source, „na zapasie: <przyczyna>”).
2. Station editor, block „Wejście Icecast” (like an AES67 input block): switch, URL, user, password (password field behaves like stream passwords: empty = keep, „hasło zapisane” hint), gain, delay (same controls as inputs), „Na ekranie mierników”; live state („łączy się…”, „gra: MP3 128 kb/s 44,1 kHz stereo”, „brak strumienia: <przyczyna>”), meter.
3. Processing block: „Przetwarzaj: ☐ wejścia AES67 ☐ wejście Icecast” bound to `processing.sources`.
4. Station list: source badge („AES67” / „Icecast”), „ZAPAS” highlighted (warning colour) when on backup.
5. Statistics: Icecast input row (codec, buffer ms, correction ppm, reconnects, overflows/underruns).
6. Settings dialog: „Eksportuj konfigurację…” (dialog with the „Razem z hasłami i kluczami” switch + the warning text from spec §3; downloads via the export route) and „Importuj konfigurację…” (file picker → dry run → preview list → „Importuj” / „Anuluj” → result with the backup file name; reload config).
7. logic.js pure helpers + node tests: `icecastUrlError(url)` (Polish, matches server rules), `sourceStateText(status)`, `importPreviewLines(preview)`, defaults in `newStation()` for the new objects (R4 rule: the editor always sends every field).
8. Verify with playwright-cli against the real service on 127.0.0.1 with a local fake Icecast source (a tiny local HTTP server serving a generated MP3/FLAC file in a loop is fine) — screenshots 1440/390 of the new blocks, the export/import dialogs, the station list badge; console clean.

- [ ] Implement in steps; node tests; embedded-files test; screenshots; commit(s).

---

### Task 8: Documentation, version 1.4.0, final builds

- docs/ENCODER-INSTALL.md: new chapter „Źródło stacji i wejście Icecast” after „Wejścia AES67” (what it is, primary source, failover with thresholds, Icecast input fields and states, supported formats, http only, buffer ~1 s and clock matching in one sentence, processing per source) and chapter/section „Eksport i import konfiguracji” at the Settings chapter (secrets option and warning, preview, backup, missing passwords, panel password unchanged); processing chapter updated for sources; renumber later chapters and every cross-reference (installer PtpWarn chapter number, ENCODER-TESTING, LICENSING); „Co nowego w 1.4.0”.
- docs/ENCODER-TESTING.md: manual tests: real Icecast server MP3/AAC/HE-AAC/FLAC; 24 h on the Icecast input (drift, buffer stable); unplug AES67 → failover and return; silence failover; processing per source; export/import between two computers with and without secrets.
- README.md 1.4.0 bullet; LICENSING.md: note that LAME/fdk-aac/libFLAC also decode (no new licence).
- Version 1.4.0 in version.hpp, Icecast client User-Agent, .rc files, tray manifest, NSIS (`VER`, `VIProductVersion 1.4.0.0`; keep the UTF-8 BOM), and the version checks in tests.
- .github/workflows/build.yml macOS test filter: add `encoder input:*`.
- Gates: full `./build/bam_tests`, node tests, `build-win`, `build-win32` no warnings; `git grep -n "1\.3\.0" -- encoder installer tests` shows only history notes.
- [ ] Commit `Bounce Encoder 1.4.0: documentation and version`.
