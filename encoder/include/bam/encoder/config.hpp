// SPDX-License-Identifier: GPL-3.0-or-later
// Bounce Encoder configuration (spec §7): the JSON file %ProgramData%\Bounce Encoder\config.json
// ("version": 1), its validation against the limits of spec §2 and the codec table of §5.2,
// normalisation, and the password handling of the API (stream passwords are never returned;
// an empty password in an update keeps the stored one).
//
// Stereo Tool processing (Bounce Encoder 1.1): each station may run its mix through Stereo Tool
// with a preset and a licence key (the station's own, else the global default key). Licence keys
// are secrets exactly like stream passwords: only the file holds them, the API form has
// "license_key": "" with "license_key_set" (and "stereotool_default_key": "" with
// "stereotool_default_key_set"), no issue, warning or parse error quotes them, and an empty key in
// an update keeps the stored one (no server rule: a key is not tied to a server). A stored key is
// removed only on request: "license_key_clear": true in the station's "processing" (or
// "stereotool_default_key_clear": true at the top) of an update; a non-empty key sent with it is
// stored instead. merge_passwords consumes these flags, they are never written to the file.
//
// Identifiers: every station has an id unique in the configuration ("s1", "s2", ...) and every
// stream an id unique in its station ("str1", "str2", ...). normalize_config() gives each station
// whose id is empty (a new one from the panel) a number never given before in the configuration
// (ruling S4: EncoderConfig::next_station_number, kept in the file), and each new stream the
// smallest free number; ids are otherwise kept as they are, so a stream keeps its id when another
// stream of the station is deleted. Ids are 1–32 characters of A–Z, a–z, 0–9, '-' and '_' (they appear in API paths).
//
// An update from the API goes: config_from_json → merge_passwords(update, current) →
// normalize_config → validate_config. merge_passwords must run before normalize_config, so a
// stream added in the same update (id still empty) never inherits another stream's password.
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "bam/config.hpp"  // PtpRole, ptp_role_name, parse_ptp_role
#include "bam/encoder/audio_encoder.hpp"

namespace bam::encoder {

inline constexpr int kEncoderConfigVersion = 1;
inline constexpr int kMaxStations = 16;
inline constexpr int kMaxInputsPerStation = 3;
inline constexpr int kMaxStreamsPerStation = 8;
inline constexpr double kGainMinDb = -60.0;  // inputs and streams, 0.5 dB steps
inline constexpr double kGainMaxDb = 12.0;
inline constexpr double kMaxDelaySeconds = 60.0;  // input delay, 0.1 s steps
inline constexpr int kDefaultEncoderHttpPort = 8070;
// Stereo Tool web interface (127.0.0.1 only): one port per station, base + the station's web port
// slot (ProcessingConfig::web_port_slot, 0 … kMaxStations - 1), so the ports base … base +
// kMaxStations - 1 are taken; they may not hold the panel port.
inline constexpr int kDefaultStereoToolWebPortBase = 8100;
inline constexpr int kMinStereoToolWebPortBase = 1024;
inline constexpr int kMaxStereoToolWebPortBase = 65000;
inline constexpr size_t kMaxStereoToolKeyChars = 256;  // "<…>", printable ASCII
inline constexpr size_t kMaxPresetNameChars = 64;      // with the ".sts" extension
// Meter wall (spec §4): the reference level of the meter scale, in dBFS.
inline constexpr int kDefaultMeterReferenceDbfs = -9;
inline constexpr int kMinMeterReferenceDbfs = -24;
inline constexpr int kMaxMeterReferenceDbfs = 0;

// One AES67 input of a station.
struct InputConfig {
  bool enabled = true;
  std::string name;  // empty = the SDP session name (filled in by normalize_config)
  std::string sdp;
  double gain_db = 0;
  double delay_s = 0;
  uint32_t latency_us = 5000;  // receive latency, at least the source ptime + 1 ms
  bool meter = false;          // shows a meter on the meter wall (spec §4)
  // Goes through the station's Stereo Tool (1.6 spec: the wet bus); the others bypass it on the same
  // delay (the dry bus). JSON "processing"; a file without it takes processing.sources.aes67.
  bool processing = false;
};

// One Icecast stream of a station.
struct StreamConfig {
  std::string id;  // unique in the station; empty = new (normalize_config assigns one)
  bool enabled = true;
  Codec codec = Codec::Mp3;
  uint32_t bitrate_kbps = 128;  // not used for FLAC
  uint32_t sample_rate = 44100;
  double gain_db = 0;
  std::string host;  // host name or IPv4 address
  int port = 8000;
  std::string mount;  // starts with '/'
  std::string user = "source";
  std::string password;
};

// Which playing source the station's Stereo Tool processing is applied to ("processing.sources"
// in the JSON). Bounce Encoder 1.4: processing runs when ProcessingConfig::enabled and the playing
// source is listed here. A file without "sources" gets aes67 = the old "enabled" (config_from_json).
struct ProcessingSources {
  // Derived by the config code since 1.6: any AES input has InputConfig::processing (kept in the file
  // for a 1.5 reader). The engine routes by the inputs' flags, never by this.
  bool aes67 = false;
  bool icecast = false;
};

// Stereo Tool processing of a station's mix ("processing" in the JSON).
struct ProcessingConfig {
  bool enabled = false;  // "processing is configured" (preset, key); see `sources` for what it runs on
  ProcessingSources sources;
  std::string license_key;  // secret; empty = the default key (EncoderConfig::stereotool_default_key)
  std::string preset;       // a file name in the presets folder, e.g. "FM Rock.sts" (valid_preset_name)
  // Update only ("license_key_clear"): remove the stored key. Consumed by merge_passwords,
  // never written to the file or the API form.
  bool license_key_clear = false;
  // The station's Stereo Tool web interface port is stereotool_web_port_base + this slot
  // (0 … kMaxStations - 1, unique among the stations). -1: none yet; normalize_config gives every
  // station without one the lowest free slot, and a slot is never renumbered afterwards, so
  // deleting or moving other stations never moves a station's port (ruling S3).
  int web_port_slot = -1;
};

// The station's AES67 output (Bounce Encoder 1.2): its finished signal, the one its streams get,
// as one L24 48 kHz stereo multicast stream on the PTP clock ("aes67_output" in the JSON).
inline constexpr uint32_t kAes67PtimesUs[] = {1000, 1333, 4000};
struct Aes67OutputConfig {
  bool enabled = false;
  std::string name;     // empty = the station name
  std::string address;  // empty = aes67_default_address(processing.web_port_slot)
  uint32_t ptime_us = 1000;
};

// The station's playing source (Bounce Encoder 1.4, "source" in the JSON): the AES67 inputs' mix or
// the Icecast input. With `failover` the station switches to the other source while the main one is
// silent or missing, and back when it has been fine for return_s.
enum class StationSource { Aes67, Icecast };  // JSON "aes67" / "icecast"
inline constexpr double kMinSilenceDbfs = -80.0;
inline constexpr double kMaxSilenceDbfs = -20.0;
inline constexpr double kMinSilenceSeconds = 2.0;
inline constexpr double kMaxSilenceSeconds = 120.0;
inline constexpr double kMinReturnSeconds = 2.0;
inline constexpr double kMaxReturnSeconds = 600.0;
inline constexpr size_t kMaxIcecastUrlBytes = 1024;
struct SourceConfig {
  StationSource primary = StationSource::Aes67;
  bool failover = false;
  double silence_dbfs = -50;  // -80 … -20: at or below this level a source counts as silent
  double silence_s = 10;      // 2 … 120: silent for this long = not ok
  double return_s = 10;       // 2 … 600: the main source is fine for this long = switch back
};

// The station's Icecast input (Bounce Encoder 1.4, "icecast_input" in the JSON): the encoder
// listens to an Icecast stream as a second source of the station.
struct IcecastInputConfig {
  bool enabled = false;
  std::string url;       // http://host[:port]/path, at most 1024 bytes (parse_icecast_url)
  std::string user;      // at most 255 bytes; empty = no authentication
  std::string password;  // secret, at most 255 bytes; like a stream password in the API form
  double gain_db = 0;    // -60 … +12, 0.5 dB steps
  double delay_s = 0;    // 0 … 60, 0.1 s steps
  bool meter = false;    // shows a meter on the meter wall
};

struct StationConfig {
  std::string id;  // unique in the configuration; empty = new (normalize_config assigns one)
  std::string name;
  bool enabled = true;
  std::vector<InputConfig> inputs;
  std::vector<StreamConfig> streams;
  ProcessingConfig processing;
  Aes67OutputConfig aes67_output;
  SourceConfig source;
  IcecastInputConfig icecast_input;
  bool meter_output = false;  // shows the station's output on the meter wall (spec §4)
};

// Stereo Tool runs for the station (a worker exists): processing is configured and some input is
// selected for it, any AES input with InputConfig::processing (enabled or not) or sources.icecast
// (whatever the Icecast input's enabled state). Ruling 1.6-R7: enabling or disabling a selected
// input never builds or stops Stereo Tool (as in 1.5); with every selected input off the worker
// stays up, unfed ("źródło bez processingu"). ProcessingSources::aes67 is not read: it is only
// what the config code derives for a 1.5 reader. The one rule the engine, the HTTP server and
// config_warnings share.
inline bool processing_runs(const StationConfig& st) {
  if (!st.processing.enabled) return false;
  if (st.processing.sources.icecast) return true;
  for (const InputConfig& in : st.inputs)
    if (in.processing) return true;
  return false;
}
// Routing, not existence: the playing source AES67 is fed to the worker while at least one ENABLED
// AES input has InputConfig::processing (a disabled input does not play).
inline bool aes67_processing_routable(const StationConfig& st) {
  for (const InputConfig& in : st.inputs)
    if (in.enabled && in.processing) return true;
  return false;
}

struct EncoderConfig {
  std::string interface_ip;  // empty = first non-loopback IPv4 interface
  // The local address the Icecast output streams and the Icecast input connect from (1.5);
  // empty = automatic (the system picks the card). The HTTP save path refuses an address that
  // is not on this computer (validate_config only checks the form).
  std::string icecast_interface_ip;
  int ptp_domain = 0;
  // PTP role (Bounce Encoder 1.5): Slave never transmits anything but Delay_Req (1.0-1.4 behaviour),
  // Auto and Preferred take part in the best master clock algorithm with the two priorities below
  // (0-255, lower wins) and become the master when this computer's dataset is the best.
  // Keep the explicit = PtpRole::Slave: the zero value of core's PtpRole is Auto, which is master-capable.
  PtpRole ptp_role = PtpRole::Slave;
  int ptp_priority1 = 250;
  int ptp_priority2 = 128;
  // Bounce Encoder 1.7: the AoIP receive sockets (inputs, PTP, SAP) are bound to the AoIP card's
  // address on Windows. false = the 1.6 wildcard bind (0.0.0.0), an on-air escape hatch for a
  // station whose inputs, PTP or SAP went silent after the upgrade. Not shown in the panel; set it
  // in config.json (docs: Diagnostyka, ch. 16). Kept by export, import and every save.
  bool aoip_bind_card = true;
  // The panel's address: always an IPv4 literal (Bounce Encoder 1.6 refuses anything else, so a
  // rollback keeps the whole file): "0.0.0.0" = every card, or one address.
  // Bounce Encoder 1.7: while http_bind_icecast is true the panel follows the Icecast network card
  // instead, and http_bind is that card's address (icecast_interface_ip), or 127.0.0.1 while the
  // card is automatic (sync_http_bind keeps it so; a 1.6 reader then listens on the same address).
  // The panel always also listens on 127.0.0.1 (panel_listen_addresses).
  std::string http_bind = "127.0.0.1";
  bool http_bind_icecast = true;  // a new configuration: the panel on the Icecast card
  int http_port = kDefaultEncoderHttpPort;
  std::string password_hash;  // panel login (bam/auth.hpp make_password_hash)
  std::string stereotool_default_key;  // secret; used by stations without their own key
  int stereotool_web_port_base = kDefaultStereoToolWebPortBase;
  // Update only ("stereotool_default_key_clear"): like ProcessingConfig::license_key_clear.
  bool stereotool_default_key_clear = false;
  // Meter wall (spec §4): the level shown as 0 on the meter scale, -24 … 0 dBFS.
  int meter_reference_dbfs = kDefaultMeterReferenceDbfs;
  // Ruling S4: the number of the next new station id ("s<n>"); ids are never given twice in the
  // lifetime of a configuration (a new station must never take over a deleted one's running
  // Stereo Tool instance or home folder). In the file only, not in the API form.
  int64_t next_station_number = 1;
  std::vector<StationConfig> stations;
};

struct EncoderConfigIssue {
  std::string field;    // JSON path, e.g. "stations[0].streams[1].bitrate_kbps"
  std::string message;  // Polish, user facing, names the station / input / stream
};

EncoderConfig default_encoder_config();  // no stations, panel on 0.0.0.0:8070

// The parts of an Icecast input address "http://host[:port]/path".
struct HttpUrl {
  std::string host;  // as written (compare without regard to case)
  uint16_t port = 80;
  std::string path;  // starts with '/', with the query; "/" when the address has none
};
// Only "http://" (scheme in any case) with a host (ASCII name or IPv4), an optional port 1–65535
// (default 80) and an optional path; no spaces or control characters. nullopt with a Polish
// *error otherwise ("HTTPS nie jest obsługiwane" for "https://"); *error may be null.
std::optional<HttpUrl> parse_icecast_url(std::string_view url, std::string* error);

// A preset file name: at most 64 characters of A–Z, a–z, 0–9, space, '_', '.' and '-', not
// starting with a space, ending in ".sts" (any case) with at least one letter or digit before
// it, and not a Windows device name (CON, PRN, AUX, NUL,
// COM0–9, LPT0–9, whatever follows the first '.'). Such a name is safe as a file name in the
// presets folder on every system (no path separators, no drive, no "..", no trailing dot).
bool valid_preset_name(std::string_view name);
// "239.69.110.<slot+1>", "" for a slot < 0 (none yet).
std::string aes67_default_address(int web_port_slot);
std::string aes67_address(const StationConfig& st);  // explicit or default
std::string aes67_name(const StationConfig& st);     // explicit or the station name
// The key Stereo Tool gets for `st`: its own key, else the default key (may be empty).
const std::string& effective_stereotool_key(const EncoderConfig& c, const StationConfig& st);

// The file form (with stream passwords and the panel password hash).
std::string config_to_json(const EncoderConfig& c);
// The API form: like the file, but every stream "password" (and the Icecast input's) is "" with
// "password_set" telling whether one is stored, and there is no "password_hash" (nor "next_station_number"); likewise each station's
// "processing.license_key" is "" with "license_key_set", and "stereotool_default_key" is "" with
// "stereotool_default_key_set".
std::string config_to_api_json(const EncoderConfig& c);
// Missing keys keep their defaults, unknown keys are ignored. nullopt (with a Polish *error)
// for invalid JSON, a value of the wrong type, an unknown codec, a "version" other than 1, or an
// array longer than 4x its limit (64 stations, 12 inputs or 32 streams per station: an API body
// cannot make normalize_config work through thousands of entries; validate_config explains a
// smaller overshoot with the real limit). The error names the field, never its value (a JSON
// syntax error is reported without the parser's echo of the text it last read, which could be
// part of a password or a key).
// `startup_warning`: only the service start passes it. A "ptp_role" text that names no role is then read
// as "slave" (the safe role, and the rest of the file is kept) and the warning says so; without it
// (the HTTP save and the import) an unknown role is an error like any other bad field.
std::optional<EncoderConfig> config_from_json(std::string_view text, std::string* error, std::string* startup_warning = nullptr);

// Every rule of spec §2, §5.2 and §7; empty = valid. Disabled inputs and streams are only
// checked for their ranges (gain, delay, latency) and ids: they may be left half filled in.
// Lengths are bounded everywhere (names 64 bytes, SDP 64 KB, host 253, mount/user/password 255).
// Station source (1.4): silence level -80…-20 dBFS, silence time 2–120 s, return time 2–600 s;
// the main source "icecast" and "failover" need the Icecast input switched on, "failover" also an
// enabled AES67 input. Icecast input: gain, delay, user and password (255 bytes) and address
// (1024 bytes) are always checked; an enabled input needs a valid address (parse_icecast_url).
// Enabled streams get the encoder's own settings check (validate_encoder_settings), a server
// (ASCII host name or IPv4, no port), port 1–65535, a mountpoint starting with '/' without
// spaces, '?' or '#', and a password (ruling E7); two enabled streams of enabled stations may not
// feed the same server mountpoint.
// Processing: the preset name (valid_preset_name) and the shape of every key ("<…>", printable
// ASCII, at most 256 characters) are always checked; processing switched on (on any station,
// like an enabled stream) needs a preset and a key (the station's or the default one). The
// Stereo Tool web port base is 1024–65000 and its 16 ports may not hold the panel port. Web port
// slots are -1 (not assigned yet) or 0 … kMaxStations - 1, and unique.
// Station ids are unique without regard to case (each names a folder, and Windows file names
// ignore case).
// No message quotes a key.
std::vector<EncoderConfigIssue> validate_config(const EncoderConfig& c);
// Non-blocking warnings (same form as the issues, for the API and the log): the same effective
// Stereo Tool key on two enabled stations with processing on (each later station is warned,
// naming the first one). Never quotes a key.
std::vector<EncoderConfigIssue> config_warnings(const EncoderConfig& c);
// Rounds gains (inputs, streams, the Icecast input) to 0.5 dB and delays to 0.1 s, raises input latencies below "source ptime + 1 ms",
// names unnamed inputs after their SDP session (control characters removed, cut to 64 bytes on a
// whole UTF-8 character), assigns ids to new stations (from next_station_number, which it keeps
// past every "s<n>" id in the configuration) and streams, gives each station without a
// Stereo Tool web port slot the lowest free one (in station order; slots already given, valid or
// not, are left as they are) and trims spaces, tabs and line ends around pasted Stereo Tool keys.
// Returns Polish notices for the changes the user should hear about (raised latencies).
std::vector<std::string> normalize_config(EncoderConfig& c);

// Ruling S4 for an update from the API (before merge_passwords): a station of `next` whose id is
// not exactly one of `previous` but is one of them in another case, or is "s<n>" with n below
// previous.next_station_number (a deleted station's id), is a new station: its id is cleared, so
// normalize_config gives it a number never given before. It never takes over another station's
// stored keys and passwords, or a deleted one's Stereo Tool runtime.
void retire_reused_ids(EncoderConfig& next, const EncoderConfig& previous);

// ASCII lower case (ids, host names and preset names are compared without regard to case).
std::string ascii_lower(std::string s);

// A copy without any secret: stream passwords, Icecast input passwords, Stereo Tool keys and the
// panel password hash are emptied.
EncoderConfig mask_passwords(const EncoderConfig& c);
// For an update from the API. Each stream of `next` with an empty password takes the password of
// the stream of `previous` with the same station id and stream id, provided it still goes to the
// same server (host, case-insensitive, and port): a stream moved to another server must be given
// its password again, so the old server's password is never sent to a different one. Streams are
// matched by id, never by position, so deleting a stream keeps the others' passwords. The panel
// password hash always comes from `previous` (it changes only through the password endpoint), and
// next_station_number never goes back below the one of `previous`.
// Stereo Tool keys: a station's empty (or blank) key takes the key of the station of `previous`
// with the same id, the empty default key takes the stored default key, unless the matching
// "clear" flag was sent; the flags are reset here. A station without a web port slot (-1, e.g.
// left out by the panel) takes the slot of the station of `previous` with the same id.
// The Icecast input password follows the stream rule: an empty one takes the stored password of the
// station with the same id when the address still names the same server (host without regard to
// case, and port); another server, or an address that does not parse, needs the password again.
void merge_passwords(EncoderConfig& next, const EncoderConfig& previous);

// While http_bind_icecast: http_bind = icecast_interface_ip, or "127.0.0.1" when that is empty
// (an unparsable card address is left alone: validate_config reports it). Idempotent; run by
// config_from_json, normalize_config and the import rule that clears a missing card.
void sync_http_bind(EncoderConfig& c);

// The addresses the panel listens on (Bounce Encoder 1.7), in order, without duplicates:
//  - http_bind_icecast: 127.0.0.1 and the Icecast card's address (only 127.0.0.1 while the card
//    is "automatically", icecast_interface_ip empty);
//  - http_bind "0.0.0.0": just that one (it covers 127.0.0.1);
//  - another address: 127.0.0.1 and that address ("127.0.0.1" itself: one).
// An invalid address (validate_config refuses it) gives 127.0.0.1 only.
std::vector<std::string> panel_listen_addresses(const EncoderConfig& c);

// Reads the configuration file; *missing = true when it does not exist (then nullopt, no error).
// A file written before 1.7 has no "http_bind_icecast" key: with http_bind "0.0.0.0" and an Icecast
// card chosen it gets http_bind_icecast = true (the panel follows the card; config_from_json, logged
// here), otherwise false (http_bind as it is).
// `startup_warning`: see config_from_json.
std::optional<EncoderConfig> load_config_file(const std::string& path, std::string* error, bool* missing = nullptr,
                                              std::string* startup_warning = nullptr);
// Writes the configuration atomically (a temporary file next to it, flushed to disk, then a rename
// over it), creating the directory when needed. On failure the temporary file is removed.
bool save_config_file(const std::string& path, const EncoderConfig& c, std::string* error);

}  // namespace bam::encoder
